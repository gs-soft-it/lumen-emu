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
#include <vector>
#include <unistd.h>
#include <vk_mem_alloc.h>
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
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/image_copy_plan.h"

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen image copy scratch contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
} // namespace Core

namespace {
constexpr u64 Guard = 256;
constexpr u32 Canary = 0xa5a5a5a5;
using VideoCore::Buffer;
using VideoCore::Image;
using VideoCore::MemoryUsage;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename F>
void Reject(F&& operation, const char* message) {
    bool rejected{};
    try { operation(); } catch (const std::runtime_error&) { rejected = true; }
    Require(rejected, message);
}

void CheckPlanner() {
    const auto info = [](vk::Format format) {
        return vk::ImageCreateInfo{.imageType = vk::ImageType::e2D, .format = format,
            .extent = {19, 11, 1}, .mipLevels = 3, .arrayLayers = 2,
            .samples = vk::SampleCountFlagBits::e1};
    };
    const auto depth = vk::ImageAspectFlagBits::eDepth;
    const auto color = vk::ImageAspectFlagBits::eColor;
    const auto plan = [&](vk::Format source, vk::Format destination, u32 bytes) {
        const auto result = VideoCore::PlanImageBufferCopy(info(source), depth,
                                                           info(destination), color, Guard);
        Require(result.scratch_bytes == 19 * 11 * 2 * bytes && result.regions.size() == 3,
                "Depth aspect footprint includes stencil or guest padding");
        for (u32 mip = 0; mip < 3; ++mip) {
            Require(result.regions[mip].bufferOffset == Guard &&
                        result.regions[mip].imageSubresource.mipLevel == mip &&
                        result.regions[mip].imageSubresource.layerCount == 2,
                    "Planner lost a mip, layer or scratch offset");
        }
    };
    plan(vk::Format::eD16Unorm, vk::Format::eR16Uint, 2);
    plan(vk::Format::eD16UnormS8Uint, vk::Format::eR16Uint, 2);
    plan(vk::Format::eD24UnormS8Uint, vk::Format::eR32Uint, 4);
    plan(vk::Format::eD32SfloatS8Uint, vk::Format::eR32Sfloat, 4);
    auto source = info(vk::Format::eR32Uint);
    auto destination = source;
    destination.extent.width = 18;
    Reject([&] { VideoCore::PlanImageBufferCopy(source, color, destination, color); },
           "Planner accepted a destination smaller than source");
    destination = source;
    source.samples = vk::SampleCountFlagBits::e4;
    Reject([&] { VideoCore::PlanImageBufferCopy(source, color, destination, color); },
           "Planner accepted multisampling");
    source = destination;
    source.extent.width = 0;
    Reject([&] { VideoCore::PlanImageBufferCopy(source, color, destination, color); },
           "Planner accepted a zero extent");
    Reject([&] { VideoCore::PlanImageBufferCopy(info(vk::Format::eD16Unorm), depth,
                   info(vk::Format::eR16Uint), color, 2); },
           "Planner accepted depth offset not aligned to four bytes");
    Reject([&] { VideoCore::PlanImageBufferCopy(info(vk::Format::eD32Sfloat), depth,
                   info(vk::Format::eR16Uint), color); },
           "Planner accepted promoted depth with incompatible color footprint");
    Reject([&] { VideoCore::PlanImageBufferCopy(info(vk::Format::eD32SfloatS8Uint),
                   depth | vk::ImageAspectFlagBits::eStencil, info(vk::Format::eR32Sfloat), color); },
           "Planner accepted combined depth/stencil buffer aspect");
    source = info(vk::Format::eR32Uint);
    source.imageType = vk::ImageType::e3D;
    source.extent = vk::Extent3D{~0u, ~0u, ~0u};
    source.arrayLayers = 1;
    destination = source;
    Reject([&] { VideoCore::PlanImageBufferCopy(source, color, destination, color); },
           "Planner accepted footprint multiplication overflow");
    source = destination = info(vk::Format::eR32Uint);
    Reject([&] { VideoCore::PlanImageBufferCopy(source, color, destination, color,
                   std::numeric_limits<u64>::max() - 3); },
           "Planner accepted offset plus footprint overflow");
    source = destination = info(vk::Format::eBc1RgbaUnormBlock);
    source.extent = destination.extent = vk::Extent3D{7, 5, 1};
    const auto bc = VideoCore::PlanImageBufferCopy(source, color, destination, color);
    Require(bc.scratch_bytes == 64 && bc.regions.size() == 3,
            "BC edge dimensions were rounded down or multiplied by texels");
    destination.extent.width = 8;
    Reject([&] { VideoCore::PlanImageBufferCopy(source, color, destination, color); },
           "Planner accepted a partial BC block away from destination edge");
    std::puts("IMAGE_COPY planner PASS depth_aspects=4 bc_edge=1 invalid_and_overflow=1");
}

struct Counts { u32 count; u64 bytes; bool operator==(const Counts&) const = default; };
Counts Allocations(const Vulkan::Instance& instance) {
    VmaTotalStatistics statistics{};
    vmaCalculateStatistics(instance.GetAllocator(), &statistics);
    return {statistics.total.statistics.allocationCount, statistics.total.statistics.allocationBytes};
}

struct Drain { Vulkan::Scheduler& scheduler; ~Drain() { scheduler.Finish(); } };

void Barrier(Vulkan::Scheduler& scheduler, vk::PipelineStageFlags2 source_stage,
             vk::AccessFlags2 source_access, vk::PipelineStageFlags2 destination_stage,
             vk::AccessFlags2 destination_access) {
    const vk::MemoryBarrier2 barrier{.srcStageMask = source_stage, .srcAccessMask = source_access,
        .dstStageMask = destination_stage, .dstAccessMask = destination_access};
    scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

void TransferBarrier(Vulkan::Scheduler& scheduler) {
    Barrier(scheduler, vk::PipelineStageFlagBits2::eAllCommands,
            vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite);
}

VideoCore::ImageInfo Info(vk::Format format, u32 width, u32 height, bool depth = false,
                         bool block = false) {
    VideoCore::ImageInfo info{};
    info.type = AmdGpu::ImageType::Color2DArray;
    info.size = {width, height, 1};
    info.pitch = width;
    info.resources = {3, 2};
    info.num_bits = block ? 64 : format == vk::Format::eD16Unorm ||
                                    format == vk::Format::eR16Uint ? 16 : 32;
    info.num_samples = 1;
    info.pixel_format = format;
    info.props.is_depth = depth;
    info.props.is_block = block;
    info.tile_mode = AmdGpu::TileMode::DisplayLinearAligned;
    info.array_mode = AmdGpu::GetArrayMode(info.tile_mode);
    info.UpdateSize();
    return info;
}

// Only admission mirrors the production flags. The transfer oracle below is
// independently packed and never uses either production copy planner.
bool Supported(const Vulkan::Instance& instance, const VideoCore::ImageInfo& info) {
    auto usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eSampled;
    auto features = vk::FormatFeatureFlagBits2::eTransferSrc |
                    vk::FormatFeatureFlagBits2::eTransferDst |
                    vk::FormatFeatureFlagBits2::eSampledImage;
    auto flags = vk::ImageCreateFlagBits::eMutableFormat | vk::ImageCreateFlagBits::eExtendedUsage;
    if (info.props.is_depth) {
        usage |= vk::ImageUsageFlagBits::eDepthStencilAttachment;
        features |= vk::FormatFeatureFlagBits2::eDepthStencilAttachment;
    } else {
        usage |= vk::ImageUsageFlagBits::eStorage;
        if (!info.props.is_block) {
            usage |= vk::ImageUsageFlagBits::eColorAttachment;
            features |= vk::FormatFeatureFlagBits2::eColorAttachment;
            if (instance.IsAttachmentFeedbackLoopLayoutSupported()) {
                usage |= vk::ImageUsageFlagBits::eAttachmentFeedbackLoopEXT;
            }
        } else if (instance.IsBlockTexelViewSupported()) {
            flags |= vk::ImageCreateFlagBits::eBlockTexelViewCompatible;
        }
    }
    const auto actual = instance.GetSupportedFormat(info.pixel_format, features);
    const auto result = instance.GetPhysicalDevice().getImageFormatProperties2(
        vk::PhysicalDeviceImageFormatInfo2{.format = actual, .type = vk::ImageType::e2D,
            .tiling = vk::ImageTiling::eOptimal, .usage = usage, .flags = flags});
    return result.result == vk::Result::eSuccess;
}

struct Layout {
    std::vector<vk::BufferImageCopy> copies;
    std::vector<u8> expected;
    u64 scratch_bytes{};
};

Layout Pack(const VideoCore::ImageInfo& info, u32 seed, bool floating_depth) {
    Layout layout;
    const u32 block = info.props.is_block ? 4 : 1;
    const u32 element = info.num_bits / 8;
    u64 position = Guard;
    layout.expected.resize(Guard, 0xa5);
    for (u32 mip = 0; mip < info.resources.levels; ++mip) {
        const u32 width = std::max(info.size.width >> mip, 1u);
        const u32 height = std::max(info.size.height >> mip, 1u);
        const u64 layer_bytes = u64{(width + block - 1) / block} *
                                ((height + block - 1) / block) * element;
        const u64 bytes = layer_bytes * info.resources.layers;
        layout.scratch_bytes = std::max(layout.scratch_bytes, bytes);
        layout.copies.push_back(vk::BufferImageCopy{.bufferOffset = position,
            .imageSubresource = {info.props.is_depth ? vk::ImageAspectFlagBits::eDepth :
                                vk::ImageAspectFlagBits::eColor, mip, 0, info.resources.layers},
            .imageExtent = {width, height, 1}});
        layout.expected.resize(position + bytes, 0xa5);
        for (u32 layer = 0; layer < info.resources.layers; ++layer) {
            for (u64 byte = 0; byte < layer_bytes; byte += 4) {
                u32 word = seed ^ (0x9e3779b9u * (mip + 1)) ^ (0x45d9f3bu * (layer + 1)) ^
                           (0x7feb352du * static_cast<u32>(byte / 4 + 1));
                if (floating_depth) word = 0x3e800000u | (word & 0x007fffffu);
                std::memcpy(layout.expected.data() + position + layer * layer_bytes + byte,
                            &word, std::min<u64>(4, layer_bytes - byte));
            }
        }
        position = (position + bytes + 15) & ~u64{15};
        position += Guard;
        layout.expected.resize(position, 0xa5);
    }
    return layout;
}

struct CopyCase {
    const char* name;
    Layout layout;
    Image source;
    Image destination;
    VideoCore::StreamBuffer upload;
    Buffer readback;

    CopyCase(const char* name_, const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
             VideoCore::BlitHelper& blit, Common::SlotVector<VideoCore::ImageView>& views,
             const VideoCore::ImageInfo& src, const VideoCore::ImageInfo& dst, u32 seed,
             bool floating_depth = false)
        : name{name_}, layout{Pack(src, seed, floating_depth)},
          source{instance, scheduler, blit, views, src},
          destination{instance, scheduler, blit, views, dst},
          upload{instance, scheduler, MemoryUsage::Upload, layout.expected.size()},
          readback{instance, scheduler, MemoryUsage::Download, 0, VideoCore::AllFlags,
                   layout.expected.size()} {}

    void Upload(Vulkan::Scheduler& scheduler) {
        const auto base = upload.Copy(layout.expected.data(), layout.expected.size(), 16);
        auto copies = layout.copies;
        for (auto& copy : copies) copy.bufferOffset += base;
        Barrier(scheduler, vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostWrite,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        source.Transit(vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite, {});
        scheduler.CommandBuffer().copyBufferToImage(upload.Handle(), source.GetImage(),
                                                    vk::ImageLayout::eTransferDstOptimal, copies);
    }

    void Record(Vulkan::Scheduler& scheduler, Buffer& scratch, Buffer& guards, u64 guard_offset) {
        Require(destination.CopyImageBufferSize(source) == layout.scratch_bytes,
                "Runtime scratch footprint differs from independent tightly packed extent");
        TransferBarrier(scheduler);
        scratch.Fill(0, scratch.SizeBytes(), Canary);
        TransferBarrier(scheduler);
        destination.CopyImageWithBuffer(source, scratch, Guard);
        TransferBarrier(scheduler);
        const std::array<vk::BufferCopy, 2> copies{{{0, guard_offset, Guard},
            {scratch.SizeBytes() - Guard, guard_offset + Guard, Guard}}};
        scheduler.CommandBuffer().copyBuffer(scratch.Handle(), guards.Handle(), copies);
        readback.Fill(0, readback.SizeBytes(), Canary);
        TransferBarrier(scheduler);
        destination.Transit(vk::ImageLayout::eTransferSrcOptimal,
                            vk::AccessFlagBits2::eTransferRead, {});
        auto downloads = layout.copies;
        for (auto& copy : downloads) {
            copy.imageSubresource.aspectMask = destination.aspect_mask &
                                              ~vk::ImageAspectFlagBits::eStencil;
        }
        scheduler.CommandBuffer().copyImageToBuffer(destination.GetImage(),
            vk::ImageLayout::eTransferSrcOptimal, readback.Handle(), downloads);
        Barrier(scheduler, vk::PipelineStageFlagBits2::eTransfer,
                vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eHost,
                vk::AccessFlagBits2::eHostRead);
    }

    void Verify() {
        const auto* bytes = readback.MapReadback();
        Require(bytes != nullptr, "Readback is not host visible");
        readback.InvalidateReadback();
        for (u64 offset = 0; offset < layout.expected.size(); ++offset) {
            if (bytes[offset] != layout.expected[offset]) {
                std::fprintf(stderr, "IMAGE_COPY mismatch case=%s offset=%llu actual=%u expected=%u\n",
                    name, static_cast<unsigned long long>(offset), bytes[offset], layout.expected[offset]);
                throw std::runtime_error("Image copy corrupted a mip, layer or readback guard");
            }
        }
        std::printf("IMAGE_COPY case=%s PASS mips=3 layers=2 scratch=%llu byte_oracle=1 guards=1\n",
                    name, static_cast<unsigned long long>(layout.scratch_bytes));
    }
};

void VerifyGuards(Buffer& guards, u64 bytes) {
    const auto* mapped = guards.MapReadback();
    Require(mapped != nullptr, "Scratch guard readback is not host visible");
    guards.InvalidateReadback();
    for (u64 i = 0; i < bytes; ++i) {
        Require(mapped[i] == 0xa5, "Image copy wrote outside scratch range");
    }
}

void CheckGpu(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
              Vulkan::Rasterizer& rasterizer) {
    auto& cache = rasterizer.GetBufferCache();
    VideoCore::BlitHelper blit{instance, scheduler};
    Common::SlotVector<VideoCore::ImageView> views;
    const auto small_info = Info(vk::Format::eR32Uint, 19, 11);
    const auto large_info = Info(vk::Format::eR32Uint, 257, 129);
    CopyCase small{"small", instance, scheduler, blit, views, small_info, small_info, 11};
    CopyCase large{"grown", instance, scheduler, blit, views, large_info, large_info, 17};
    Buffer guards{instance, scheduler, MemoryUsage::Download, 0, VideoCore::AllFlags, 4 * Guard};
    Drain drain{scheduler};
    small.Upload(scheduler);
    large.Upload(scheduler);
    scheduler.Finish();
    const auto before = Allocations(instance);
    auto& scratch = cache.GetImageCopyBuffer(small.layout.scratch_bytes + 2 * Guard);
    const auto first = Allocations(instance);
    Require(first.count == before.count + 1 && first.bytes - before.bytes < 1_MB,
            "First image copy did not lazily allocate a small scratch");
    const auto first_handle = scratch.Handle();
    Require(cache.GetImageCopyBuffer(scratch.SizeBytes()).Handle() == first_handle &&
                cache.GetImageCopyBuffer(4).Handle() == first_handle && Allocations(instance) == first,
            "Same/smaller scratch request allocated or replaced storage");
    const auto tick = scheduler.CurrentTick();
    small.Record(scheduler, scratch, guards, 0);
    auto& grown = cache.GetImageCopyBuffer(large.layout.scratch_bytes + 2 * Guard);
    const auto during = Allocations(instance);
    Require(grown.Handle() != first_handle && during.count == first.count + 1 &&
                scheduler.CurrentTick() == tick,
            "Scratch growth destroyed in-flight storage or submitted pending copies");
    large.Record(scheduler, grown, guards, 2 * Guard);
    scheduler.Finish();
    Require(Allocations(instance).count == before.count + 1,
            "Old scratch was not retired after completion");
    small.Verify();
    large.Verify();
    VerifyGuards(guards, 4 * Guard);
    std::puts("IMAGE_COPY growth PASS old_unsubmitted_alive=1 old_retired=1 same_or_smaller_reused=1");

    const auto extra = [&](const char* name, const VideoCore::ImageInfo& src,
                           const VideoCore::ImageInfo& dst, bool floating_depth) {
        if (!Supported(instance, src) || !Supported(instance, dst)) {
            std::printf("IMAGE_COPY case=%s SKIP driver_format_unsupported=1\n", name);
            return;
        }
        CopyCase test{name, instance, scheduler, blit, views, src, dst, 29, floating_depth};
        Drain local_drain{scheduler};
        test.Upload(scheduler);
        auto& buffer = cache.GetImageCopyBuffer(test.layout.scratch_bytes + 2 * Guard);
        test.Record(scheduler, buffer, guards, 0);
        scheduler.Finish();
        test.Verify();
        VerifyGuards(guards, 2 * Guard);
    };
    extra("depth_to_color", Info(vk::Format::eD32Sfloat, 32, 16, true),
          Info(vk::Format::eR32Sfloat, 32, 16), true);
    extra("color_to_depth", Info(vk::Format::eR32Sfloat, 32, 16),
          Info(vk::Format::eD32Sfloat, 32, 16, true), true);
    extra("bc1_block_edges", Info(vk::Format::eBc1RgbaUnormBlock, 7, 5, false, true),
          Info(vk::Format::eBc1RgbaUnormBlock, 7, 5, false, true), false);

    const auto d16 = Info(vk::Format::eD16Unorm, 32, 16, true);
    const auto r16 = Info(vk::Format::eR16Uint, 32, 16);
    if (Supported(instance, d16) && Supported(instance, r16)) {
        CopyCase promoted{"d16", instance, scheduler, blit, views, d16, r16, 31};
        Drain local_drain{scheduler};
        const auto format = promoted.source.backing->image.image_ci.format;
        if (vk::blockSize(VideoCore::ImageCopyAspectFormat(
                format, vk::ImageAspectFlagBits::eDepth)) != 2) {
            const auto unchanged = Allocations(instance);
            const auto before_tick = scheduler.CurrentTick();
            Reject([&] { promoted.destination.CopyImageBufferSize(promoted.source); },
                   "Promoted D16 host format was accepted as two-byte color");
            Reject([&] { promoted.destination.CopyImageWithBuffer(promoted.source, grown, Guard); },
                   "Promoted D16 emitted an incompatible image copy");
            Require(Allocations(instance) == unchanged && scheduler.CurrentTick() == before_tick,
                    "Rejected promoted depth copy allocated or submitted commands");
            std::printf("IMAGE_COPY d16_host_format=%s PASS explicit_footprint_rejection=1\n",
                        vk::to_string(format).c_str());
        } else {
            promoted.Upload(scheduler);
            promoted.Record(scheduler, grown, guards, 0);
            scheduler.Finish();
            promoted.Verify();
            VerifyGuards(guards, 2 * Guard);
        }
    } else {
        std::puts("IMAGE_COPY case=d16 SKIP driver_format_unsupported=1");
    }

    scheduler.Finish();
    const auto before_download = Allocations(instance);
    auto& download = cache.GetUtilityBuffer(MemoryUsage::Download);
    const auto after_download = Allocations(instance);
    Require(download.SizeBytes() == 32_MB && after_download.count == before_download.count + 1 &&
                after_download.bytes - before_download.bytes >= 32_MB &&
                after_download.bytes - before_download.bytes < 33_MB,
            "Download ring was not lazily allocated at 32 MiB");
    Require(&cache.GetUtilityBuffer(MemoryUsage::Download) == &download &&
                Allocations(instance) == after_download,
            "Second download request allocated another ring");
    const auto [mapped, offset] = download.Map(Guard, 64);
    download.Commit();
    download.Fill(offset, Guard, 0x3b7d915e);
    Barrier(scheduler, vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eHost,
            vk::AccessFlagBits2::eHostRead);
    scheduler.Finish();
    download.InvalidateReadback();
    for (u64 i = 0; i < Guard; i += sizeof(u32)) {
        u32 word{};
        std::memcpy(&word, mapped + i, sizeof(word));
        Require(word == 0x3b7d915e, "Lazy download Map/Commit lost GPU data");
    }
    std::puts("IMAGE_COPY download PASS lazy_bytes=33554432 map_commit_gpu_readback=1 reuse=1");
}
} // namespace

int main() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("lumen-image-copy-contract-" + std::to_string(getpid()));
    try {
        CheckPlanner();
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("image-copy-contract.log");
        UserSettings.Load();
        EmulatorSettings.SetReadbacksMode(GpuReadbacksMode::Disabled);
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::info);
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers,
                "Lumen image copy contract", "image-copy-contract");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            AmdGpu::Liverpool liverpool;
            Vulkan::Rasterizer rasterizer(instance, scheduler, &liverpool);
            std::exception_ptr failure;
            liverpool.SendCommand<true>([&] {
                try { CheckGpu(instance, scheduler, rasterizer); }
                catch (...) { failure = std::current_exception(); scheduler.Finish(); }
            });
            if (failure) std::rethrow_exception(failure);
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        std::puts("IMAGE_COPY_SCRATCH_CONTRACT PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "IMAGE_COPY_SCRATCH_CONTRACT FAIL: %s\n", error.what());
        return 1;
    }
}
