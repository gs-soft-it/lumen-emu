// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <limits>
#include <optional>
#include <span>
#include <vector>
#include "video_core/texture_cache/image_info.h"

namespace VideoCore {

struct TilingUploadChunk {
    u32 linear_offset{};
    u32 bytes{};
    vk::BufferImageCopy copy{};
};

struct TilingUploadPlan {
    u32 scratch_bytes{};
    std::vector<TilingUploadChunk> chunks;
};

// RefreshImage supplies complete selected mips at the original padded pitches.
// Keep that geometry for address calculation, but consume one compact linear
// slice/row interval at a time. Unsupported copy shapes retain the whole path.
inline std::optional<TilingUploadPlan> PlanTilingUpload(
    const ImageInfo& info, std::span<const vk::BufferImageCopy> copies, u64 capacity) {
    if (copies.empty() || !capacity || info.num_samples != 1 || info.num_bits < 8 ||
        info.num_bits % 8 || !info.resources.levels ||
        info.resources.levels > info.mips_layout.size()) {
        return std::nullopt;
    }
    const u64 element_bytes = info.num_bits / 8;
    const u32 block = info.props.is_block ? 4 : 1;
    u64 layout_end{};
    for (u32 mip = 0; mip < info.resources.levels; ++mip) {
        const auto& layout = info.mips_layout[mip];
        if (layout.offset != layout_end || !layout.size || layout.size % element_bytes) {
            return std::nullopt;
        }
        layout_end += layout.size;
        if (layout_end > info.guest_size) return std::nullopt;
    }
    TilingUploadPlan result;
    u32 seen_mips{};
    for (const auto& copy : copies) {
        const u32 mip = copy.imageSubresource.mipLevel;
        if (mip >= info.resources.levels || (seen_mips & (1u << mip)) ||
            copy.imageSubresource.aspectMask != vk::ImageAspectFlagBits::eColor ||
            copy.imageOffset != vk::Offset3D{} || copy.imageSubresource.baseArrayLayer != 0 ||
            copy.imageSubresource.layerCount != info.resources.layers) {
            return std::nullopt;
        }
        seen_mips |= 1u << mip;
        const auto& layout = info.mips_layout[mip];
        const u32 width = std::max(info.size.width >> mip, 1u);
        const u32 height = std::max(info.size.height >> mip, 1u);
        const u32 depth = info.props.is_volume ? std::max(info.size.depth >> mip, 1u) : 1u;
        const u32 row = copy.bufferRowLength ? copy.bufferRowLength : copy.imageExtent.width;
        const u32 rows = copy.bufferImageHeight ? copy.bufferImageHeight : copy.imageExtent.height;
        if (!layout.pitch || !layout.height || row != layout.pitch || rows != layout.height ||
            row % block || rows % block || copy.bufferOffset != layout.offset ||
            !copy.imageExtent.width || !copy.imageExtent.height ||
            copy.imageExtent.width != std::min(width, layout.pitch) ||
            copy.imageExtent.height != std::min(height, layout.height) ||
            copy.imageExtent.depth != depth ||
            height > u32(std::numeric_limits<s32>::max()) ||
            depth > u32(std::numeric_limits<s32>::max()) ||
            (info.props.is_volume && copy.imageSubresource.layerCount != 1)) {
            return std::nullopt;
        }
        const u64 row_bytes = u64{row / block} * element_bytes;
        if (!row_bytes || row_bytes > capacity || row_bytes > layout.size) return std::nullopt;
        const u64 slice_bytes = row_bytes * (rows / block);
        const u64 width_bytes = ((u64{copy.imageExtent.width} + block - 1) / block) * element_bytes;
        const u32 valid_rows = static_cast<u32>((u64{copy.imageExtent.height} + block - 1) / block);
        const u32 slices = info.props.is_volume ? depth : copy.imageSubresource.layerCount;
        if (!slices || !slice_bytes || u64{slices - 1} > layout.size / slice_bytes) {
            return std::nullopt;
        }
        const u64 last_slice = u64{slices - 1} * slice_bytes;
        if (u64{valid_rows - 1} > (layout.size - last_slice) / row_bytes) return std::nullopt;
        const u64 last_row = last_slice + u64{valid_rows - 1} * row_bytes;
        if (width_bytes > layout.size - last_row) return std::nullopt;
        const auto append = [&](u32 first_slice, u32 slice_count, u32 first_row, u32 row_count,
                                bool whole_slices) {
            const u64 first = u64{first_slice} * slice_bytes + u64{first_row} * row_bytes;
            const u64 wanted = whole_slices ? slice_bytes * slice_count : row_bytes * row_count;
            const u64 bytes = std::min<u64>(wanted, layout.size - first);
            const u64 footprint = u64{slice_count - 1} * slice_bytes +
                u64{row_count - 1} * row_bytes + width_bytes;
            if (!bytes || bytes > capacity || footprint > bytes) return false;
            auto part = copy;
            part.bufferOffset = 0;
            if (info.props.is_volume) {
                part.imageOffset.z = first_slice;
                part.imageExtent.depth = slice_count;
            } else {
                part.imageSubresource.baseArrayLayer = first_slice;
                part.imageSubresource.layerCount = slice_count;
            }
            if (!whole_slices) {
                part.imageOffset.y = first_row * block;
                part.imageExtent.height = std::min(row_count * block,
                    copy.imageExtent.height - first_row * block);
                part.bufferImageHeight = 0; // one slice, so no inter-slice pitch is needed
            }
            result.chunks.push_back({static_cast<u32>(layout.offset + first),
                                     static_cast<u32>(bytes), part});
            result.scratch_bytes = std::max(result.scratch_bytes, static_cast<u32>(bytes));
            return true;
        };
        if (slice_bytes <= capacity) {
            const u32 slices_per_chunk = static_cast<u32>(std::min<u64>(slices, capacity / slice_bytes));
            for (u32 first = 0; first < slices;) {
                const u32 count = std::min(slices_per_chunk, slices - first);
                if (!append(first, count, 0, valid_rows, true)) return std::nullopt;
                first += count;
            }
        } else {
            const u32 rows_per_chunk = static_cast<u32>(std::min<u64>(valid_rows, capacity / row_bytes));
            for (u32 slice = 0; slice < slices; ++slice) {
                for (u32 first = 0; first < valid_rows;) {
                    const u32 count = std::min(rows_per_chunk, valid_rows - first);
                    if (!append(slice, 1, first, count, false)) return std::nullopt;
                    first += count;
                }
            }
        }
    }
    return result;
}

} // namespace VideoCore
