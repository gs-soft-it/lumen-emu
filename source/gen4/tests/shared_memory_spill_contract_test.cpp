// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <unistd.h>
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/memory.h"
#include "core/user_settings.h"
#include "input/controller.h"
#include "sdl_window.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/shared_memory_spill.h"

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen shared memory spill contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
} // namespace Core

namespace Vulkan {
class SharedMemorySpillContractTest final {
public:
    static void RunCase(const Instance& instance, Scheduler& scheduler,
                        AmdGpu::Liverpool& liverpool, Rasterizer& rasterizer,
                        u32 lds_units, u32 groups) {
        constexpr u32 Marker = 0x47a5d281;
        constexpr u32 GpuValue = 0xe91b63ac;
        constexpr u32 FlatBytes = 256;
        auto& cs = liverpool.GetCsRegs();
        cs.settings.lds_dwords = lds_units;
        cs.dim_x = groups;
        const u64 expected_bytes = u64{lds_units} * 512 * groups;
        cs.dim_y = 1;
        cs.dim_z = 1;
        Shader::Info stage{};
        stage.stage = Shader::Stage::Compute;
        stage.l_stage = Shader::LogicalStage::Compute;
        stage.buffers.push_back({.used_types = Shader::IR::Type::U32,
                                 .buffer_type = Shader::BufferType::SharedMemory,
                                 .is_written = true});
        const auto bind = [&] {
            rasterizer.set_write_index = 0;
            rasterizer.set_writes.resize(stage.buffers.size());
            rasterizer.buffer_infos.clear();
            rasterizer.buffer_barriers.clear();
            Shader::Backend::Bindings bindings{};
            Shader::PushData push{};
#if defined(__APPLE__)
            rasterizer.BindBuffers(stage, bindings, push, false);
#else
            rasterizer.BindBuffers(stage, bindings, push);
#endif
        };
        bind();
        const auto lds = rasterizer.buffer_infos[0];
        // A ring reservation later in binding may submit. The writable resource
        // must stay alive past that boundary until its actual dispatch is recorded.
        scheduler.Finish();
        scheduler.PopPendingOperations();
        // A subsequent dispatch may publish its uniforms before this command
        // buffer is submitted. Its upload must not reuse the first dispatch's LDS.
        stage.buffers.clear();
        stage.buffers.push_back({.used_types = Shader::IR::Type::U32,
                                 .buffer_type = Shader::BufferType::Flatbuf});
        stage.flattened_ud_buf.assign(FlatBytes / sizeof(u32), Marker);
        bind();
        const auto flat = rasterizer.buffer_infos[0];
        const bool overlap = lds.buffer == flat.buffer && lds.offset < flat.offset + flat.range &&
                             flat.offset < lds.offset + lds.range;
        const bool aligned = lds.offset % instance.StorageMinAlignment() == 0 &&
                             flat.offset % instance.StorageMinAlignment() == 0;

        // Exercise the writable range returned by the production binder on the
        // GPU. A later flat buffer must retain its host-published data.
        VideoCore::Buffer readback{instance, scheduler, VideoCore::MemoryUsage::Download,
                                   0, VideoCore::AllFlags, FlatBytes + 8};
        const auto command = scheduler.CommandBuffer();
        const vk::MemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eHost,
            .srcAccessMask = vk::AccessFlagBits2::eHostWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite |
                             vk::AccessFlagBits2::eTransferRead};
        command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                                    .pMemoryBarriers = &before});
        const std::array<vk::BufferCopy, 2> zero_checks{{
            {lds.offset, FlatBytes, 4}, {lds.offset + lds.range - 4, FlatBytes + 4, 4}}};
        command.copyBuffer(lds.buffer, readback.Handle(), zero_checks);
        const vk::MemoryBarrier2 write_after_read{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite};
        command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                                    .pMemoryBarriers = &write_after_read});
        command.fillBuffer(lds.buffer, lds.offset, lds.range, GpuValue);
        const vk::MemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
        command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                                    .pMemoryBarriers = &after});
        command.copyBuffer(flat.buffer, readback.Handle(), vk::BufferCopy{
            .srcOffset = flat.offset, .dstOffset = 0, .size = FlatBytes});
        RetireSharedMemoryBuffer(scheduler, rasterizer.shared_memory_spill_buffer);
        scheduler.Finish();
        readback.InvalidateReadback();
        const auto* words = reinterpret_cast<const u32*>(readback.MapReadback());
        const bool preserved = words && std::all_of(words, words + FlatBytes / sizeof(u32),
                                                    [](u32 word) { return word == Marker; });
        std::fprintf(stderr, "SHARED_MEMORY_SPILL_BINDING lds_offset=%llu lds_bytes=%llu "
            "flat_offset=%llu overlap=%u aligned=%u flat_preserved=%u first_word=%08x\n",
            static_cast<unsigned long long>(lds.offset),
            static_cast<unsigned long long>(lds.range),
            static_cast<unsigned long long>(flat.offset), overlap, aligned, preserved,
            words ? words[0] : 0);
        if (overlap || !aligned || !preserved || lds.range != expected_bytes ||
            words[FlatBytes / sizeof(u32)] != 0 || words[FlatBytes / sizeof(u32) + 1] != 0) {
            throw std::runtime_error("Shared memory spill aliases a later production flat buffer");
        }
    }

    static void CheckIndirectSnapshot(const Instance& instance, Scheduler& scheduler,
                                      Rasterizer& rasterizer) {
        auto* memory = Core::Memory::Instance();
        void* mapping{};
        if (memory->MapMemory(&mapping, 0, 16_KB, Core::MemoryProt::CpuReadWrite |
                Core::MemoryProt::GpuReadWrite, Core::MemoryMapFlags::NoFlags,
                Core::VMAType::Flexible, "Shared-memory indirect arguments") != 0) {
            throw std::runtime_error("Cannot create indirect argument backing");
        }
        auto* cpu = static_cast<volatile u32*>(mapping);
        cpu[0] = cpu[1] = cpu[2] = 1;
        const auto address = reinterpret_cast<VAddr>(mapping);
        auto& cache = rasterizer.GetBufferCache();
        const auto [writer, writer_offset] = cache.ObtainBuffer(address, 12, true);
        writer->Fill(writer_offset, 4, 7);
        writer->Fill(writer_offset + 4, 4, 3);
        writer->Fill(writer_offset + 8, 4, 2);
        const auto [source, source_offset] = cache.ObtainBuffer(address, 12, false);
        auto snapshot = SnapshotSharedMemoryIndirectArguments(instance, scheduler,
                                                              *source, source_offset);
        const bool live = snapshot.groups == std::array<u32, 3>{7, 3, 2};
        const bool cpu_unchanged = cpu[0] == 1 && cpu[1] == 1 && cpu[2] == 1;
        std::fprintf(stderr, "SHARED_MEMORY_INDIRECT_SNAPSHOT gpu_live=%u cpu_unchanged=%u "
            "groups=%ux%ux%u\n", live, cpu_unchanged,
            snapshot.groups[0], snapshot.groups[1], snapshot.groups[2]);
        RetireSharedMemoryBuffer(scheduler, snapshot.buffer);
        scheduler.Finish();
        if (memory->UnmapMemory(address, 16_KB) != 0 || !live || !cpu_unchanged) {
            throw std::runtime_error("Indirect spill sizing did not preserve GPU argument ownership");
        }
    }

    static void Run(const Instance& instance, Scheduler& scheduler,
                    AmdGpu::Liverpool& liverpool, Rasterizer& rasterizer) {
        if (SharedMemorySpillSize(65536, {65536, 1, 1}, 0xffffffffu).has_value() ||
            SharedMemorySpillSize(65536, {0xffffffffu, 0xffffffffu, 0xffffffffu},
                                  0xffffffffu).has_value() ||
            SharedMemorySpillSize(65536, {2049, 1, 1}, 128_MB).has_value() ||
            SharedMemorySpillSize(65536, {0, 0xffffffffu, 0xffffffffu}, 128_MB) != 0 ||
            SharedMemorySpillSize(65536, {2048, 1, 1}, 128_MB) != 128_MB) {
            throw std::runtime_error("Shared memory spill size lost bounds or overflow checks");
        }
        RunCase(instance, scheduler, liverpool, rasterizer, 2, 4);
        RunCase(instance, scheduler, liverpool, rasterizer, 128, 1040); // 65 MiB, beyond stream.
        CheckIndirectSnapshot(instance, scheduler, rasterizer);
        std::fprintf(stderr, "SHARED_MEMORY_SPILL_CONTRACT PASS cases=2 oversized_bytes=%u "
            "overflow_rejected=1 real_range_checked=1 lifetime_across_submit=1\n", 65 * 1024 * 1024);
    }
};
} // namespace Vulkan

int main() {
    try {
        const auto path = std::filesystem::temp_directory_path() /
                          ("lumen-shared-memory-spill-contract-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("shared-memory-spill-contract.log");
        UserSettings.Load();
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen shared memory spill contract",
                                       "shared-memory-spill-contract");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            AmdGpu::Liverpool liverpool;
            Vulkan::Rasterizer rasterizer(instance, scheduler, &liverpool);
            std::exception_ptr failure;
            liverpool.SendCommand<true>([&] {
                try { Vulkan::SharedMemorySpillContractTest::Run(instance, scheduler, liverpool,
                                                                rasterizer); }
                catch (...) {
                    failure = std::current_exception();
                    scheduler.Finish();
                }
            });
            if (failure) std::rethrow_exception(failure);
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        std::puts("Production shared memory spill lifetime contract PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Shared memory spill contract FAIL: %s\n", error.what());
        return 1;
    }
}
