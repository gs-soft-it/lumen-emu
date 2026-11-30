// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <boost/container/small_vector.hpp>
#include <vulkan/vulkan_format_traits.hpp>
#include "common/types.h"

namespace VideoCore {

struct ImageBufferCopyPlan {
    boost::container::small_vector<vk::BufferImageCopy, 8> regions;
    vk::ImageAspectFlags destination_aspect;
    u64 scratch_bytes{};
};

// Buffer/image addressing uses the copied aspect's format, not the packed
// depth/stencil format or the guest image's padded/tiling allocation size.
// https://docs.vulkan.org/spec/latest/chapters/copies.html#copies-buffers-images-addressing
inline vk::Format ImageCopyAspectFormat(vk::Format format, vk::ImageAspectFlags aspect) {
    if (aspect == vk::ImageAspectFlagBits::eDepth) {
        switch (format) {
        case vk::Format::eD16Unorm:
        case vk::Format::eD16UnormS8Uint: return vk::Format::eD16Unorm;
        case vk::Format::eX8D24UnormPack32:
        case vk::Format::eD24UnormS8Uint: return vk::Format::eX8D24UnormPack32;
        case vk::Format::eD32Sfloat:
        case vk::Format::eD32SfloatS8Uint: return vk::Format::eD32Sfloat;
        default: break;
        }
    } else if (aspect == vk::ImageAspectFlagBits::eColor && vk::isColor(format) &&
               vk::planeCount(format) <= 1) {
        return format;
    }
    throw std::runtime_error("Unsupported image copy aspect/format");
}

inline ImageBufferCopyPlan PlanImageBufferCopy(const vk::ImageCreateInfo& source,
                                               vk::ImageAspectFlags source_aspect,
                                               const vk::ImageCreateInfo& destination,
                                               vk::ImageAspectFlags destination_aspect,
                                               u64 offset = 0) {
    const auto valid_image = [](const vk::ImageCreateInfo& image) {
        return image.samples == vk::SampleCountFlagBits::e1 && image.mipLevels != 0 &&
               image.mipLevels <= 32 && image.arrayLayers != 0 && image.extent.width != 0 &&
               image.extent.height != 0 && image.extent.depth != 0 &&
               ((image.imageType == vk::ImageType::e3D && image.arrayLayers == 1) ||
                (image.imageType == vk::ImageType::e2D && image.extent.depth == 1) ||
                (image.imageType == vk::ImageType::e1D && image.extent.height == 1 &&
                 image.extent.depth == 1));
    };
    if (!valid_image(source) || !valid_image(destination)) {
        throw std::runtime_error("Image buffer copy requires valid single-sample images");
    }
    const auto src_format = ImageCopyAspectFormat(source.format, source_aspect);
    const auto dst_format = ImageCopyAspectFormat(destination.format, destination_aspect);
    const auto block = vk::blockExtent(src_format);
    const u64 bytes_per_block = vk::blockSize(src_format);
    if (!bytes_per_block || block[0] == 0 || block[1] == 0 || block[2] == 0 ||
        block != vk::blockExtent(dst_format) || bytes_per_block != vk::blockSize(dst_format) ||
        offset % bytes_per_block != 0 ||
        ((source_aspect == vk::ImageAspectFlagBits::eDepth ||
          destination_aspect == vk::ImageAspectFlagBits::eDepth) && offset % 4 != 0)) {
        throw std::runtime_error("Image copy transfer footprints or buffer alignment differ");
    }
    const u32 levels = std::min(source.mipLevels, destination.mipLevels);
    const u32 layers = std::min(source.arrayLayers, destination.arrayLayers);
    if (source.arrayLayers != destination.arrayLayers && levels != 1) {
        throw std::runtime_error("Image copy mip array layer counts differ");
    }
    ImageBufferCopyPlan plan{.destination_aspect = destination_aspect};
    for (u32 mip = 0; mip < levels; ++mip) {
        const vk::Extent3D extent{std::max(source.extent.width >> mip, 1u),
                                  std::max(source.extent.height >> mip, 1u),
                                  std::max(source.extent.depth >> mip, 1u)};
        const std::array<u32, 3> dimensions{extent.width, extent.height, extent.depth};
        const std::array<u32, 3> destination_dimensions{
            std::max(destination.extent.width >> mip, 1u),
            std::max(destination.extent.height >> mip, 1u),
            std::max(destination.extent.depth >> mip, 1u)};
        u64 bytes = bytes_per_block;
        for (u32 axis = 0; axis < 3; ++axis) {
            if (dimensions[axis] > destination_dimensions[axis] ||
                (dimensions[axis] % block[axis] != 0 &&
                 dimensions[axis] != destination_dimensions[axis])) {
                throw std::runtime_error("Image copy extent exceeds destination or block edge");
            }
            const u64 blocks = (u64{dimensions[axis]} + block[axis] - 1) / block[axis];
            if (bytes > std::numeric_limits<u64>::max() / blocks) {
                throw std::runtime_error("Image copy transfer size overflow");
            }
            bytes *= blocks;
        }
        if (bytes > (std::numeric_limits<u64>::max() - offset) / layers) {
            throw std::runtime_error("Image copy layer size overflow");
        }
        bytes *= layers;
        plan.scratch_bytes = std::max(plan.scratch_bytes, bytes);
        plan.regions.push_back(vk::BufferImageCopy{
            .bufferOffset = offset,
            .imageSubresource = {source_aspect, mip, 0, layers},
            .imageExtent = extent,
        });
    }
    return plan;
}

} // namespace VideoCore
