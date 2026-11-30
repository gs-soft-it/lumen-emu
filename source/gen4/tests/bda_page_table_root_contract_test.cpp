// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>
#include "common/alignment.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/user_settings.h"
#include "input/controller.h"
#include "sdl_window.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen BDA page table root contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
} // namespace Core

namespace {
using Cache = VideoCore::BufferCache;
constexpr u64 TableBoundary = 128_MB / sizeof(u64);
constexpr std::array<u64, 8> MappedPages{
    0, TableBoundary - 1, TableBoundary, 2 * TableBoundary - 1,
    2 * TableBoundary, 3 * TableBoundary - 1, 3 * TableBoundary,
    Cache::CACHING_NUMPAGES - 1};
constexpr u64 MissingPage = 17;
constexpr std::array<u64, 5> UnavailableAddresses{
    (MissingPage << Cache::CACHING_PAGEBITS) + 37,
    u64{1} << 40,
    (u64{1} << 40) + (MissingPage << Cache::CACHING_PAGEBITS),
    u64{1} << 46,
    std::numeric_limits<u64>::max()};
constexpr u32 QueryCount = MappedPages.size() + UnavailableAddresses.size();
constexpr u32 ResultBytes = QueryCount * sizeof(u64);
constexpr u32 FaultBytes = Cache::CACHING_NUMPAGES / 8;
constexpr u32 Canary = 0x3c5a7e19;
constexpr u32 PreviousFaultBits = 0x40000000;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

constexpr u64 QueryOffset(u32 index) {
    return index == MappedPages.size() - 1 ? Cache::CACHING_PAGESIZE - 1 : 37 + index * 113;
}

constexpr u64 EntryValue(u32 index, u32 round) {
    // Values are never dereferenced. Distinct high halves detect truncated
    // table addresses/entries independently of the host's allocation address.
    return 0x123456780000ULL + u64{index} * 0x100000000ULL + u64{round} * 0x4000;
}

std::vector<u32> ProductionGetterShader() {
    Shader::Info info{};
    info.stage = Shader::Stage::Compute;
    info.l_stage = Shader::LogicalStage::Compute;
    info.uses_dma = true;
    info.flattened_ud_buf.resize(16);
    info.buffers.push_back(Shader::BufferResource{
        .used_types = Shader::IR::Type::U64,
        .buffer_type = Shader::BufferType::BdaPagetable});
    info.buffers.push_back(Shader::BufferResource{
        .used_types = Shader::IR::Type::U32,
        .buffer_type = Shader::BufferType::FaultBuffer, .is_written = true});
    info.buffers.push_back(Shader::BufferResource{
        .used_types = Shader::IR::Type::U64, .is_written = true});
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010500;
    profile.max_ubo_size = 16384;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(Shader::Stage::Compute);
    runtime.cs_info.workgroup_size = {1, 1, 1};
    Shader::Backend::Bindings bindings{};
    Shader::Backend::SPIRV::EmitContext ctx(profile, runtime, info, bindings);
    // Direct EmitContext fixtures bypass the full emitter's capability setup.
    ctx.AddCapability(spv::Capability::Int8);
    ctx.AddCapability(spv::Capability::Int16);
    ctx.AddCapability(spv::Capability::Int64);
    ctx.AddCapability(spv::Capability::PhysicalStorageBufferAddresses);
    ctx.AddExtension("SPV_KHR_physical_storage_buffer");
    const auto main = ctx.OpFunction(ctx.void_id, spv::FunctionControlMask::MaskNone,
                                     ctx.TypeFunction(ctx.void_id));
    ctx.AddLabel();
    const auto [output, output_pointer] =
        ctx.buffers[2].Alias(Shader::Backend::SPIRV::EmitContext::PointerType::U64);
    for (u32 index = 0; index < QueryCount; ++index) {
        const u64 address = index < MappedPages.size()
            ? (MappedPages[index] << Cache::CACHING_PAGEBITS) + QueryOffset(index)
            : UnavailableAddresses[index - MappedPages.size()];
        // Invoke the actual generated production function, rather than a test
        // implementation of the page-table lookup or its range checks.
        const auto result = ctx.OpFunctionCall(ctx.U64, ctx.get_bda_pointer,
                                               ctx.Constant(ctx.U64, address));
        ctx.OpStore(ctx.OpAccessChain(output_pointer, output, ctx.u32_zero_value,
                                      ctx.ConstU32(index)), result);
    }
    ctx.OpReturn();
    ctx.OpFunctionEnd();
    ctx.AddEntryPoint(spv::ExecutionModel::GLCompute, main, "main",
                      std::span(ctx.interfaces.data(), ctx.interfaces.size()));
    ctx.AddExecutionMode(main, spv::ExecutionMode::LocalSize, 1u, 1u, 1u);
    return ctx.Assemble();
}

void Barrier(Vulkan::Scheduler& scheduler, VideoCore::Buffer& buffer,
              vk::AccessFlags2 source_access, vk::PipelineStageFlags2 source_stage,
              vk::AccessFlags2 destination_access, vk::PipelineStageFlags2 destination_stage) {
    const vk::BufferMemoryBarrier2 dependency{
        .srcStageMask = source_stage, .srcAccessMask = source_access,
        .dstStageMask = destination_stage, .dstAccessMask = destination_access,
        .buffer = buffer.Handle(), .offset = 0, .size = buffer.SizeBytes()};
    scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
        .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &dependency});
}

void CheckGpu(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
               Cache& cache, std::span<const u32> words) {
    auto* table = cache.GetBdaPageTableBuffer();
    auto* root = cache.GetBdaPageTableRootBuffer();
    scheduler.Finish();
    Require(table->SizeBytes() == 512_MB, "BDA table lost full 40-bit guest coverage");
    Require(root->SizeBytes() == sizeof(u64), "BDA root descriptor must contain one address");
    const auto table_address = table->BufferDeviceAddress();
    Require(table_address != 0, "BDA table has no physical device address");
    const u32 guard = static_cast<u32>(Common::AlignUp(u64{256}, instance.StorageMinAlignment()));
    const u32 fault_size = FaultBytes + 2 * guard;
    const u32 result_size = ResultBytes + 2 * guard;
    VideoCore::Buffer faults{instance, scheduler, VideoCore::MemoryUsage::DeviceLocal,
                              0, VideoCore::AllFlags, fault_size};
    VideoCore::Buffer results{instance, scheduler, VideoCore::MemoryUsage::DeviceLocal,
                               0, VideoCore::AllFlags, result_size};
    VideoCore::Buffer zero_root{instance, scheduler, VideoCore::MemoryUsage::DeviceLocal,
                                 0, VideoCore::AllFlags, sizeof(u64)};
    VideoCore::Buffer readback{instance, scheduler, VideoCore::MemoryUsage::Download,
                                0, VideoCore::AllFlags, fault_size + result_size + sizeof(u64)};
    const auto device = instance.GetDevice();
    std::array<vk::DescriptorSetLayoutBinding, 3> descriptor_bindings{};
    for (u32 index = 0; index < descriptor_bindings.size(); ++index) {
        descriptor_bindings[index] = {.binding = index,
            .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute};
    }
    auto layout_result = device.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
        .bindingCount = descriptor_bindings.size(), .pBindings = descriptor_bindings.data()});
    Require(layout_result.result == vk::Result::eSuccess, "BDA descriptor layout failed");
    auto descriptor_layout = std::move(layout_result.value);
    const vk::DescriptorSetLayout raw_layout = *descriptor_layout;
    auto pipeline_layout_result = device.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
        .setLayoutCount = 1, .pSetLayouts = &raw_layout});
    Require(pipeline_layout_result.result == vk::Result::eSuccess, "BDA pipeline layout failed");
    auto pipeline_layout = std::move(pipeline_layout_result.value);
    const auto shader = Vulkan::CompileSPV(words, device);
    auto pipeline_result = device.createComputePipelineUnique({}, vk::ComputePipelineCreateInfo{
        .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = shader, .pName = "main"},
        .layout = *pipeline_layout});
    device.destroyShaderModule(shader);
    Require(pipeline_result.result == vk::Result::eSuccess, "Production BDA getter pipeline failed");
    auto pipeline = std::move(pipeline_result.value);
    const vk::DescriptorPoolSize pool_size{vk::DescriptorType::eStorageBuffer, 3};
    auto pool_result = device.createDescriptorPoolUnique(vk::DescriptorPoolCreateInfo{
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size});
    Require(pool_result.result == vk::Result::eSuccess, "BDA descriptor pool failed");
    auto pool = std::move(pool_result.value);
    auto sets = device.allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
        .descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &raw_layout});
    Require(sets.result == vk::Result::eSuccess, "BDA descriptor allocation failed");
    const auto descriptor = sets.value.front();
    // Retire all recorded/submitted uses before local resources unwind, also
    // when a readback assertion fails partway through a later round.
    struct Drain final {
        Vulkan::Scheduler& scheduler;
        ~Drain() { scheduler.Finish(); }
    } drain{scheduler};
    zero_root.Fill(0, sizeof(u64), 0);

    // The last pass binds an independent zero root, leaving the cache's
    // production root intact while testing the null physical-pointer guard.
    for (u32 round = 0; round < 4; ++round) {
        const bool null_root = round == 3;
        Require(cache.GetBdaPageTableBuffer() == table &&
                    cache.GetBdaPageTableRootBuffer() == root &&
                    table->BufferDeviceAddress() == table_address,
                "BDA root/table allocation changed during reuse");
        for (u32 index = 0; index < MappedPages.size(); ++index) {
            const auto entry = EntryValue(index, round);
            const auto offset = MappedPages[index] * sizeof(u64);
            table->Fill(offset, sizeof(u32), static_cast<u32>(entry));
            table->Fill(offset + sizeof(u32), sizeof(u32), static_cast<u32>(entry >> 32));
        }
        faults.Fill(0, fault_size, Canary);
        faults.Fill(guard, FaultBytes, PreviousFaultBits);
        results.Fill(0, result_size, Canary);
        std::array<vk::DescriptorBufferInfo, 3> infos{{
            {null_root ? zero_root.Handle() : root->Handle(), 0, sizeof(u64)},
            {faults.Handle(), guard, FaultBytes}, {results.Handle(), guard, ResultBytes}}};
        Require(infos[0].range == sizeof(u64), "BDA descriptor exposes the physical page table");
        std::array<vk::WriteDescriptorSet, 3> writes{};
        for (u32 index = 0; index < writes.size(); ++index) {
            writes[index] = {.dstSet = descriptor, .dstBinding = index, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &infos[index]};
        }
        device.updateDescriptorSets(writes, {});
        for (auto* buffer : {table, root, &zero_root, &faults, &results}) {
            Barrier(scheduler, *buffer, vk::AccessFlagBits2::eTransferWrite,
                    vk::PipelineStageFlagBits2::eTransfer,
                    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                    vk::PipelineStageFlagBits2::eComputeShader);
        }
        auto commands = scheduler.CommandBuffer();
        commands.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
        commands.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout,
                                    0, descriptor, {});
        // One invocation preserves the production bitmap's existing OR-store
        // semantics without introducing a test-only inter-invocation race.
        commands.dispatch(1, 1, 1);
        for (auto* buffer : {&faults, &results}) {
            Barrier(scheduler, *buffer, vk::AccessFlagBits2::eShaderWrite,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eTransferRead,
                    vk::PipelineStageFlagBits2::eTransfer);
        }
        Barrier(scheduler, *root, vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead,
                vk::PipelineStageFlagBits2::eTransfer);
        Barrier(scheduler, readback, vk::AccessFlagBits2::eHostRead,
                vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eTransfer);
        commands.copyBuffer(faults.Handle(), readback.Handle(), vk::BufferCopy{0, 0, fault_size});
        commands.copyBuffer(results.Handle(), readback.Handle(),
                             vk::BufferCopy{0, fault_size, result_size});
        commands.copyBuffer(root->Handle(), readback.Handle(),
                             vk::BufferCopy{0, fault_size + result_size, sizeof(u64)});
        Barrier(scheduler, readback, vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eHostRead,
                vk::PipelineStageFlagBits2::eHost);
        scheduler.Finish();
        const auto* bytes = readback.MapReadback();
        readback.InvalidateReadback();
        const auto* fault_words = reinterpret_cast<const u32*>(bytes);
        for (u32 index = 0; index < fault_size / sizeof(u32); ++index) {
            const bool payload = index >= guard / sizeof(u32) &&
                                 index < (guard + FaultBytes) / sizeof(u32);
            const u32 expected = payload
                ? PreviousFaultBits | (!null_root && index == guard / sizeof(u32) + MissingPage / 32
                    ? u32{1} << (MissingPage % 32) : 0)
                : Canary;
            Require(fault_words[index] == expected,
                    "BDA fault bitmap lost existing bits or changed an unrelated word/guard");
        }
        const auto* output_words = reinterpret_cast<const u32*>(bytes + fault_size);
        for (u32 index = 0; index < result_size / sizeof(u32); ++index) {
            if (index < guard / sizeof(u32) || index >= (guard + ResultBytes) / sizeof(u32))
                Require(output_words[index] == Canary, "BDA getter changed a result guard");
        }
        for (u32 index = 0; index < QueryCount; ++index) {
            u64 actual{};
            std::memcpy(&actual, bytes + fault_size + guard + index * sizeof(u64), sizeof(actual));
            const u64 expected = !null_root && index < MappedPages.size()
                ? EntryValue(index, round) + QueryOffset(index) : 0;
            Require(actual == expected, "Production BDA getter returned an incorrect address");
        }
        u64 root_readback{};
        std::memcpy(&root_readback, bytes + fault_size + result_size, sizeof(root_readback));
        Require(root_readback == table_address, "GPU root does not contain the full page-table BDA");
    }
    std::fprintf(stderr, "BDA_ROOT_CONTRACT_GPU PASS descriptor_bytes=8 table_bytes=536870912 "
        "rounds=4 queries_per_round=%u boundaries_mib=128,256,384 last_40bit_page=1 "
        "unmapped_fault_preserved=1 out_of_window=4 null_root=1 guards=4\n", QueryCount);
}
} // namespace

int main(int argc, char** argv) {
    try {
        bool shader_only = false;
        std::filesystem::path output;
        for (int index = 1; index < argc; ++index) {
            const std::string_view option{argv[index]};
            if (option == "--shader-only") shader_only = true;
            else if (option == "--output-spv") {
                Require(index + 1 < argc, "Expected an output SPIR-V path");
                output = argv[++index];
            } else Require(false, "Unknown BDA contract option");
        }
        const auto words = ProductionGetterShader();
        if (!output.empty()) {
            std::ofstream stream(output, std::ios::binary);
            stream.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(u32));
            stream.close();
            Require(bool(stream), "Cannot write production BDA getter shader");
        }
        if (shader_only) {
            Require(!output.empty(), "Shader-only mode requires --output-spv");
            std::puts("Production BDA getter SPIR-V emitted; GPU contract NOT RUN");
            return 0;
        }
        const auto path = std::filesystem::temp_directory_path() /
                          ("lumen-bda-root-contract-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("bda-root-contract.log");
        UserSettings.Load();
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::info);
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen BDA root contract",
                                       "bda-root-contract");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            AmdGpu::Liverpool liverpool;
            Vulkan::Rasterizer rasterizer(instance, scheduler, &liverpool);
            std::exception_ptr failure;
            liverpool.SendCommand<true>([&] {
                try { CheckGpu(instance, scheduler, rasterizer.GetBufferCache(), words); }
                catch (...) {
                    const auto error = std::current_exception();
                    scheduler.Finish();
                    failure = error;
                }
            });
            if (failure) std::rethrow_exception(failure);
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        std::puts("Production BDA page-table root GPU contract PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "BDA page-table root contract FAIL: %s\n", error.what());
        return 1;
    }
}
