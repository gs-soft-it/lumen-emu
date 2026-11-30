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
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen texture garbage collection contract";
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
// Use actual cache image registration, GPU clears, collector traversal and
// deferred destruction. Only fixture thresholds/clock/ownership are set here.
class TextureGarbageCollectionContractTest final {
public:
    static void Check(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                      TextureCache& cache) {
        constexpr u64 Granule = 16_KB;
        constexpr u32 DirtyCount = 44, CleanCount = 25, RecentCount = 2;
        constexpr u32 Count = DirtyCount + CleanCount + RecentCount;
        constexpr u32 Width = 16, ImageBytes = Width * Width * 4;
        constexpr u32 Canary = 0x6a4c2e17, Guard = 4096;
        auto* memory = Core::Memory::Instance();
        Mapping mapping{*memory, Count * Granule};
        cache.trigger_gc_memory = std::numeric_limits<u64>::max();
        cache.pressure_gc_memory = 0;
        cache.critical_gc_memory = std::numeric_limits<u64>::max();
        cache.gc_tick = 0;
        std::array<ImageId, Count> ids{};
        for (u32 index = 0; index < Count; ++index) {
            ImageInfo info{};
            info.guest_address = mapping.Address() + index * Granule;
            info.pixel_format = vk::Format::eR8G8B8A8Unorm;
            info.type = AmdGpu::ImageType::Color2D;
            info.resources = {1, 1};
            info.size = {Width, Width, 1};
            info.pitch = Width;
            info.num_bits = 32;
            info.tile_mode = index < DirtyCount && index % 2 == 0
                ? AmdGpu::TileMode::Thin1DThin : AmdGpu::TileMode::DisplayLinearGeneral;
            info.array_mode = AmdGpu::GetArrayMode(info.tile_mode);
            info.props.is_tiled = info.IsTiled();
            info.UpdateSize();
            Require(info.guest_size <= Granule, "Fixture image exceeds its guest page");
            ids[index] = cache.slot_images.insert(instance, scheduler, cache.blit_helper,
                                                   cache.slot_image_views, info);
            cache.RegisterImage(ids[index]);
            auto& image = cache.slot_images[ids[index]];
            if (index < DirtyCount) {
                const vk::ClearColorValue color{std::array<float, 4>{
                    (index & 1) ? 1.f : 0.f, (index & 2) ? 1.f : 0.f,
                    (index & 4) ? 1.f : 0.f, 1.f}};
                image.Transit(vk::ImageLayout::eTransferDstOptimal,
                              vk::AccessFlagBits2::eTransferWrite, {});
                const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
                scheduler.CommandBuffer().clearColorImage(image.GetImage(),
                    vk::ImageLayout::eTransferDstOptimal, color, range);
                image.flags &= ~ImageFlagBits::Dirty;
                image.flags |= ImageFlagBits::GpuModified;
                Require(image.SafeToDownload(), "Fixture GPU image is not GPU-owned");
            }
        }
        cache.gc_tick = 200;
        for (u32 index = DirtyCount + CleanCount; index < Count; ++index)
            cache.TouchImage(cache.slot_images[ids[index]]);
        cache.trigger_gc_memory = 0;
        cache.RunGarbageCollector();
        const auto registered = [&](u32 index) {
            return True(cache.slot_images[ids[index]].flags & ImageFlagBits::Registered);
        };
        unsigned deleted{};
        for (u32 index = DirtyCount; index < DirtyCount + CleanCount; ++index)
            deleted += !registered(index);
        Require(deleted == 20, "Unevictable LRU prefix starved the 20-image deletion quota");
        cache.RunGarbageCollector();
        for (u32 index = DirtyCount; index < DirtyCount + CleanCount; ++index)
            Require(!registered(index), "Reclaimable image remained behind the dirty prefix");
        for (u32 index = 0; index < DirtyCount; ++index)
            Require(registered(index) && cache.slot_images[ids[index]].SafeToDownload(),
                    "Collector discarded or changed an excluded GPU-owned image");
        for (u32 index = DirtyCount + CleanCount; index < Count; ++index)
            Require(registered(index), "Collector discarded a recent image");
        scheduler.Finish();

        // The skipped images must retain their GPU contents. A direct transfer
        // readback here verifies preservation without teaching GC a tiled downloader.
        Buffer readback{instance, scheduler, MemoryUsage::Download, 0, AllFlags,
                        DirtyCount * ImageBytes + 2 * Guard};
        readback.Fill(0, readback.SizeBytes(), Canary);
        const vk::BufferMemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .buffer = readback.Handle(), .offset = 0, .size = readback.SizeBytes()};
        scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &before});
        for (u32 index = 0; index < DirtyCount; ++index) {
            auto& image = cache.slot_images[ids[index]];
            image.Transit(vk::ImageLayout::eTransferSrcOptimal,
                          vk::AccessFlagBits2::eTransferRead, {});
            const vk::BufferImageCopy copy{
                .bufferOffset = Guard + index * ImageBytes,
                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .imageExtent = {Width, Width, 1}};
            scheduler.CommandBuffer().copyImageToBuffer(image.GetImage(),
                vk::ImageLayout::eTransferSrcOptimal, readback.Handle(), copy);
        }
        const vk::BufferMemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
            .buffer = readback.Handle(), .offset = 0, .size = readback.SizeBytes()};
        scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &after});
        scheduler.Finish();
        const auto* words = reinterpret_cast<const u32*>(readback.MapReadback());
        readback.InvalidateReadback();
        Require(std::all_of(words, words + Guard / sizeof(u32),
                            [](u32 value) { return value == Canary; }), "Readback head guard changed");
        const auto* tail = words + (Guard + DirtyCount * ImageBytes) / sizeof(u32);
        Require(std::all_of(tail, tail + Guard / sizeof(u32),
                            [](u32 value) { return value == Canary; }), "Readback tail guard changed");
        for (u32 index = 0; index < DirtyCount; ++index) {
            const u32 expected = 0xff000000 | ((index & 1) ? 0xff : 0) |
                ((index & 2) ? 0xff00 : 0) | ((index & 4) ? 0xff0000 : 0);
            const auto* pixels = words + (Guard + index * ImageBytes) / sizeof(u32);
            Require(std::all_of(pixels, pixels + Width * Width,
                                [=](u32 value) { return value == expected; }),
                    "Excluded image lost GPU content during collection");
        }
        Require(std::all_of(static_cast<const u8*>(mapping.data),
                            static_cast<const u8*>(mapping.data) + mapping.bytes,
                            [](u8 value) { return value == 0; }),
                "Collector downloaded excluded image bytes to the guest");
        cache.trigger_gc_memory = std::numeric_limits<u64>::max();
        std::puts("TEXTURE_GC_STARVATION PASS skipped_gpu_dirty=44 tiled=22 linear_general=22 "
                  "clean_evicted=25 passes=20+5 recent_retained=2 gpu_pixels=11264 guards=8192");
        scheduler.Finish();
    }
};
} // namespace VideoCore

int main() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("lumen-texture-gc-contract-" + std::to_string(getpid()));
    try {
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("texture-gc-contract.log");
        UserSettings.Load();
        EmulatorSettings.SetReadbacksMode(GpuReadbacksMode::Disabled);
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::info);
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen texture GC contract", "texture-gc-contract");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            AmdGpu::Liverpool liverpool;
            Vulkan::Rasterizer rasterizer(instance, scheduler, &liverpool);
            std::exception_ptr failure;
            liverpool.SendCommand<true>([&] {
                try {
                    VideoCore::TextureGarbageCollectionContractTest::Check(
                        instance, scheduler, rasterizer.GetTextureCache());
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
        std::puts("TEXTURE_GARBAGE_COLLECTION_CONTRACT PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "TEXTURE_GARBAGE_COLLECTION_CONTRACT FAIL: %s\n", error.what());
        return 1;
    }
}
