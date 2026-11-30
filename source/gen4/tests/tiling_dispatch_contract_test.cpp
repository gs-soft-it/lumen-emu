// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <stdexcept>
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
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/tile_manager.h"
#include "video_core/texture_cache/tiling_transfer_span.h"
#include "tiling_dispatch_plan_checks.h"

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen tiling dispatch contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
} // namespace Core

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void Barrier(Vulkan::Scheduler& scheduler, vk::Buffer buffer, u64 size,
             vk::PipelineStageFlags2 source_stage, vk::AccessFlags2 source_access,
             vk::PipelineStageFlags2 destination_stage, vk::AccessFlags2 destination_access) {
    const vk::BufferMemoryBarrier2 barrier{
        .srcStageMask = source_stage, .srcAccessMask = source_access,
        .dstStageMask = destination_stage, .dstAccessMask = destination_access,
        .buffer = buffer, .offset = 0, .size = size};
    scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
        .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &barrier});
}

u32 Pattern(u32 index) {
    // Every position matters: a repeated clear color cannot detect duplicate,
    // missing or incorrectly flattened workgroups.
    return (index * 0x9e3779b9u) ^ (index >> 7) ^ 0x61c3a507u;
}

void Tile(VideoCore::TileManager& manager, VideoCore::Image& image,
          std::span<vk::BufferImageCopy> copies, VideoCore::Buffer& tiled,
          u32 offset, u32 bytes, bool known_address, bool preserve_padding) {
    const auto address = known_address ? tiled.BufferDeviceAddress() : 0;
#ifdef __APPLE__
    manager.TileImage(image, copies, tiled.Handle(), offset, bytes, tiled.SizeBytes(), preserve_padding, nullptr, address);
#else
    manager.TileImage(image, copies, tiled.Handle(), offset, bytes, tiled.SizeBytes(), preserve_padding, address);
#endif
}

void CheckRoundtrip(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                    u32 dimension, std::array<u32, 3> group_caps, bool tail = false,
                    bool prefix = false) {
    constexpr u32 Canary = 0x3c5a7e19;
    VideoCore::ImageInfo info{};
    info.type = AmdGpu::ImageType::Color2D;
    info.resources = {prefix ? 2u : 1u, 1};
    info.size = {tail ? dimension - 1 : dimension, dimension, 1};
    info.pitch = dimension;
    info.num_bits = 32;
    info.pixel_format = vk::Format::eR8G8B8A8Unorm;
    info.props.is_tiled = true;
    info.tile_mode = AmdGpu::TileMode::Display1DThin;
    info.array_mode = AmdGpu::GetArrayMode(info.tile_mode);
    info.UpdateSize();
    Require(info.mips_layout[0].size == u64(dimension) * dimension * sizeof(u32),
            "Roundtrip image unexpectedly has uninitialized padding");
    if (tail) {
        // The 7x8 copy with row pitch8 ends at word62. Truncate only the
        // unused final corner(7,7), whose microtile address is word63. This
        // gives the production shader a true63-job tail with legal copies.
        Require(dimension == 8, "Tail fixture must be a single microtile");
        info.guest_size -= sizeof(u32);
        info.mips_layout[0].size -= sizeof(u32);
    }
    const u32 transfer_bytes = prefix ? info.mips_layout[0].size : info.guest_size;
    const vk::BufferImageCopy image_copy{
        .bufferOffset = 0, .bufferRowLength = dimension, .bufferImageHeight = dimension,
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                            .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1},
        .imageExtent = {info.size.width, dimension, 1}};
    // Every positive GPU case is admitted against the exact logical buffers
    // before allocation or recording. The legacy failing scope is CPU-only.
    const auto transfer = VideoCore::PlanTilingTransferSpan(
        info, std::span{&image_copy, 1}, transfer_bytes, 0, transfer_bytes);
    Require(bool(transfer), "GPU fixture rejected a selected transfer before recording");
    const auto scoped_info = VideoCore::ScopeTilingTransfer(info, transfer);
    Require(VideoCore::ValidateTilingTransferScope(scoped_info, std::span{&image_copy, 1},
                transfer_bytes, 0, transfer_bytes) == VideoCore::TilingTransferError::None,
            "GPU fixture scope exceeds real source/destination capacity");
    const u32 guard = static_cast<u32>(Common::AlignUp(u64{256}, instance.StorageMinAlignment()));
    const u32 total = transfer_bytes + 2 * guard;
    const u32 readback_size = transfer_bytes + total;
    std::vector<u32> expected(transfer_bytes / sizeof(u32));
    for (u32 index = 0; index < expected.size(); ++index)
        expected[index] = tail && index % dimension == dimension - 1 ? Canary : Pattern(index);

    VideoCore::BlitHelper blit{instance, scheduler};
    Common::SlotVector<VideoCore::ImageView> views;
    VideoCore::Image image{instance, scheduler, blit, views, info};
    VideoCore::StreamBuffer upload{instance, scheduler, VideoCore::MemoryUsage::Upload,
                                   transfer_bytes};
    VideoCore::StreamBuffer parameters{instance, scheduler, VideoCore::MemoryUsage::Upload, 1_MB};
    VideoCore::Buffer tiled{instance, scheduler, VideoCore::MemoryUsage::DeviceLocal, 0,
        VideoCore::AllFlags | vk::BufferUsageFlagBits::eShaderDeviceAddress, total};
    VideoCore::Buffer readback{instance, scheduler, VideoCore::MemoryUsage::Download, 0,
                               VideoCore::AllFlags, readback_size};
    VideoCore::TileManager ordinary{instance, scheduler, parameters,
        VideoCore::TilingLimits{.max_workgroup_count = group_caps}};
    VideoCore::TileManager physical{instance, scheduler, parameters,
        VideoCore::TilingLimits{.max_workgroup_count = group_caps,
                               .max_storage_buffer_range = tail ? 128u : 4096u}};
    Require(transfer_bytes > (tail ? 128u : 4096u),
            "Physical fixture does not exceed its descriptor cap");
    struct Drain final {
        Vulkan::Scheduler& scheduler;
        ~Drain() { scheduler.Finish(); }
    } drain{scheduler};

    const auto upload_offset = upload.Copy(expected.data(), transfer_bytes);
    auto upload_copy = image_copy;
    upload_copy.bufferOffset = upload_offset;
    Barrier(scheduler, upload.Handle(), transfer_bytes,
            vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostWrite,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    image.Upload(std::span{&upload_copy, 1}, upload.Handle(), upload_offset);
    std::vector<u8> reference_tiled;

    // Both physical APIs are exercised: direct caller-provided addresses and
    // zero-address GPU-copy fallbacks for buffers owned by another subsystem.
    for (u32 path = 0; path < 3; ++path) {
        auto& manager = path == 0 ? ordinary : physical;
        const bool known_address = path == 1;
        Barrier(scheduler, tiled.Handle(), total,
                vk::PipelineStageFlagBits2::eAllCommands,
                vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
        scheduler.CommandBuffer().fillBuffer(tiled.Handle(), 0, total, Canary);
        auto download_copy = image_copy;
        Tile(manager, image, std::span{&download_copy, 1}, tiled,
             guard, transfer_bytes, known_address, tail || prefix);
        const auto address = known_address ? tiled.BufferDeviceAddress() : 0;
        const auto [linear, linear_offset] =
            manager.DetileImage(tiled.Handle(), guard, scoped_info, address);
        Barrier(scheduler, linear, linear_offset + transfer_bytes,
                vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryWrite,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        Barrier(scheduler, tiled.Handle(), total,
                vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryWrite,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        Barrier(scheduler, readback.Handle(), readback_size,
                vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
        scheduler.CommandBuffer().copyBuffer(linear, readback.Handle(),
            vk::BufferCopy{linear_offset, 0, transfer_bytes});
        scheduler.CommandBuffer().copyBuffer(tiled.Handle(), readback.Handle(),
            vk::BufferCopy{0, transfer_bytes, total});
        Barrier(scheduler, readback.Handle(), readback_size,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead);
        scheduler.Finish();
        const auto* bytes = readback.MapReadback();
        readback.InvalidateReadback();
        Require(std::memcmp(bytes, expected.data(), transfer_bytes) == 0,
                "Production tile/detile did not preserve every linear texel");
        const auto* tiled_words = reinterpret_cast<const u32*>(bytes + transfer_bytes);
        Require(std::all_of(tiled_words, tiled_words + guard / sizeof(u32),
                            [](u32 word) { return word == Canary; }) &&
                    std::all_of(tiled_words + (guard + transfer_bytes) / sizeof(u32),
                                tiled_words + total / sizeof(u32),
                                [](u32 word) { return word == Canary; }),
                "Production tile/detile changed nonzero-offset buffer guards");
        const auto* payload = bytes + transfer_bytes + guard;
        if (path == 0) reference_tiled.assign(payload, payload + transfer_bytes);
        else Require(std::equal(reference_tiled.begin(), reference_tiled.end(), payload),
                     "Physical and descriptor paths produced different guest tiled bytes");
        std::fprintf(stderr,
            "TILING_DISPATCH_GPU PASS dimension=%u texels=%u caps=%u,%u,%u "
            "path=%s linear_texels=all tiled_bytes=all guards=2 source_offset=%u "
            "selected_mips=%u image_mips=%u preflight=valid\n",
            dimension, transfer_bytes / 4, group_caps[0], group_caps[1], group_caps[2],
            path == 0 ? "descriptor" : known_address ? "physical-direct" : "physical-copy",
            guard, scoped_info.resources.levels, info.resources.levels);
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        const bool planner_only = argc == 2 && std::string_view{argv[1]} == "--planner-only";
        const bool prefix_only = argc == 2 && std::string_view{argv[1]} == "--prefix-only";
        Require(argc == 1 || planner_only || prefix_only, "Unknown tiling dispatch contract option");
        CheckTilingDispatchPlans();
        std::puts("Tiling dispatch CPU planner contract PASS");
        if (planner_only) return 0;
        const auto path = std::filesystem::temp_directory_path() /
                          ("lumen-tiling-dispatch-contract-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("tiling-dispatch-contract.log");
        UserSettings.Load();
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::info);
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen tiling dispatch contract",
                                       "tiling-dispatch-contract");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            CheckRoundtrip(instance, scheduler, 64, {3, 2, 127}, false, true);
            if (!prefix_only) {
                CheckRoundtrip(instance, scheduler, 64, {3, 2, 127});
                CheckRoundtrip(instance, scheduler, 8, {3, 2, 127}, true);
                CheckRoundtrip(instance, scheduler, 2048, {65535, 2, 1});
            }
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        std::puts("Production tiling dispatch and descriptor/physical roundtrip contract PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Tiling dispatch contract FAIL: %s\n", error.what());
        return 1;
    }
}
