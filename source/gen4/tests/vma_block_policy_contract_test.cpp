// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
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
#include "core/user_settings.h"
#include "input/controller.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_memory_budget.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen VMA block policy contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
}

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
struct Allocator {
    VmaAllocator handle{};
    Allocator(const Vulkan::Instance& instance, u64 preferred) {
        const VmaVulkanFunctions functions{
            .vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
            .vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr};
        const VmaAllocatorCreateInfo info{
            .flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT,
            .physicalDevice = instance.GetPhysicalDevice(), .device = instance.GetDevice(),
            .preferredLargeHeapBlockSize = preferred, .pVulkanFunctions = &functions,
            .instance = instance.GetInstance(), .vulkanApiVersion = VK_API_VERSION_1_2};
        Require(vmaCreateAllocator(&info, &handle) == VK_SUCCESS, "Create allocator failed");
    }
    ~Allocator() { vmaDestroyAllocator(handle); }
};
struct Resource {
    VmaAllocator allocator{};
    VmaAllocation allocation{};
    vk::Buffer buffer{};
    vk::Image image{};
    u64 bytes{};
    u32 pattern{};
    u32 dimension{};
    bool initialized{};
    Resource(VmaAllocator allocator_, const Vulkan::Instance& instance, u64 size,
             u32 seed, bool host = false, bool dedicated = false, u32 image_dimension = 0)
        : allocator{allocator_}, bytes{size}, pattern{seed}, dimension{image_dimension} {
        const VmaAllocationCreateInfo alloc{
            .flags = static_cast<VmaAllocationCreateFlags>(
                (host ? VMA_ALLOCATION_CREATE_MAPPED_BIT |
                            VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : 0) |
                (dedicated ? VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT : 0)),
            .usage = host ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        vk::MemoryRequirements requirements;
        if (dimension) {
            const VkImageCreateInfo ci{
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                .format = VK_FORMAT_R32_UINT, .extent = {dimension, dimension, 1},
                .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
            VkImage raw{};
            Require(vmaCreateImage(allocator, &ci, &alloc, &raw, &allocation, nullptr) == VK_SUCCESS,
                    "Create image failed");
            image = raw;
            requirements = instance.GetDevice().getImageMemoryRequirements(image);
        } else {
            const VkBufferCreateInfo ci{
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
                .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                         (dedicated ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u),
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
            VkBuffer raw{};
            Require(vmaCreateBuffer(allocator, &ci, &alloc, &raw, &allocation, nullptr) == VK_SUCCESS,
                    "Create buffer failed");
            buffer = raw;
            requirements = instance.GetDevice().getBufferMemoryRequirements(buffer);
        }
        VmaAllocationInfo info{};
        vmaGetAllocationInfo(allocator, allocation, &info);
        Require(info.offset % requirements.alignment == 0 && info.size >= requirements.size,
                "Allocation violates actual Vulkan memory requirements");
    }
    ~Resource() {
        if (image) vmaDestroyImage(allocator, image, allocation);
        else vmaDestroyBuffer(allocator, buffer, allocation);
    }
};
struct Metrics {
    u64 peak_alloc{}, peak_block{}, max_blocks{}, max_unused_ranges{};
    void Sample(VmaAllocator allocator, const char* phase, u64 preferred) {
        VmaTotalStatistics stats{};
        vmaCalculateStatistics(allocator, &stats);
        const auto& total = stats.total;
        Require(total.statistics.blockBytes >= total.statistics.allocationBytes,
                "VMA allocation accounting exceeds committed blocks");
        peak_alloc = std::max<u64>(peak_alloc, total.statistics.allocationBytes);
        peak_block = std::max<u64>(peak_block, total.statistics.blockBytes);
        max_blocks = std::max<u64>(max_blocks, total.statistics.blockCount);
        max_unused_ranges = std::max<u64>(max_unused_ranges, total.unusedRangeCount);
        std::printf("VMA_BLOCK_POLICY preferred=%llu phase=%s alloc=%llu block=%llu blocks=%u "
                    "allocations=%u unused_ranges=%u largest_unused=%llu\n",
                    static_cast<unsigned long long>(preferred), phase,
                    static_cast<unsigned long long>(total.statistics.allocationBytes),
                    static_cast<unsigned long long>(total.statistics.blockBytes),
                    total.statistics.blockCount, total.statistics.allocationCount,
                    total.unusedRangeCount, static_cast<unsigned long long>(total.unusedRangeSizeMax));
    }
};
void Probe(Vulkan::Scheduler& scheduler, VmaAllocator allocator,
           const std::vector<std::unique_ptr<Resource>>& resources, Resource& output) {
    struct Expected { u64 offset; u32 pattern; u32 words; };
    std::vector<Expected> expected;
    u64 cursor{};
    const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    const auto cmdbuf = scheduler.CommandBuffer();
    for (const auto& ptr : resources) {
        if (!ptr) continue;
        auto& r = *ptr;
        if (r.image) {
            if (!r.initialized) {
            const vk::ImageMemoryBarrier2 before{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal, .image = r.image,
                .subresourceRange = range};
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1,
                                                       .pImageMemoryBarriers = &before});
            vk::ClearColorValue color{};
            color.uint32[0] = r.pattern;
            cmdbuf.clearColorImage(r.image, vk::ImageLayout::eTransferDstOptimal, color, range);
            auto after = before;
            after.srcStageMask = vk::PipelineStageFlagBits2::eTransfer;
            after.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
            after.dstAccessMask = vk::AccessFlagBits2::eTransferRead;
            after.oldLayout = vk::ImageLayout::eTransferDstOptimal;
            after.newLayout = vk::ImageLayout::eTransferSrcOptimal;
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1,
                                                       .pImageMemoryBarriers = &after});
            }
            const vk::BufferImageCopy copy{
                .bufferOffset = cursor,
                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .imageOffset = {static_cast<s32>(r.dimension - 4), static_cast<s32>(r.dimension - 4), 0},
                .imageExtent = {4, 4, 1}};
            cmdbuf.copyImageToBuffer(r.image, vk::ImageLayout::eTransferSrcOptimal, output.buffer, copy);
            expected.push_back({cursor, r.pattern, 16});
            cursor += 256;
        } else {
            if (!r.initialized) cmdbuf.fillBuffer(r.buffer, 0, r.bytes, r.pattern);
            const vk::BufferMemoryBarrier2 ready{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .buffer = r.buffer, .offset = 0, .size = r.bytes};
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{.bufferMemoryBarrierCount = 1,
                                                       .pBufferMemoryBarriers = &ready});
            for (u64 offset : {u64{0}, (r.bytes / 2) & ~u64{3}, r.bytes - 64}) {
                cmdbuf.copyBuffer(r.buffer, output.buffer, vk::BufferCopy{offset, cursor, 64});
                expected.push_back({cursor, r.pattern, 16});
                cursor += 256;
            }
        }
        r.initialized = true;
    }
    Require(cursor <= output.bytes, "Probe output overflow");
    const vk::MemoryBarrier2 visible{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead};
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &visible});
    scheduler.Finish();
    void* mapped{};
    Require(vmaMapMemory(allocator, output.allocation, &mapped) == VK_SUCCESS, "Probe map failed");
    vmaInvalidateAllocation(allocator, output.allocation, 0, output.bytes);
    for (const auto& e : expected) {
        const auto* words = reinterpret_cast<const u32*>(static_cast<const u8*>(mapped) + e.offset);
        Require(std::all_of(words, words + e.words, [&](u32 value) { return value == e.pattern; }),
                "GPU copy oracle failed after allocation/churn");
    }
    vmaUnmapMemory(allocator, output.allocation);
}
Metrics Run(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler, u64 preferred) {
    Allocator allocator{instance, preferred};
    Metrics metrics;
    std::vector<std::unique_ptr<Resource>> resources;
    u32 seed = 0x01234567;
    const auto add = [&](u64 size, bool host = false, bool dedicated = false, u32 dimension = 0) {
        resources.emplace_back(std::make_unique<Resource>(allocator.handle, instance, size,
                                                          seed += 0x01020408, host, dedicated, dimension));
    };
    Resource output{allocator.handle, instance, 256_KB, 0, true};
    for (u64 size : {64_MB, 64_MB, 32_MB, 128_MB}) add(size, size <= 64_MB);
    // >64MiB remains supported, including the existing dedicated BDA policy.
    add(160_MB, false, true);
    for (u32 i = 0; i < 32; ++i) add(4_MB, false, false, 1024);
    for (u32 i = 0; i < 24; ++i) add(256_KB + i * 4096, false, i % 3 == 0);
    metrics.Sample(allocator.handle, "populated", preferred);
    Probe(scheduler, allocator.handle, resources, output);
    // Interleaved freed images leave real suballocation holes; replacements
    // use smaller dimensions and must preserve all surviving resources.
    for (size_t i = 5; i < 37; i += 2) resources[i].reset();
    metrics.Sample(allocator.handle, "holes", preferred);
    for (u32 i = 0; i < 16; ++i) add(1_MB, false, false, 512);
    Probe(scheduler, allocator.handle, resources, output);
    metrics.Sample(allocator.handle, "reused", preferred);
    resources.clear();
    metrics.Sample(allocator.handle, "released", preferred);
    return metrics;
}
}

int main() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("lumen-vma-block-policy-" + std::to_string(getpid()));
    try {
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("vma-block-policy.log");
        UserSettings.Load();
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen VMA block policy", "vma-block-policy");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            const auto baseline = Run(instance, scheduler, 256_MB);
            const auto candidate = Run(instance, scheduler,
                Vulkan::PreferredVmaLargeHeapBlockSize(true));
            Require(candidate.peak_block <= baseline.peak_block,
                    "Smaller UMA blocks increased peak commitment in the fixture");
            std::printf("VMA_BLOCK_POLICY_CONTRACT PASS baseline_block=%llu candidate_block=%llu "
                        "baseline_blocks=%llu candidate_blocks=%llu GPU_oracles=4\n",
                        static_cast<unsigned long long>(baseline.peak_block),
                        static_cast<unsigned long long>(candidate.peak_block),
                        static_cast<unsigned long long>(baseline.max_blocks),
                        static_cast<unsigned long long>(candidate.max_blocks));
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "VMA_BLOCK_POLICY_CONTRACT FAIL: %s\n", error.what());
        Common::Log::Shutdown();
        return 1;
    }
}
