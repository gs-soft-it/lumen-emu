// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>
#include "video_core/amdgpu/resource.h"
#include "video_core/texture_cache/tiling_dispatch.h"
#include "video_core/texture_cache/tiling_transfer_span.h"

namespace {
void Require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

VideoCore::ImageInfo Image(u32 width = 128, u32 height = 128, u32 layers = 1,
                          u32 samples = 1, bool block = false, bool volume = false) {
    VideoCore::ImageInfo info{};
    info.type = volume ? AmdGpu::ImageType::Color3D : AmdGpu::ImageType::Color2D;
    info.resources = {2, layers};
    info.size = {width, height, volume ? 3u : 1u};
    info.pitch = width;
    info.num_bits = block ? 64 : 32;
    info.num_samples = samples;
    info.pixel_format = block ? vk::Format::eBc1RgbaUnormBlock : vk::Format::eR8G8B8A8Unorm;
    info.props.is_tiled = true;
    info.props.is_block = block;
    info.props.is_volume = volume;
    info.tile_mode = volume ? AmdGpu::TileMode::Thick1DThick : AmdGpu::TileMode::Display1DThin;
    info.array_mode = AmdGpu::GetArrayMode(info.tile_mode);
    info.UpdateSize();
    return info;
}

std::vector<vk::BufferImageCopy> Copies(const VideoCore::ImageInfo& info, u32 count) {
    std::vector<vk::BufferImageCopy> result;
    for (u32 mip = 0; mip < count; ++mip) {
        const auto& layout = info.mips_layout[mip];
        result.push_back(vk::BufferImageCopy{
            .bufferOffset = layout.offset, .bufferRowLength = layout.pitch,
            .bufferImageHeight = layout.height,
            .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = mip,
                                .baseArrayLayer = 0, .layerCount = info.resources.layers},
            .imageExtent = {std::max(info.size.width >> mip, 1u),
                            std::max(info.size.height >> mip, 1u),
                            info.props.is_volume ? std::max(info.size.depth >> mip, 1u) : 1u}});
    }
    return result;
}

void CheckValid(const VideoCore::ImageInfo& info, u32 count, u64 offset = 0) {
    const auto copies = Copies(info, count);
    const u32 bytes = info.mips_layout[count - 1].offset + info.mips_layout[count - 1].size;
    const auto span = VideoCore::PlanTilingTransferSpan(info, copies, bytes, offset, offset + bytes);
    Require(bool(span), "Valid full-mip prefix was rejected");
    const auto scoped = VideoCore::ScopeTilingTransfer(info, span);
    Require(scoped.resources.levels == count && scoped.guest_size == bytes &&
                scoped.resources.layers == info.resources.layers && scoped.num_samples == info.num_samples &&
                scoped.size == info.size && scoped.props.is_volume == info.props.is_volume &&
                scoped.props.is_block == info.props.is_block && scoped.num_bits == info.num_bits &&
                scoped.pixel_format == info.pixel_format && scoped.tile_mode == info.tile_mode &&
                scoped.array_mode == info.array_mode && scoped.bank_swizzle == info.bank_swizzle,
            "Scoping changed the original mip geometry, samples, format or layer layout");
    for (u32 mip = 0; mip < info.mips_layout.size(); ++mip) {
        const auto& a = info.mips_layout[mip]; const auto& b = scoped.mips_layout[mip];
        Require(a.size == b.size && a.pitch == b.pitch && a.height == b.height && a.offset == b.offset,
                "Scoping recomputed an original mip layout");
    }
    Require(VideoCore::ValidateTilingTransferScope(scoped, copies, bytes, offset, offset + bytes) ==
                VideoCore::TilingTransferError::None, "Selected transfer is not safe before submission");
    Require(VideoCore::PlanTilingDispatch(bytes / (info.num_bits / 8), {65535, 65535, 65535}).has_value(),
            "Selected transfer lost valid dispatch coverage");
}
}

int main(int argc, char** argv) {
    try {
        auto info = Image();
        const auto copies = Copies(info, 1);
        const u32 prefix = info.mips_layout[0].size;
        Require(info.guest_size == 80_KB && prefix == 64_KB, "Unexpected production mip size");
        // Reconstruct the original producer's actual pre-submit scope: TileImage
        // handed its full ImageInfo to DispatchTiling despite copying only mip0.
        // No Vulkan instance, allocation, command buffer or GPU submission exists.
        if (argc == 2 && std::string_view{argv[1]} == "--legacy-plan") {
            const auto error = VideoCore::ValidateTilingTransferScope(info, copies, prefix, 4096, 4096 + prefix);
            std::fprintf(stderr, "TILING_TRANSFER_LEGACY_PREFLIGHT planned=%u copied=%u capacity=%u "
                "offset=4096 image_mips=2 selected_mips=1 reject=%u GPU_SUBMISSIONS=0\n",
                info.guest_size, prefix, prefix, u32(error));
            Require(error == VideoCore::TilingTransferError::None,
                    "Legacy full-image tiling plan exceeds the selected mip/output span before submission");
            return 0;
        }
        Require(argc == 1, "Unknown CPU transfer contract option");
        Require(VideoCore::ValidateTilingTransferScope(info, copies, prefix, 0, prefix) !=
                    VideoCore::TilingTransferError::None, "Legacy full-image scope was silently accepted");
        Require(VideoCore::PlanTilingTransferSpan(info, copies, info.guest_size, 0, info.guest_size).error ==
                    VideoCore::TilingTransferError::CopySizeMismatch,
                "Full CPU publication accepted copies containing only mip0");
        CheckValid(info, 1, 4096); CheckValid(info, 2);
        CheckValid(Image(128, 128, 2), 1); CheckValid(Image(16, 16, 1, 1, false, true), 1);
        CheckValid(Image(35, 19, 1, 1, true), 1); CheckValid(Image(128, 128, 1, 4), 1);
        auto tail = Image(7, 8); tail.resources.levels = 1;
        tail.mips_layout[0] = {252, 8, 8, 0}; tail.guest_size = 252;
        CheckValid(tail, 1);
        auto stencil = Image(); stencil.num_bits = 8; stencil.pixel_format = vk::Format::eS8Uint;
        stencil.UpdateSize(); auto stencil_copies = Copies(stencil, 1);
        stencil_copies[0].imageSubresource.aspectMask = vk::ImageAspectFlagBits::eStencil;
        Require(bool(VideoCore::PlanTilingTransferSpan(stencil, stencil_copies, stencil.mips_layout[0].size,
                0, stencil.mips_layout[0].size)), "Apple stencil-plane layout was rejected");
        const auto reject = [&](const auto& regions, u32 bytes, u64 offset, u64 capacity) {
            Require(!VideoCore::PlanTilingTransferSpan(info, regions, bytes, offset, capacity),
                    "Invalid transfer was accepted by the CPU preflight");
        };
        reject(copies, prefix, 0, prefix - 1);
        reject(copies, prefix, std::numeric_limits<u64>::max() - 8, std::numeric_limits<u64>::max());
        reject(copies, prefix - 4, 0, prefix);
        auto wrong = copies; wrong[0].bufferOffset = 4; reject(wrong, prefix, 0, prefix);
        wrong = copies; wrong[0].imageSubresource.mipLevel = 1; reject(wrong, prefix, 0, prefix);
        wrong = Copies(info, 2); wrong[1].imageSubresource.mipLevel = 0;
        reject(wrong, info.guest_size, 0, info.guest_size);
        wrong = copies; wrong[0].imageOffset.x = 1; reject(wrong, prefix, 0, prefix);
        wrong = copies; wrong[0].imageExtent.width /= 2; reject(wrong, prefix, 0, prefix);
        wrong = copies; wrong[0].bufferRowLength /= 2; reject(wrong, prefix, 0, prefix);
        auto layers = Image(128, 128, 2); auto layer_copies = Copies(layers, 1);
        layer_copies[0].imageSubresource.layerCount = 1;
        Require(!VideoCore::PlanTilingTransferSpan(layers, layer_copies, layers.mips_layout[0].size,
                    0, layers.guest_size), "A layer subset was silently reinterpreted as a complete mip");
        std::puts("TILING_TRANSFER_SPAN_CPU PASS prefix_mips=1 original_layout=preserved "
            "layers_volume_BC_MSAA_plane=metadata_only tail63=1 invalid_ranges=rejected "
            "GPU_SUBMISSIONS=0");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Tiling transfer CPU contract FAIL: %s\n", error.what());
        return 1;
    }
}
