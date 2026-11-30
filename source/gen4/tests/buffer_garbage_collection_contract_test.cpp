// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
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
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen buffer garbage collection contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
} // namespace Core

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
struct Mapping {
    Core::MemoryManager& memory;
    u64 bytes;
    void* data{};
    Mapping(Core::MemoryManager& memory_, u64 bytes_) : memory{memory_}, bytes{bytes_} {
        Require(memory.MapMemory(&data, 0, bytes,
                    Core::MemoryProt::CpuReadWrite | Core::MemoryProt::GpuReadWrite,
                    Core::MemoryMapFlags::NoFlags, Core::VMAType::Flexible,
                    "Buffer garbage collection contract") == 0, "Guest mapping failed");
        std::memset(data, 0, bytes);
    }
    ~Mapping() { memory.UnmapMemory(Address(), bytes); }
    VAddr Address() const { return reinterpret_cast<VAddr>(data); }
};
} // namespace

namespace VideoCore {
// Configure only the fixture's cache thresholds and clock. GPU transfers,
// tracker ownership, LRU traversal, unregister and deferred deletion are real.
class BufferGarbageCollectionContractTest final {
public:
    static void Check(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                      BufferCache& cache) {
        auto* memory = Core::Memory::Instance();
        constexpr u64 Granule = BufferCache::CACHING_PAGESIZE;
        constexpr u32 Count = 35;
        constexpr u32 Bytes = 2 * Granule;
        Mapping small{*memory, Count * 3 * Granule};
        std::array<VAddr, Count> addresses{};
        cache.trigger_gc_memory = std::numeric_limits<u64>::max();
        cache.critical_gc_memory = std::numeric_limits<u64>::max();
        cache.gc_tick = 0;
        for (u32 index = 0; index < Count; ++index) {
            addresses[index] = small.Address() + index * 3 * Granule;
            (void)cache.ObtainBuffer(addresses[index], Bytes, false);
        }
        cache.trigger_gc_memory = 0;
        for (const u64 tick : {0u, 79u, 159u}) {
            cache.gc_tick = tick;
            cache.RunGarbageCollector();
            for (const auto address : addresses)
                Require(cache.IsRegionRegistered(address, Bytes), "GC evicted a buffer before its minimum age");
        }
        cache.gc_tick = 200;
        // A clean, cached reuse must refresh LRU even when no upload occurs.
        (void)cache.ObtainBuffer(addresses[0], Bytes, false);
        cache.trigger_gc_memory = 0;
        cache.RunGarbageCollector();
        Require(cache.IsRegionRegistered(addresses[0], Bytes), "GC evicted a clean active buffer");
        unsigned deleted{};
        for (u32 index = 1; index < Count; ++index)
            deleted += !cache.IsRegionRegistered(addresses[index], Bytes);
        Require(deleted == 32, "GC did not evict exactly its normal 32-buffer budget");
        cache.RunGarbageCollector();
        for (u32 index = 1; index < Count; ++index)
            Require(!cache.IsRegionRegistered(addresses[index], Bytes), "GC left an eligible old buffer");
        Require(cache.IsRegionRegistered(addresses[0], Bytes), "Second GC evicted the recent buffer");
        scheduler.Finish();
        std::puts("BUFFER_GC recency_and_budget PASS cold_evicted=34 recent_retained=1 per_pass_limit=32");

        // Larger than the 32MiB readback ring: eviction must batch transfers,
        // publish all GPU-owned bytes, then re-create from the published backing.
        constexpr u32 Payload = 32_MB + Granule;
        constexpr u32 Pattern = 0x193d7ab5;
        constexpr u32 Canary = 0x5a6b7c8d;
        Mapping large{*memory, Payload + Granule};
        auto* words = static_cast<u32*>(large.data);
        std::fill(words + Payload / sizeof(u32), words + large.bytes / sizeof(u32), Canary);
        const auto [written, written_offset] = cache.ObtainBuffer(large.Address(), Payload, true);
        written->Fill(written_offset, Payload, Pattern);
        Require(cache.IsRegionGpuModified(large.Address(), Payload), "GPU fill did not mark ownership");
        Require(words[0] == 0, "GPU fill unexpectedly wrote CPU backing");
        cache.gc_tick += 200;
        cache.RunGarbageCollector();
        Require(!cache.IsRegionRegistered(large.Address(), Payload), "GC retained the old GPU buffer");
        Require(!cache.IsRegionGpuModified(large.Address(), Payload), "GC left GPU ownership after eviction");
        Require(std::all_of(words, words + Payload / sizeof(u32),
                            [](u32 value) { return value == Pattern; }), "GC lost GPU-written bytes");
        Require(std::all_of(words + Payload / sizeof(u32), words + large.bytes / sizeof(u32),
                            [](u32 value) { return value == Canary; }), "GC overwrote a neighboring page");
        const auto [replacement, offset] = cache.ObtainBuffer(large.Address(), Payload, false);
        Buffer readback{instance, scheduler, MemoryUsage::Download, 0, AllFlags, Payload};
        const vk::BufferMemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            .buffer = replacement->Handle(), .offset = offset, .size = Payload};
        scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &before});
        scheduler.CommandBuffer().copyBuffer(replacement->Handle(), readback.Handle(),
                                             vk::BufferCopy{offset, 0, Payload});
        const vk::BufferMemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
            .buffer = readback.Handle(), .offset = 0, .size = Payload};
        scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &after});
        scheduler.Finish();
        const auto* copied = reinterpret_cast<const u32*>(readback.MapReadback());
        readback.InvalidateReadback();
        Require(std::all_of(copied, copied + Payload / sizeof(u32),
                            [](u32 value) { return value == Pattern; }), "Recreated cache buffer lost published data");
        std::puts("BUFFER_GC large_gpu_writeback_and_reupload PASS bytes=33570816 neighbor_guard=16384");
        cache.trigger_gc_memory = std::numeric_limits<u64>::max();
        scheduler.Finish();
    }
};
} // namespace VideoCore

int main() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("lumen-buffer-gc-contract-" + std::to_string(getpid()));
    try {
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("buffer-gc-contract.log");
        UserSettings.Load();
        EmulatorSettings.SetReadbacksMode(GpuReadbacksMode::Disabled);
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::info);
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen buffer GC contract", "buffer-gc-contract");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            AmdGpu::Liverpool liverpool;
            Vulkan::Rasterizer rasterizer(instance, scheduler, &liverpool);
            std::exception_ptr failure;
            liverpool.SendCommand<true>([&] {
                try {
                    VideoCore::BufferGarbageCollectionContractTest::Check(
                        instance, scheduler, rasterizer.GetBufferCache());
                } catch (...) {
                    failure = std::current_exception();
                    scheduler.Finish();
                }
            });
            if (failure) std::rethrow_exception(failure);
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        std::puts("BUFFER_GARBAGE_COLLECTION_CONTRACT PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "BUFFER_GARBAGE_COLLECTION_CONTRACT FAIL: %s\n", error.what());
        return 1;
    }
}
