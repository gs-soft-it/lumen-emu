// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "video_core/amdgpu/tiling.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/texture_cache/tiling_dispatch.h"

namespace VideoCore {

struct ImageInfo;
struct Image;
class StreamBuffer;

class TileManager {

public:
    using ScratchBuffer = std::pair<vk::Buffer, VmaAllocation>;
    using Result = std::pair<vk::Buffer, u32>;

    explicit TileManager(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                         StreamBuffer& stream_buffer, TilingLimits limits = {});
    ~TileManager();

    // Capacity is the logical buffer size, including the separate output offset.
    // Optional addresses are buffer base addresses, before the separate offset.
    // A zero address on the physical path requires transfer usage for GPU-copy fallback.
    void TileImage(Image& in_image, std::span<vk::BufferImageCopy> buffer_copies,
                   vk::Buffer out_buffer, u32 out_offset, u32 copy_size, u64 out_capacity,
                   bool preserve_padding = false, const ImageInfo* plane_info = nullptr,
                   vk::DeviceAddress out_address = 0);

    Result DetileImage(vk::Buffer in_buffer, u32 in_offset, const ImageInfo& info,
                       vk::DeviceAddress in_address = 0);

    // Upload selected mip contents through one bounded, GPU-reused linear scratch.
    // False retains the existing whole-buffer path for unsupported copy shapes.
    bool TryDetileUpload(Image& image, std::span<const vk::BufferImageCopy> copies,
                         vk::Buffer in_buffer, u32 in_offset, vk::DeviceAddress in_address = 0);

private:
    vk::Pipeline GetTilingPipeline(const ImageInfo& info, bool is_tiler, bool physical);
    void DispatchTiling(const ImageInfo& info, vk::Buffer tiled_buffer, u32 tiled_offset,
                        vk::DeviceAddress tiled_address, vk::Buffer linear_buffer,
                        vk::DeviceAddress linear_address, bool is_tiler,
                        u32 linear_offset = 0, u32 linear_size = 0);
    vk::DeviceAddress ScratchAddress(vk::Buffer buffer) const;
    void RetireScratch(ScratchBuffer scratch);

    /// Mainline path: allocate scratch and defer destroy after GPU work.
    ScratchBuffer GetScratchBuffer(u32 size);


private:
    const Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    StreamBuffer& stream_buffer;
    bool uses_push_descriptors{};
    bool physical_buffers_supported{};
    TilingLimits limits;
    // Pool sizes must outlive desc_heap (DescriptorHeap stores a span to it).
    static constexpr std::array<vk::DescriptorPoolSize, 2> pool_sizes{{
        {vk::DescriptorType::eStorageBuffer, 64},
        {vk::DescriptorType::eUniformBuffer, 64},
    }};
    Vulkan::DescriptorHeap desc_heap;
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipelineLayout pl_layout;
    std::unordered_map<u64, vk::UniquePipeline> detilers;
    std::unordered_map<u64, vk::UniquePipeline> tilers;


};

} // namespace VideoCore
