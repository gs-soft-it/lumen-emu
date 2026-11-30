// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/alignment.h"
#include "common/assert.h"
#include "common/scope_exit.h"
#include "common/div_ceil.h"
#include "common/logging/log.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/tile_manager.h"
#include "video_core/texture_cache/tiling_transfer_span.h"
#include "video_core/texture_cache/tiling_upload_plan.h"

#include "video_core/host_shaders/tiling_comp.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <limits>

#include <magic_enum/magic_enum.hpp>
#include <vk_mem_alloc.h>

namespace VideoCore {

static void TilingMemoryBarrier(Vulkan::Scheduler& scheduler, bool before) {
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = before ? vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eHost
                               : vk::PipelineStageFlags2{vk::PipelineStageFlagBits2::eComputeShader},
        .srcAccessMask = before ? vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eHostWrite
                                : vk::AccessFlags2{vk::AccessFlagBits2::eShaderWrite},
        .dstStageMask = before ? vk::PipelineStageFlags2{vk::PipelineStageFlagBits2::eComputeShader}
                               : vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = before ? vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite
                                : vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite |
                                  vk::AccessFlagBits2::eHostRead,
    };
    scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

static void CopyTilingBuffer(Vulkan::Scheduler& scheduler, vk::Buffer source, u32 source_offset,
                            vk::Buffer destination, u32 destination_offset, u32 size) {
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eHost,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite |
                         vk::AccessFlagBits2::eHostWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite,
    };
    auto commands = scheduler.CommandBuffer();
    commands.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    commands.copyBuffer(source, destination, vk::BufferCopy{source_offset, destination_offset, size});
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    commands.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &after});
}

struct TilingInfo {
    u32 bank_swizzle;
    u32 num_slices;
    u32 num_mips;
    std::array<ImageInfo::MipInfo, 16> mips;
    u32 total_texels;
    u32 first_texel;
    u32 dispatch_texels;
    u64 tiled_address;
    u64 linear_address;
};
static_assert(offsetof(TilingInfo, total_texels) == 268);
static_assert(offsetof(TilingInfo, first_texel) == 272);
static_assert(offsetof(TilingInfo, tiled_address) == 280);
static_assert(sizeof(TilingInfo) == 296);

TileManager::TileManager(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                         StreamBuffer& stream_buffer_, TilingLimits limits_)
    : instance{instance}, scheduler{scheduler}, stream_buffer{stream_buffer_},
      uses_push_descriptors{instance.IsPushDescriptorSupported()},
      desc_heap{instance, scheduler.GetMasterSemaphore(), pool_sizes, 64} {
    const auto device = instance.GetDevice();
    const auto device_limits = instance.GetPhysicalDevice().getProperties().limits;
    for (u32 i = 0; i < 3; ++i) {
        limits.max_workgroup_count[i] = limits_.max_workgroup_count[i]
            ? std::min(limits_.max_workgroup_count[i], device_limits.maxComputeWorkGroupCount[i])
            : device_limits.maxComputeWorkGroupCount[i];
    }
    limits.max_storage_buffer_range = limits_.max_storage_buffer_range
        ? std::min<u64>(limits_.max_storage_buffer_range, device_limits.maxStorageBufferRange)
        : device_limits.maxStorageBufferRange;
    limits.max_detile_scratch_bytes = limits_.max_detile_scratch_bytes
        ? std::min<u64>(limits_.max_detile_scratch_bytes, 64_MB) : 64_MB;
    // Instance admits/enables BDA as a required runtime capability. Int64 remains optional.
    physical_buffers_supported = instance.IsShaderInt64Supported();
    const std::array<vk::DescriptorSetLayoutBinding, 3> bindings = {{
        {
            .binding = 0,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
        {
            .binding = 1,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
        {
            .binding = 2,
            .descriptorType = vk::DescriptorType::eUniformBuffer,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
    }};

    const vk::DescriptorSetLayoutCreateFlags layout_flags =
        uses_push_descriptors ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
                              : vk::DescriptorSetLayoutCreateFlagBits{};
    const vk::DescriptorSetLayoutCreateInfo desc_layout_ci = {
        .flags = layout_flags,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    };
    auto desc_layout_result = device.createDescriptorSetLayoutUnique(desc_layout_ci);
    ASSERT_MSG(desc_layout_result.result == vk::Result::eSuccess,
               "Failed to create descriptor set layout: {}",
               vk::to_string(desc_layout_result.result));
    desc_layout = std::move(desc_layout_result.value);

    const vk::DescriptorSetLayout set_layout = *desc_layout;
    const vk::PipelineLayoutCreateInfo layout_info = {
        .setLayoutCount = 1U,
        .pSetLayouts = &set_layout,
        .pushConstantRangeCount = 0U,
        .pPushConstantRanges = nullptr,
    };
    auto [layout_result, layout] = device.createPipelineLayoutUnique(layout_info);
    ASSERT_MSG(layout_result == vk::Result::eSuccess, "Failed to create pipeline layout: {}",
               vk::to_string(layout_result));
    pl_layout = std::move(layout);


}

TileManager::~TileManager() = default;

TileManager::ScratchBuffer TileManager::GetScratchBuffer(u32 size) {
    const auto usage =
        vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
        vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
        (physical_buffers_supported ? vk::BufferUsageFlagBits::eShaderDeviceAddress : vk::BufferUsageFlags{});

    const vk::BufferCreateInfo buffer_ci = {
        .size = size,
        .usage = usage,
    };

    const VmaAllocationCreateInfo alloc_info{
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };

    VkBuffer buffer;
    VmaAllocation allocation;
    const auto buffer_ci_unsafe = static_cast<VkBufferCreateInfo>(buffer_ci);
    const auto result = vmaCreateBuffer(instance.GetAllocator(), &buffer_ci_unsafe, &alloc_info,
                                        &buffer, &allocation, nullptr);
    ASSERT(result == VK_SUCCESS);
    return {vk::Buffer{buffer}, allocation};
}

vk::Pipeline TileManager::GetTilingPipeline(const ImageInfo& info, bool is_tiler, bool physical) {
    // Sample count changes tile split/bank geometry and shader indexing.
    const u64 pl_id = u64(u32(info.tile_mode)) | (u64(info.num_bits) << 8) |
                      (u64(info.num_samples) << 24) | (u64(u32(info.array_mode)) << 40) |
                      (u64(physical) << 63);
    auto& tiling_pipelines = is_tiler ? tilers : detilers;
    if (auto pipeline = *tiling_pipelines[pl_id]; pipeline != VK_NULL_HANDLE) {
        return pipeline;
    }

    const auto device = instance.GetDevice();
    const auto micro_tile_mode = AmdGpu::GetMicroTileMode(info.tile_mode);
    std::vector<std::string> defines = {
        fmt::format("BITS_PER_PIXEL={}", info.num_bits),
        fmt::format("NUM_SAMPLES={}", info.num_samples),
        fmt::format("ARRAY_MODE={}", u32(info.array_mode)),
        fmt::format("MICRO_TILE_MODE={}", u32(micro_tile_mode)),
        fmt::format("MICRO_TILE_THICKNESS={}", AmdGpu::GetMicroTileThickness(info.array_mode)),
    };
    if (AmdGpu::IsMacroTiled(info.array_mode)) {
        const auto macro_tile_mode =
            AmdGpu::CalculateMacrotileMode(info.tile_mode, info.num_bits, info.num_samples);
        const u32 num_banks = AmdGpu::GetNumBanks(macro_tile_mode);
        defines.emplace_back(
            fmt::format("PIPE_CONFIG={}", u32(AmdGpu::GetPipeConfig(info.tile_mode))));
        defines.emplace_back(fmt::format("BANK_WIDTH={}", AmdGpu::GetBankWidth(macro_tile_mode)));
        defines.emplace_back(fmt::format("BANK_HEIGHT={}", AmdGpu::GetBankHeight(macro_tile_mode)));
        defines.emplace_back(fmt::format("NUM_BANKS={}", num_banks));
        defines.emplace_back(fmt::format("NUM_BANK_BITS={}", std::bit_width(num_banks) - 1));
        defines.emplace_back(fmt::format(
            "TILE_SPLIT_BYTES={}", AmdGpu::CalculateTileSplit(info.tile_mode, info.array_mode,
                                                              micro_tile_mode, info.num_bits)));
        defines.emplace_back(
            fmt::format("MACRO_TILE_ASPECT={}", AmdGpu::GetMacrotileAspect(macro_tile_mode)));
    }
    if (physical) defines.emplace_back("USE_PHYSICAL_BUFFERS=1");
    if (is_tiler) {
        defines.emplace_back(fmt::format("IS_TILER=1"));
    }

    const auto& module = Vulkan::Compile(HostShaders::TILING_COMP,
                                         vk::ShaderStageFlagBits::eCompute, device, defines);
    const auto module_name = fmt::format("{}_{} {}", magic_enum::enum_name(info.tile_mode),
                                         info.num_bits, is_tiler ? "tiler" : "detiler");
    LOG_INFO(Render_Vulkan, "Compiling shader {}", module_name);
    for (const auto& def : defines) {
        LOG_INFO(Render_Vulkan, "#define {}", def);
    }
    Vulkan::SetObjectName(device, module, module_name);
    const vk::PipelineShaderStageCreateInfo shader_ci = {
        .stage = vk::ShaderStageFlagBits::eCompute,
        .module = module,
        .pName = "main",
    };
    const vk::ComputePipelineCreateInfo compute_pipeline_ci = {
        .stage = shader_ci,
        .layout = *pl_layout,
    };
    auto [result, pipeline] =
        device.createComputePipelineUnique(VK_NULL_HANDLE, compute_pipeline_ci);
    ASSERT_MSG(result == vk::Result::eSuccess, "Detiler pipeline creation failed {}",
               vk::to_string(result));
    tiling_pipelines[pl_id] = std::move(pipeline);
    device.destroyShaderModule(module);
    return *tiling_pipelines[pl_id];
}

vk::DeviceAddress TileManager::ScratchAddress(vk::Buffer buffer) const {
    if (!physical_buffers_supported) return 0;
    const auto result = instance.GetDevice().getBufferAddress(vk::BufferDeviceAddressInfo{.buffer = buffer});
    ASSERT(result != 0);
    return result;
}

void TileManager::RetireScratch(ScratchBuffer scratch) {
    const auto allocator = instance.GetAllocator();
    scheduler.DeferOperation([allocator, scratch]() {
        vmaDestroyBuffer(allocator, scratch.first, scratch.second);
    });
}

void TileManager::DispatchTiling(const ImageInfo& info, vk::Buffer tiled_buffer, u32 tiled_offset,
                                vk::DeviceAddress tiled_address, vk::Buffer linear_buffer,
                                vk::DeviceAddress linear_address, bool is_tiler,
                                u32 linear_offset, u32 linear_size) {
    scheduler.EndRendering();
    const bool physical = info.guest_size > limits.max_storage_buffer_range;
    ASSERT_MSG(!physical || physical_buffers_supported,
               "Image tiling exceeds the storage-buffer range and requires buffer addresses/int64");
    const u32 element_bytes = info.num_bits / 8;
    if (!linear_size) linear_size = info.guest_size;
    ASSERT_MSG(linear_offset <= info.guest_size && linear_size <= info.guest_size - linear_offset &&
                   linear_offset % element_bytes == 0 && linear_size % element_bytes == 0,
               "Tiling linear window exceeds the original image layout");
    const u32 total_texels = info.guest_size / element_bytes;
    const u32 dispatch_texels = linear_size / element_bytes;
    const auto dispatch = PlanTilingDispatch(dispatch_texels, limits.max_workgroup_count);
    ASSERT_MSG(dispatch.has_value(), "Image tiling exceeds the device dispatch limits");
    if (!dispatch_texels) return;

    // The caller may supply an upload/readback buffer without BDA usage. Preserve
    // its current GPU contents through an exact GPU copy, never a CPU shadow.
    const auto original_tiled = tiled_buffer;
    const auto original_tiled_offset = tiled_offset;
    std::optional<ScratchBuffer> tiled_copy;
    std::optional<ScratchBuffer> linear_copy;
    if (physical && !tiled_address) {
        tiled_copy = GetScratchBuffer(info.guest_size);
        tiled_buffer = tiled_copy->first;
        if (!is_tiler) {
            CopyTilingBuffer(scheduler, original_tiled, tiled_offset, tiled_buffer, 0, info.guest_size);
        }
        tiled_offset = 0;
        tiled_address = ScratchAddress(tiled_buffer);
    }
    const auto original_linear = linear_buffer;
    if (physical && !linear_address) {
        linear_copy = GetScratchBuffer(linear_size);
        linear_buffer = linear_copy->first;
        if (is_tiler) {
            CopyTilingBuffer(scheduler, original_linear, 0, linear_buffer, 0, linear_size);
        }
        linear_address = ScratchAddress(linear_buffer);
    }

    TilingInfo params{};
    params.bank_swizzle = info.bank_swizzle;
    params.num_slices = info.props.is_volume ? info.size.depth : info.resources.layers;
    params.num_mips = info.resources.levels;
    ASSERT(params.num_mips > 0 && params.num_mips <= params.mips.size());
    params.total_texels = total_texels;
    params.first_texel = linear_offset / element_bytes;
    params.dispatch_texels = dispatch_texels;
    params.tiled_address = tiled_address + tiled_offset;
    params.linear_address = linear_address;
    for (u32 mip = 0; mip < params.num_mips; ++mip) {
        auto& mip_info = params.mips[mip];
        mip_info = info.mips_layout[mip];
        if (info.props.is_block) {
            mip_info.pitch = std::max((mip_info.pitch + 3) / 4, 1U);
            mip_info.height = std::max((mip_info.height + 3) / 4, 1U);
        }
    }
    // Reserve/write the uniform before taking the command buffer: ring wrap may submit.
    // Scratch remains owned until the final commands have actually been recorded.
    const vk::DescriptorBufferInfo params_info{
        .buffer = stream_buffer.Handle(),
        .offset = stream_buffer.Copy(&params, sizeof(params), instance.UniformMinAlignment()),
        .range = sizeof(params),
    };
    const vk::DescriptorBufferInfo tiled_info{tiled_buffer, tiled_offset, info.guest_size};
    const vk::DescriptorBufferInfo linear_info{linear_buffer, 0, linear_size};
    const std::array<vk::WriteDescriptorSet, 3> writes{{
        {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer,
         .pBufferInfo = &tiled_info},
        {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer,
         .pBufferInfo = &linear_info},
        {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eUniformBuffer,
         .pBufferInfo = &params_info},
    }};
    // Physical modules do not statically use bindings 0/1. Do not publish an
    // illegal oversized descriptor even when push descriptors are available.
    const auto active_writes = std::span{writes}.subspan(physical ? 2 : 0);
    const auto commands = scheduler.CommandBuffer();
    commands.bindPipeline(vk::PipelineBindPoint::eCompute, GetTilingPipeline(info, is_tiler, physical));
    if (uses_push_descriptors) {
        commands.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pl_layout, 0, active_writes);
    } else {
        const auto descriptor = desc_heap.Commit(*desc_layout);
        std::vector<vk::WriteDescriptorSet> descriptor_writes(active_writes.begin(), active_writes.end());
        for (auto& write : descriptor_writes) write.dstSet = descriptor;
        instance.GetDevice().updateDescriptorSets(descriptor_writes, {});
        commands.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pl_layout, 0, descriptor, {});
    }
    TilingMemoryBarrier(scheduler, true);
    commands.dispatch((*dispatch)[0], (*dispatch)[1], (*dispatch)[2]);
    TilingMemoryBarrier(scheduler, false);
    if (is_tiler && tiled_copy) {
        CopyTilingBuffer(scheduler, tiled_buffer, 0, original_tiled, original_tiled_offset, info.guest_size);
    }
    if (!is_tiler && linear_copy) {
        CopyTilingBuffer(scheduler, linear_buffer, 0, original_linear, 0, linear_size);
    }
    if (tiled_copy) RetireScratch(*tiled_copy);
    if (linear_copy) RetireScratch(*linear_copy);
}

TileManager::Result TileManager::DetileImage(vk::Buffer in_buffer, u32 in_offset,
                                            const ImageInfo& info, vk::DeviceAddress in_address) {
    if (!info.props.is_tiled) return {in_buffer, in_offset};
    vk::Buffer out_buffer;
    std::optional<ScratchBuffer> owned;
    owned = GetScratchBuffer(info.guest_size);
    out_buffer = owned->first;
    DispatchTiling(info, in_buffer, in_offset, in_address, out_buffer,
                   ScratchAddress(out_buffer), false);

    if (owned) RetireScratch(*owned);
    return {out_buffer, 0};
}

bool TileManager::TryDetileUpload(Image& image, std::span<const vk::BufferImageCopy> copies,
                                   vk::Buffer in_buffer, u32 in_offset,
                                   vk::DeviceAddress in_address) {
    const auto& info = image.info;
    const u64 capacity = std::min(limits.max_detile_scratch_bytes, limits.max_storage_buffer_range);
    if (!info.props.is_tiled || info.guest_size <= capacity) return false;
    // Do not create a full physical source copy for each linear window. Existing
    // non-BDA callers retain the one-copy whole path; tracked large buffers have BDA.
    if (info.guest_size > limits.max_storage_buffer_range &&
        (!physical_buffers_supported || !in_address)) return false;
    const auto plan = PlanTilingUpload(info, copies, capacity);
    if (!plan) return false;

    // Uniform-ring wrap may submit between windows. Keep cache deletion and
    // readback callbacks out of this sequence, and retain scratch until its last use.
    scheduler.BeginReadback();
    SCOPE_EXIT { scheduler.EndReadback(); };
    scheduler.EndRendering();
    image.SetBackingSamples(info.num_samples, false);
    vk::Buffer scratch;
    std::optional<ScratchBuffer> owned;
    owned = GetScratchBuffer(plan->scratch_bytes);
    scratch = owned->first;
    const auto address = ScratchAddress(scratch);
    image.Transit(vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite, {});
    for (const auto& chunk : plan->chunks) {
        DispatchTiling(info, in_buffer, in_offset, in_address, scratch, address, false,
                       chunk.linear_offset, chunk.bytes);
        // DispatchTiling publishes shader writes to transfer reads. Its next
        // pre-barrier also orders this read before reusing scratch for shader writes.
        scheduler.CommandBuffer().copyBufferToImage(scratch, image.GetImage(),
            vk::ImageLayout::eTransferDstOptimal, chunk.copy);
    }
    image.Transit(vk::ImageLayout::eGeneral,
        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead, {});
    image.flags &= ~ImageFlagBits::Dirty;
    if (owned) RetireScratch(*owned);
    return true;
}

void TileManager::TileImage(Image& in_image, std::span<vk::BufferImageCopy> buffer_copies,
                           vk::Buffer out_buffer, u32 out_offset, u32 copy_size, u64 out_capacity,
                           bool preserve_padding, const ImageInfo* plane_info, vk::DeviceAddress out_address) {
    const auto& original_info = plane_info ? *plane_info : in_image.info;
    ASSERT_MSG(out_offset <= out_capacity && copy_size <= out_capacity - out_offset,
               "Image download exceeds the logical destination buffer capacity");
    if (!original_info.props.is_tiled) {
        for (auto& copy : buffer_copies) copy.bufferOffset += out_offset;
        in_image.Download(buffer_copies, out_buffer, out_offset, copy_size, plane_info);
        return;
    }
    const auto transfer = PlanTilingTransferSpan(original_info, buffer_copies, copy_size,
                                                out_offset, out_capacity);
    if (!transfer) {
        UNREACHABLE_MSG("Unsupported tiled image transfer: error={} copies={} copy_bytes={} "
                        "image_bytes={} output_offset={} output_capacity={}",
                        u32(transfer.error), buffer_copies.size(), copy_size,
                        original_info.guest_size, out_offset, out_capacity);
    }
    // Preserve the original guest mip geometry. Only the selected complete
    // prefix determines scratch, descriptor, fallback-copy and dispatch spans.
    const auto info = ScopeTilingTransfer(original_info, transfer);

    scheduler.EndRendering();
    vk::Buffer temp_buffer;
    std::optional<ScratchBuffer> owned;
    owned = GetScratchBuffer(info.guest_size);
    temp_buffer = owned->first;
    // Keep one owned lease for both passes. A uniform-ring wrap between detile
    // and retile must not retire or reuse the padding source in that interval.
    const auto linear_address = ScratchAddress(temp_buffer);
    if (preserve_padding) {
        DispatchTiling(info, out_buffer, out_offset, out_address, temp_buffer, linear_address, false);
    }
    in_image.Download(buffer_copies, temp_buffer, 0, copy_size, plane_info);
    DispatchTiling(info, out_buffer, out_offset, out_address, temp_buffer, linear_address, true);

    if (owned) RetireScratch(*owned);
}

} // namespace VideoCore
