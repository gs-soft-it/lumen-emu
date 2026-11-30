// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

inline std::optional<u64> SharedMemorySpillSize(u32 bytes_per_group,
                                               const std::array<u32, 3>& groups,
                                               u64 storage_limit) {
    if (std::ranges::find(groups, 0u) != groups.end()) return 0;
    u64 bytes = bytes_per_group;
    for (const u32 dimension : groups) {
        if (bytes > std::numeric_limits<u64>::max() / dimension) return std::nullopt;
        bytes *= dimension;
    }
    // The lowered shader computes a 32-bit byte offset into one SSBO.
    if (bytes > std::min<u64>(storage_limit, std::numeric_limits<u32>::max())) {
        return std::nullopt;
    }
    return bytes;
}

inline std::unique_ptr<VideoCore::Buffer> CreateSharedMemorySpill(
    const Instance& instance, Scheduler& scheduler, u32 bytes_per_group,
    const std::array<u32, 3>& groups) {
    const auto limit = instance.GetPhysicalDevice().getProperties().limits.maxStorageBufferRange;
    const auto bytes = SharedMemorySpillSize(bytes_per_group, groups, limit);
    ASSERT_MSG(bytes.has_value(),
        "Shared-memory spill exceeds host storage-buffer/address limits: "
        "bytes_per_group={} groups={}x{}x{} storage_limit={}",
        bytes_per_group, groups[0], groups[1], groups[2], limit);
    auto buffer = std::make_unique<VideoCore::Buffer>(instance, scheduler,
        VideoCore::MemoryUsage::DeviceLocal, 0, VideoCore::AllFlags, std::max<u64>(*bytes, 4));
    // GPU initialization avoids CPU overwrites of pending shader accesses.
    // Buffer::Fill publishes TransferWrite to all shader read/write consumers.
    buffer->Fill(0, buffer->SizeBytes(), 0);
    return buffer;
}

struct SharedMemoryIndirectSnapshot {
    std::unique_ptr<VideoCore::Buffer> buffer;
    std::array<u32, 3> groups;
};

inline SharedMemoryIndirectSnapshot SnapshotSharedMemoryIndirectArguments(
    const Instance& instance, Scheduler& scheduler, VideoCore::Buffer& source, u64 offset) {
    constexpr u64 Bytes = sizeof(std::array<u32, 3>);
    ASSERT(offset <= source.SizeBytes() && Bytes <= source.SizeBytes() - offset);
    auto buffer = std::make_unique<VideoCore::Buffer>(instance, scheduler,
        VideoCore::MemoryUsage::Download, 0, VideoCore::AllFlags, Bytes);
    scheduler.EndRendering();
    const auto command = scheduler.CommandBuffer();
    const vk::BufferMemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        .buffer = source.Handle(), .offset = offset, .size = Bytes};
    command.pipelineBarrier2(vk::DependencyInfo{
        .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &before});
    command.copyBuffer(source.Handle(), buffer->Handle(), vk::BufferCopy{offset, 0, Bytes});
    const vk::BufferMemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost |
                        vk::PipelineStageFlagBits2::eDrawIndirect,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead |
                         vk::AccessFlagBits2::eIndirectCommandRead,
        .buffer = buffer->Handle(), .offset = 0, .size = Bytes};
    command.pipelineBarrier2(vk::DependencyInfo{
        .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &after});
    scheduler.Finish();
    buffer->InvalidateReadback();
    std::array<u32, 3> groups{};
    const auto* mapped = buffer->MapReadback();
    ASSERT_MSG(mapped != nullptr, "Indirect shared-memory argument snapshot is not mapped");
    std::memcpy(groups.data(), mapped, Bytes);
    return {std::move(buffer), groups};
}

inline void RetireSharedMemoryBuffer(Scheduler& scheduler,
                                     std::unique_ptr<VideoCore::Buffer>& buffer) {
    if (buffer) {
        scheduler.DeferOperation([owned = std::move(buffer)] {});
    }
}

} // namespace Vulkan
