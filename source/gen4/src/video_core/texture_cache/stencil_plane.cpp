// SPDX-FileCopyrightText: Copyright 2026 Lumen contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <utility>
#include <vk_mem_alloc.h>
#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image_upload_barrier.h"
#include "video_core/texture_cache/texture_cache.h"

namespace VideoCore {
namespace {

vk::BufferImageCopy StencilCopy(const ImageInfo& plane) {
    return {.bufferRowLength = plane.pitch,
            .bufferImageHeight = plane.mips_layout[0].height,
            .imageSubresource = {vk::ImageAspectFlagBits::eStencil, 0, 0, plane.resources.layers},
            .imageExtent = {plane.size.width, plane.size.height, 1}};
}

using ByteRange = std::pair<u32, u32>;

// Successive or overlapping notifications often describe one store. Keep ranges disjoint.
void AddRange(std::vector<ByteRange>& ranges, u32 begin, u32 end) {
    auto first = std::ranges::lower_bound(ranges, begin, {}, &ByteRange::second);
    if (first == ranges.end() || end < first->first) {
        ranges.insert(first, {begin, end});
        return;
    }
    auto last = first;
    while (last != ranges.end() && last->first <= end) {
        begin = std::min(begin, last->first);
        end = std::max(end, last->second);
        ++last;
    }
    *first = {begin, end};
    ranges.erase(std::next(first), last);
}

void OrderStencilCopies(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 barrier{
        .srcStageMask =
            vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eHost,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eHostWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

} // namespace

bool TextureCache::HasGuestStencil(const Image& image) {
    return image.backing && image.info.props.has_stencil && image.info.num_samples == 1 &&
           image.info.stencil_addr && image.info.stencil_size &&
           image.info.pitch >= image.info.size.width &&
           image.info.stencil_height >= image.info.size.height;
}

void TextureCache::MarkStencilWritten(Image& image) {
    if (!image.stencil_current || image.stencil_modified || !HasGuestStencil(image))
        return;
    image.stencil_cpu_snapshot.resize(image.info.stencil_size);
    Core::Memory::Instance()->CopySparseMemoryFromBacking(image.info.stencil_addr,
                                                          image.stencil_cpu_snapshot.data(),
                                                          image.stencil_cpu_snapshot.size());
    image.stencil_modified = true;
}

// Called with the cache mutex held. Write faults occur before an unspecified instruction
// within the fault page. Only an explicit notification identifies the bytes actually written.
void TextureCache::RecordStencilCpuWrite(Image& proxy, VAddr address, size_t size, bool exact) {
    if (!proxy.depth_id)
        return;
    const auto owner = GetAssociatedDepth(proxy);
    if (!owner)
        return;
    auto& image = slot_images[owner];
    if (proxy.info.guest_address != image.info.stencil_addr)
        return;
    image.stencil_cpu_accessed = true;
    if (exact) {
        const VAddr base = image.info.stencil_addr;
        const auto begin = std::max(base, address);
        const auto end = std::min(base + image.info.stencil_size, address + size);
        if (begin < end)
            AddRange(image.stencil_cpu_writes, begin - base, end - base);
    }
}

void TextureCache::PrepareStencilBuffer(VAddr address, size_t size, StencilBufferAccess access) {
    if (!size)
        return;
    ImageIds owners;
    {
        std::scoped_lock lock{mutex};
        ForEachImageInRegion(address, size, [&](ImageId, Image& proxy) {
            if (!proxy.depth_id || !proxy.Overlaps(address, size))
                return;
            const auto id = GetAssociatedDepth(proxy);
            if (id && slot_images[id].info.stencil_addr == proxy.info.guest_address &&
                std::ranges::find(owners, id) == owners.end())
                owners.push_back(id);
        });
    }
    for (const auto id : owners) {
        auto& owner = slot_images[id];
        const auto base = owner.info.stencil_addr;
        if (access != StencilBufferAccess::Overwrite || address > base ||
            address + size < base + owner.info.stencil_size) {
            PreserveStencil(owner);
        }
        if (access == StencilBufferAccess::Read) continue;
        {
            std::scoped_lock lock{mutex};
            owner.stencil_cpu_writes.clear();
            owner.stencil_cpu_accessed = false;
        }
        owner.stencil_current = false;
        owner.stencil_modified = false;
    }
}

void TextureCache::PrepareStencilUnmap(VAddr address, size_t size) {
    // The VM asks before changing its mapping. Only a live depth/stencil allocation
    // needs the GPU owner to publish the old physical pages.
    std::vector<std::pair<ImageId, u64>> owners;
    {
        std::scoped_lock lock{mutex};
        ForEachImageInRegion(address, size, [&](ImageId id, Image& image) {
            if (image.depth_id) {
                id = GetAssociatedDepth(image);
                if (!id || slot_images[id].info.stencil_addr != image.info.guest_address)
                    return;
            }
            const auto& owner = slot_images[id];
            if (!HasGuestStencil(owner))
                return;
            const std::pair key{id, owner.image_uid};
            if (std::ranges::find(owners, key) == owners.end())
                owners.push_back(key);
        });
    }
    if (owners.empty())
        return;
    liverpool->SendCommand<true>([&] {
        for (const auto& [id, uid] : owners) {
            {
                std::scoped_lock lock{mutex};
                if (!slot_images.is_allocated(id) || slot_images[id].image_uid != uid ||
                    !(slot_images[id].flags & ImageFlagBits::Registered))
                    continue;
            }
            auto& image = slot_images[id];
            PreserveStencil(image);
            // The independent plane can outlive its combined depth surface or be
            // rebound at the same virtual address to a different physical allocation.
            ASSERT_MSG(
                buffer_cache.InvalidateMemory(image.info.stencil_addr, image.info.stencil_size),
                "GPU unmap could not publish the independent stencil backing");
            image.stencil_current = false;
            image.stencil_modified = false;
            std::scoped_lock lock{mutex};
            image.stencil_cpu_writes.clear();
            image.stencil_cpu_accessed = false;
        }
    });
}

void TextureCache::PreserveStencil(Image& image) {
    if (!image.stencil_current || !image.stencil_modified || !HasGuestStencil(image))
        return;
    const auto plane = image.info.StencilPlane();
    auto* memory = Core::Memory::Instance();
    std::vector<ByteRange> writes;
    {
        std::scoped_lock lock{mutex};
        writes.swap(image.stencil_cpu_writes);
        image.stencil_cpu_accessed = false;
    }
    const bool changed = !memory->CompareSparseMemoryFromBacking(
        plane.guest_address, image.stencil_cpu_snapshot.data(), plane.guest_size);

    const auto [buffer, offset] =
        buffer_cache.ObtainBuffer(plane.guest_address, plane.guest_size, true);
    auto copy = StencilCopy(plane);
    tile_manager.TileImage(image, std::span{&copy, 1}, buffer->Handle(), offset, plane.guest_size,
                           buffer->SizeBytes(), true, &plane, buffer->buffer.bda_addr);

    // The physical backing may receive direct guest writes while Vulkan still owns other
    // bytes of the same page. Overlay only changed or explicitly written guest bytes.
    if (changed || !writes.empty()) {
        auto upload =
            std::make_unique<Buffer>(instance, scheduler, MemoryUsage::Upload, 0,
                                     vk::BufferUsageFlagBits::eTransferSrc, plane.guest_size);
        auto* current = upload->mapped_data.data();
        memory->CopySparseMemoryFromBacking(plane.guest_address, current, plane.guest_size);
        if (!upload->is_coherent) {
            ASSERT(vmaFlushAllocation(instance.GetAllocator(), upload->buffer.allocation, 0,
                                      plane.guest_size) == VK_SUCCESS);
        }
        if (changed) {
            for (u32 pos = 0; pos < plane.guest_size;) {
                if (image.stencil_cpu_snapshot[pos] == current[pos]) {
                    ++pos;
                    continue;
                }
                const u32 begin = pos++;
                while (pos < plane.guest_size && image.stencil_cpu_snapshot[pos] != current[pos])
                    ++pos;
                AddRange(writes, begin, pos);
            }
        }
        const auto cmd = scheduler.CommandBuffer();
        OrderStencilCopies(cmd);
        boost::container::static_vector<vk::BufferCopy, 128> copies;
        for (const auto& [begin, end] : writes) {
            copies.emplace_back(vk::BufferCopy{
                .srcOffset = begin, .dstOffset = u64(offset) + begin, .size = end - begin});
            if (copies.size() == copies.capacity()) {
                cmd.copyBuffer(upload->Handle(), buffer->Handle(), copies);
                copies.clear();
            }
        }
        if (!copies.empty())
            cmd.copyBuffer(upload->Handle(), buffer->Handle(), copies);
        OrderStencilCopies(cmd);
        scheduler.DeferOperation([upload = std::move(upload)]() mutable { upload.reset(); });
    }
    image.stencil_current = false;
    image.stencil_modified = false;
}

void TextureCache::RestoreStencil(Image& image) {
    if (image.stencil_current || !HasGuestStencil(image))
        return;
    const auto plane = image.info.StencilPlane();
    if (Core::Memory::Instance()->GetMappedRangeSize(plane.guest_address, plane.guest_size) !=
        plane.guest_size)
        return;
    const auto [source, offset] =
        buffer_cache.ObtainBufferForImage(plane.guest_address, plane.guest_size);
    scheduler.EndRendering();
    if (auto barrier = GetImageUploadSourceBarrier(*source, plane.props.is_tiled)) {
        scheduler.CommandBuffer().pipelineBarrier2(
            vk::DependencyInfo{.bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &*barrier});
    }
    const auto [buffer, linear_offset] =
        tile_manager.DetileImage(source->Handle(), offset, plane, source->buffer.bda_addr);
    auto copy = StencilCopy(plane);
    copy.bufferOffset = linear_offset;
    image.Transit(vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite, {});
    scheduler.CommandBuffer().copyBufferToImage(buffer, image.GetImage(),
                                                vk::ImageLayout::eTransferDstOptimal, copy);
#ifndef __APPLE__
    buffer_cache.NoteDetileSourceUse(source->Handle(), offset, plane.guest_size, "stencil");
#endif
    image.stencil_current = true;
    image.stencil_modified = false;
}

} // namespace VideoCore
