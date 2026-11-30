// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <limits>
#include <span>
#include "video_core/texture_cache/image_info.h"

namespace VideoCore {

enum class TilingTransferError {
    None,
    EmptyCopies,
    InvalidLayout,
    NonPrefixMip,
    PartialSubresource,
    PackedLayoutMismatch,
    FootprintOverflow,
    CopySizeMismatch,
    OutputRange,
    ScopeMismatch,
};

struct TilingTransferSpan {
    TilingTransferError error{TilingTransferError::None};
    u32 mip_count{};
    u32 bytes{};

    explicit operator bool() const { return error == TilingTransferError::None; }
};

// Current image-to-tiled callers transfer complete mip prefixes, all layers
// and logical texels, using the guest's original padded pitches. Unsupported
// boxes/packing are rejected instead of silently changing their meaning.
inline TilingTransferSpan PlanTilingTransferSpan(
    const ImageInfo& info, std::span<const vk::BufferImageCopy> copies, u32 copy_size,
    u64 output_offset, u64 output_capacity) {
    const auto fail = [](TilingTransferError error) { return TilingTransferSpan{error}; };
    if (copies.empty()) return fail(TilingTransferError::EmptyCopies);
    if (copies.size() > info.resources.levels || copies.size() > info.mips_layout.size() ||
        !info.num_samples || info.num_bits < 8 || info.num_bits % 8 != 0) {
        return fail(TilingTransferError::InvalidLayout);
    }
    const auto multiply = [](u64 left, u64 right, u64& value) {
        if (right && left > std::numeric_limits<u64>::max() / right) return false;
        value = left * right;
        return true;
    };
    const auto add = [](u64 left, u64 right, u64& value) {
        if (left > std::numeric_limits<u64>::max() - right) return false;
        value = left + right;
        return true;
    };
    u64 end{};
    for (u32 mip = 0; mip < copies.size(); ++mip) {
        const auto& copy = copies[mip];
        const auto& layout = info.mips_layout[mip];
        if (copy.imageSubresource.mipLevel != mip || layout.offset != end || !layout.size) {
            return fail(TilingTransferError::NonPrefixMip);
        }
        const u32 width = std::max(info.size.width >> mip, 1u);
        const u32 height = std::max(info.size.height >> mip, 1u);
        const u32 depth = info.props.is_volume ? std::max(info.size.depth >> mip, 1u) : 1u;
        if (copy.imageOffset != vk::Offset3D{} || copy.imageExtent != vk::Extent3D{width, height, depth} ||
            copy.imageSubresource.baseArrayLayer != 0 ||
            copy.imageSubresource.layerCount != info.resources.layers) {
            return fail(TilingTransferError::PartialSubresource);
        }
        const u32 row = copy.bufferRowLength ? copy.bufferRowLength : width;
        const u32 rows = copy.bufferImageHeight ? copy.bufferImageHeight : height;
        if (copy.bufferOffset != layout.offset || row != layout.pitch || rows != layout.height ||
            row < width || rows < height) {
            return fail(TilingTransferError::PackedLayoutMismatch);
        }
        const auto elements = [&](u32 texels) -> u64 {
            return info.props.is_block ? (u64{texels} + 3) / 4 : texels;
        };
        u64 element_bytes{}, row_bytes{}, slice_bytes{}, slices{}, footprint{}, last_rows{}, last_width{};
        if (!multiply(info.num_bits / 8, info.num_samples, element_bytes) ||
            !multiply(elements(row), element_bytes, row_bytes) ||
            !multiply(row_bytes, elements(rows), slice_bytes) ||
            !multiply(depth, copy.imageSubresource.layerCount, slices) || slices == 0 ||
            !multiply(slices - 1, slice_bytes, footprint) ||
            !multiply(elements(height) - 1, row_bytes, last_rows) ||
            !multiply(elements(width), element_bytes, last_width) ||
            !add(footprint, last_rows, footprint) || !add(footprint, last_width, footprint) ||
            footprint > layout.size || !add(end, layout.size, end) ||
            end > info.guest_size || end > std::numeric_limits<u32>::max()) {
            return fail(TilingTransferError::FootprintOverflow);
        }
    }
    if (copy_size != end) return fail(TilingTransferError::CopySizeMismatch);
    if (output_offset > output_capacity || end > output_capacity - output_offset) {
        return fail(TilingTransferError::OutputRange);
    }
    return {TilingTransferError::None, static_cast<u32>(copies.size()), static_cast<u32>(end)};
}

inline ImageInfo ScopeTilingTransfer(const ImageInfo& info, const TilingTransferSpan& span) {
    ImageInfo result = info;
    result.resources.levels = span.mip_count;
    result.guest_size = span.bytes;
    return result;
}

// This is also a pre-submit oracle for the old full-image plan: the scope
// actually handed to the shader must match the selected copies exactly.
inline TilingTransferError ValidateTilingTransferScope(
    const ImageInfo& scope, std::span<const vk::BufferImageCopy> copies, u32 copy_size,
    u64 output_offset, u64 output_capacity) {
    const auto span = PlanTilingTransferSpan(scope, copies, copy_size, output_offset, output_capacity);
    if (!span) return span.error;
    return scope.resources.levels == span.mip_count && scope.guest_size == span.bytes
               ? TilingTransferError::None : TilingTransferError::ScopeMismatch;
}

} // namespace VideoCore
