// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <sys/wait.h>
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
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"

namespace Shader::Optimization {
IR::U32 CalculateBufferAddress(IR::IREmitter& ir, const IR::Inst& inst, const Info& info,
                               const AmdGpu::Buffer& buffer, u32 stride, const Profile& profile);
}

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen shader lane contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
} // namespace Core

namespace {
namespace IR = Shader::IR;
constexpr std::array Names{"bitmask-xor16", "quad-reverse", "quad-identity", "constant-lane7"};
constexpr u32 Invocations = 64;
constexpr u32 PayloadBytes = Invocations * 2 * sizeof(u32);
constexpr u32 Canary = 0xb6d381e5;
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<u32> Compile(u32 test, u32 subgroup_size, bool shuffle) {
    Common::ObjectPool<IR::Inst> pool{32};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    Shader::Info info{};
    info.stage = Shader::Stage::Compute;
    info.l_stage = Shader::LogicalStage::Compute;
    info.flattened_ud_buf.resize(16);
    info.buffers.push_back(Shader::BufferResource{.used_types = IR::Type::U32, .is_written = true});
    const auto local = ir.GetAttributeU32(IR::Attribute::LocalInvocationId, 0);
    const auto lane = ir.LaneId();
    // The value and oracle use the observed subgroup lane, not an assumed
    // mapping between Vulkan LocalInvocationId and SubgroupLocalInvocationId.
    const IR::U32 source{ir.IAdd(lane, ir.Imm32(1000u))};
    const auto quad_lane = IR::U32{ir.BitwiseAnd(lane, ir.Imm32(3u))};
    const auto result = test == 0 ? ir.ReadLane(source, ir.BitwiseXor(lane, ir.Imm32(16u)))
                      : test == 1 ? ir.QuadShuffle(source, ir.BitwiseXor(quad_lane, ir.Imm32(3u)))
                      : test == 2 ? ir.QuadShuffle(source, quad_lane)
                                  : ir.ReadLane(source, ir.Imm32(7u));
    ir.StoreBufferU32(1, ir.Imm32(0u), local, result, {});
    ir.StoreBufferU32(1, ir.Imm32(0u), ir.IAdd(local, ir.Imm32(Invocations)), lane, {});
    IR::Program program{info};
    program.blocks.push_back(&block);
    program.post_order_blocks.push_back(&block);
    program.syntax_list.push_back({.data = {.block = &block},
                                   .type = IR::AbstractSyntaxNode::Type::Block});
    program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010500;
    profile.subgroup_size = subgroup_size;
    profile.supports_group_shuffle = shuffle;
    profile.max_ubo_size = 16384;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(Shader::Stage::Compute);
    runtime.cs_info.workgroup_size = {Invocations, 1, 1};
    Shader::Optimization::CollectShaderInfoPass(program, profile);
    Shader::Backend::Bindings bindings{};
    return Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

void Preflight(const std::vector<u32>& words, const std::filesystem::path& path,
               const std::filesystem::path& validator) {
    std::map<u32, u32> constants;
    for (std::size_t cursor = 5; cursor < words.size();) {
        const auto* w = words.data() + cursor;
        const u32 count = w[0] >> 16;
        Require(count && count <= words.size() - cursor, "Malformed production SPIR-V");
        const auto opcode = spv::Op(w[0] & 0xffff);
        if (opcode == spv::Op::OpConstant && count == 4) constants[w[2]] = w[3];
        if (opcode == spv::Op::OpGroupNonUniformBroadcast)
            Require(count == 6 && constants.contains(w[5]),
                    "Refusing GPU execution of nonconstant Broadcast lane");
        if (opcode == spv::Op::OpGroupNonUniformQuadBroadcast)
            Require(count == 6 && constants.contains(w[5]) && constants.at(w[5]) < 4,
                    "Refusing GPU execution of dynamic QuadBroadcast lane");
        cursor += count;
    }
    std::ofstream stream(path, std::ios::binary);
    stream.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(u32));
    stream.close();
    Require(bool(stream), "Cannot write shader evidence");
    const auto child = fork();
    Require(child >= 0, "Cannot start spirv-val");
    if (child == 0) {
        execl(validator.c_str(), validator.c_str(), "--target-env", "vulkan1.3", path.c_str(),
              static_cast<char*>(nullptr));
        _exit(127);
    }
    int status{}; pid_t result;
    do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
    Require(result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "Refusing GPU execution of shader rejected by spirv-val");
}

void Barrier(Vulkan::Scheduler& scheduler, VideoCore::Buffer& buffer,
             vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
             vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
    const vk::BufferMemoryBarrier2 barrier{.srcStageMask = src_stage, .srcAccessMask = src_access,
        .dstStageMask = dst_stage, .dstAccessMask = dst_access, .buffer = buffer.Handle(),
        .offset = 0, .size = buffer.SizeBytes()};
    scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
        .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &barrier});
}

void Check(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
           std::span<const u32> words, u32 test, bool shuffle) {
    const auto device = instance.GetDevice();
    const u32 guard = Common::AlignUp(u64{256}, instance.StorageMinAlignment());
    const u32 size = 2 * guard + PayloadBytes;
    VideoCore::Buffer output{instance, scheduler, VideoCore::MemoryUsage::DeviceLocal,
                              0, VideoCore::AllFlags, size};
    VideoCore::Buffer readback{instance, scheduler, VideoCore::MemoryUsage::Download,
                                0, VideoCore::AllFlags, size};
    const vk::DescriptorSetLayoutBinding binding{.binding = 0,
        .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1,
        .stageFlags = vk::ShaderStageFlagBits::eCompute};
    auto descriptor_result = device.createDescriptorSetLayoutUnique({.bindingCount = 1,
                                                                    .pBindings = &binding});
    Require(descriptor_result.result == vk::Result::eSuccess, "Descriptor layout failed");
    auto descriptor_layout = std::move(descriptor_result.value);
    const auto raw_layout = *descriptor_layout;
    auto layout_result = device.createPipelineLayoutUnique({.setLayoutCount = 1,
                                                            .pSetLayouts = &raw_layout});
    Require(layout_result.result == vk::Result::eSuccess, "Pipeline layout failed");
    auto layout = std::move(layout_result.value);
    const auto shader = Vulkan::CompileSPV(words, device);
    auto pipeline_result = device.createComputePipelineUnique({}, vk::ComputePipelineCreateInfo{
        .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = shader, .pName = "main"},
        .layout = *layout});
    device.destroyShaderModule(shader);
    Require(pipeline_result.result == vk::Result::eSuccess, "Lane pipeline failed");
    auto pipeline = std::move(pipeline_result.value);
    const vk::DescriptorPoolSize pool_size{vk::DescriptorType::eStorageBuffer, 1};
    auto pool_result = device.createDescriptorPoolUnique({.maxSets = 1, .poolSizeCount = 1,
                                                          .pPoolSizes = &pool_size});
    Require(pool_result.result == vk::Result::eSuccess, "Descriptor pool failed");
    auto pool = std::move(pool_result.value);
    auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1,
                                               .pSetLayouts = &raw_layout});
    Require(sets.result == vk::Result::eSuccess, "Descriptor allocation failed");
    const auto descriptor = sets.value.front();
    const vk::DescriptorBufferInfo buffer_info{output.Handle(), guard, PayloadBytes};
    device.updateDescriptorSets(vk::WriteDescriptorSet{.dstSet = descriptor, .dstBinding = 0,
        .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer,
        .pBufferInfo = &buffer_info}, {});
    output.Fill(0, size, Canary);
    Barrier(scheduler, output, vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eComputeShader,
            vk::AccessFlagBits2::eShaderWrite);
    const auto commands = scheduler.CommandBuffer();
    commands.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    commands.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *layout, 0, descriptor, {});
    commands.dispatch(1, 1, 1);
    Barrier(scheduler, output,
            vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    commands.copyBuffer(output.Handle(), readback.Handle(), vk::BufferCopy{0, 0, size});
    Barrier(scheduler, readback, vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eHost,
            vk::AccessFlagBits2::eHostRead);
    scheduler.Finish();
    const auto* data = reinterpret_cast<const u32*>(readback.MapReadback());
    readback.InvalidateReadback();
    for (u32 i = 0; i < size / sizeof(u32); ++i) {
        if (i < guard / sizeof(u32) || i >= (guard + PayloadBytes) / sizeof(u32))
            Require(data[i] == Canary, "Lane shader changed a guard word");
    }
    const auto* values = data + guard / sizeof(u32);
    for (u32 local = 0; local < Invocations; ++local) {
        const u32 lane = values[Invocations + local];
        Require(lane < instance.SubgroupSize(), "Missing or invalid lane observation");
        const u32 expected = 1000u + (test == 0 ? lane ^ 16u : test == 1 ? lane ^ 3u
                                                      : test == 2 ? lane : 7u);
        if (values[local] != expected) {
            std::fprintf(stderr, "%s shuffle=%d local=%u lane=%u actual=%u expected=%u\n",
                         Names[test], shuffle, local, lane, values[local], expected);
            Require(false, "Production lane result disagrees with independent CPU oracle");
        }
    }
    std::printf("Lane GPU %s shuffle=%d subgroup=%u PASS outputs=64 guards=2\n",
                Names[test], shuffle, instance.SubgroupSize());
}
#include "shader_buffer_addtid_gpu.h"
} // namespace

int main(int argc, char** argv) {
    if (argc == 1) {
        std::puts("Lane GPU contract SKIP: supply --spirv-val and --output-dir for validated GPU execution");
        return 77;
    }
    try {
        std::filesystem::path validator, output;
        bool buffer_addtid{};
        bool preflight_only{};
        for (int i = 1; i < argc; ++i) {
            const std::string_view option{argv[i]};
            if (option == "--buffer-addtid") { buffer_addtid = true; continue; }
            if (option == "--preflight-only") { preflight_only = true; continue; }
            Require(i + 1 < argc, "Expected option value");
            if (option == "--spirv-val") validator = argv[++i];
            else if (option == "--output-dir") output = argv[++i];
            else Require(false, "Unknown option");
        }
        Require(!validator.empty() && !output.empty(), "Require --spirv-val and --output-dir");
        Require(!preflight_only || buffer_addtid, "--preflight-only requires --buffer-addtid");
        std::filesystem::create_directories(output);
        const auto path = std::filesystem::temp_directory_path() /
                          ("lumen-lane-gpu-contract-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("lane-gpu-contract.log");
        UserSettings.Load();
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::warn);
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen lane GPU contract", "lane-gpu-contract");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            const u32 subgroup = instance.SubgroupSize();
            Require(subgroup == 32 || subgroup == 64, "Fixture requires full 32/64-lane subgroups");
            if (buffer_addtid) {
                BufferAddTidGpu::Run(instance, scheduler, output, validator, !preflight_only);
            } else for (bool shuffle : {false, true}) {
                if (shuffle && !instance.IsSubgroupShuffleSupported(vk::ShaderStageFlagBits::eCompute))
                    continue;
                for (u32 test = 0; test < Names.size(); ++test) {
                    const auto words = Compile(test, subgroup, shuffle);
                    const auto module = output / (std::string{Names[test]} +
                                                  (shuffle ? "-shuffle.spv" : "-fallback.spv"));
                    Preflight(words, module, validator);
                    Check(instance, scheduler, words, test, shuffle);
                }
            }
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Lane GPU contract FAIL: %s\n", error.what());
        return 1;
    }
}
