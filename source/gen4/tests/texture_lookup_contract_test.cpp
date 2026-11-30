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
#include <string_view>
#include <unistd.h>
#include <vector>
#include "common/elf_info.h"
#include "common/alignment.h"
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
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/texture_cache/types.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#ifdef __ANDROID__
#include "AndroidVulkanDriver.h"
#endif

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen texture lookup contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
} // namespace Core

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
struct Mapping {
    Core::MemoryManager& memory;
    u64 bytes;
    void* data{};
    Mapping(Core::MemoryManager& memory_, u64 bytes_) : memory{memory_}, bytes{bytes_} {
        Require(memory.MapMemory(&data, 0, bytes,
                    Core::MemoryProt::CpuReadWrite | Core::MemoryProt::GpuReadWrite,
                    Core::MemoryMapFlags::NoFlags, Core::VMAType::Flexible,
                    "Texture lookup contract") == 0, "Guest mapping failed");
        std::memset(data, 0, bytes);
    }
    ~Mapping() { memory.UnmapMemory(Address(), bytes); }
    VAddr Address() const { return reinterpret_cast<VAddr>(data); }
};
} // namespace

namespace VideoCore {
// Real image registration and lookup. Duplicate descriptors deliberately model
// compatible views; an independent linear overlap scan is the selection oracle.
class TextureLookupContractTest final {
public:
    static void SamplerBorder(const Vulkan::Instance& instance, TextureCache& cache) {
        constexpr auto mip = vk::SamplerMipmapMode::eNearest;
        AmdGpu::Sampler desc{};
        desc.border_color_type.Assign(AmdGpu::BorderColor::Custom);
        desc.border_color_ptr.Assign(3);
        Require(static_cast<bool>(cache.GetSampler(desc, {}, false, mip)),
                "A wrapping sampler consumed an unused border table");
        desc.clamp_x.Assign(AmdGpu::ClampMode::ClampBorder);
        const bool supports_custom = instance.IsCustomBorderColorSupported();
        const auto missing = cache.GetSampler(desc, {}, false, mip);
        Require(!supports_custom == static_cast<bool>(missing),
                "Missing table did not follow the host custom-border capability");

        auto& memory = *Core::Memory::Instance();
        Mapping table{memory, 16_KB};
        Mapping source{memory, 16_KB};
        const AmdGpu::BorderColorBuffer border_base{table.Address() >> 8};
        auto* colors = static_cast<BorderColorWords*>(table.data);
        constexpr BorderColorWords black{0, 0, 0, 0x3f800000};
        constexpr BorderColorWords red{0x3f800000, 0, 0, 0x3f800000};
        colors[3] = black;
        const auto first = cache.GetSampler(desc, border_base, false, mip);
        Require(first && first == cache.GetSampler(desc, border_base, false, mip),
                "Valid custom sampler did not reuse the same color");
        colors[3] = red;
        const auto second = cache.GetSampler(desc, border_base, false, mip);
        Require(second && (supports_custom ? second != first : second == first),
                "Color update did not follow the host custom-border capability");
        colors[3] = black;
        Require(cache.GetSampler(desc, border_base, false, mip) == first,
                "Restoring the border color failed to recover its sampler");

        const auto destination = table.Address() + 3 * sizeof(*colors);
        std::memcpy(source.data, red.data(), sizeof(red));
        // A read-only CPU-owned source and destination would take the memcpy fast path.
        (void)cache.buffer_cache.ObtainBuffer(destination, sizeof(red), true);
        cache.buffer_cache.CopyBuffer(destination, source.Address(), sizeof(red), false, false);
        Require(cache.buffer_cache.IsRegionGpuModifiedExact(destination, sizeof(red)),
                "Border-color copy did not leave an exact GPU-dirty range");
        Require(cache.GetSampler(desc, border_base, false, mip) == second,
                "Sampler did not observe the border table update");
        if (!supports_custom) {
            // The built-in fallback leaves the table alone. Verify the backing read
            // independently on hosts whose native sampler cannot consume a custom color.
            Require(cache.buffer_cache.ReadMemoryDirect(destination, sizeof(red)),
                    "Explicit border-table readback failed");
        }
        BorderColorWords published{};
        Require(memory.TryReadGpuBacking(destination, published.data(), sizeof(published)) &&
                    published == red, "GPU border update was not published to its physical backing");

        const auto unmapped = cache.GetSampler(desc, AmdGpu::BorderColorBuffer{0x90}, false, mip);
        Require(supports_custom ? !unmapped : unmapped == first,
                "Unmapped table bypassed custom-color admission");
        Require(cache.GetSampler(desc, border_base, false, mip) == second,
                "Unmapped table poisoned the next valid sampler");
        std::printf("SAMPLER_BORDER custom=%d unused_table=PASS missing_table=PASS reuse=PASS "
                    "gpu_copy=PASS backing=PASS unmapped_table=PASS recovery=PASS\n", supports_custom);

    }

    static void Stencil(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                        TextureCache& cache) {
        constexpr u32 W = 64, H = 64;
        auto* memory = Core::Memory::Instance();
        Mapping mapping{*memory, 1_MB};
        const VAddr base = mapping.Address(), sb = base + 256_KB;
        TextureCache::ImageDesc color{}, depth{};
        color.type = TextureCache::BindingType::Storage;
        auto& info = color.info;
        info.guest_address = base;
        info.pixel_format = vk::Format::eR32Sfloat;
        info.type = AmdGpu::ImageType::Color2D;
        info.resources = {1, 1};
        info.size = {W, H, 1};
        info.pitch = W;
        info.num_bits = 32;
        info.tile_mode = AmdGpu::TileMode::DisplayLinearAligned;
        info.array_mode = AmdGpu::GetArrayMode(info.tile_mode);
        info.UpdateSize();
        color.view_info.format = info.pixel_format;
        depth = color;
        depth.type = TextureCache::BindingType::DepthTarget;
        depth.info.props.is_depth = depth.info.props.has_stencil = true;
        depth.info.stencil_addr = sb;
        depth.info.stencil_size = W * H;
        depth.info.stencil_tile_mode = AmdGpu::TileMode::DisplayLinearAligned;
        depth.info.stencil_height = H;
        depth.info.pixel_format = depth.view_info.format = vk::Format::eD32SfloatS8Uint;
        const auto color_id = cache.FindImage(color);
        cache.UpdateImage(color_id);
        std::memset(reinterpret_cast<void*>(sb), 0x3a, W * H);
        const vk::BufferImageCopy copy{
            .imageSubresource = {vk::ImageAspectFlagBits::eStencil, 0, 0, 1},
            .imageExtent = {W, H, 1}};
        Buffer result{instance, scheduler, MemoryUsage::Download, 0, AllFlags, W * H};
        std::array<u8, W * H> expected;
        expected.fill(0x3a);
        const auto check = [&](ImageId id, const char* scenario) {
            cache.GetImage(id).Download(std::span{&copy, 1}, result.Handle(), 0, expected.size());
            scheduler.Finish();
            const auto* bytes = result.MapReadback();
            result.InvalidateReadback();
            for (size_t i = 0; i < expected.size(); ++i) {
                if (bytes[i] != expected[i]) {
                    throw std::runtime_error(
                        fmt::format("Stencil {} byte {} expected {:#x}, read {:#x}", scenario, i,
                                    expected[i], bytes[i]));
                }
            }
        };
        const auto bind_depth = [&] {
            const auto id = cache.FindImage(depth);
            (void)cache.FindDepthTarget(id, depth);
            return id;
        };
        const auto recreate = [&](ImageId previous) {
            Require(cache.FindImage(color) != previous, "Expected a color reinterpretation");
            return bind_depth();
        };
        const auto clear_stencil = [&](ImageId id, u8 value) {
            auto& image = cache.GetImage(id);
            cache.MarkStencilWritten(image);
            image.Transit(vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite,
                          {});
            scheduler.CommandBuffer().clearDepthStencilImage(
                image.GetImage(), vk::ImageLayout::eTransferDstOptimal,
                vk::ClearDepthStencilValue{0, value},
                vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eStencil, 0, 1, 0, 1});
            expected.fill(value);
        };

        auto id = bind_depth();
        check(id, "initial guest backing");
        Require(cache.GetImage(id).stencil_current && !cache.GetImage(id).stencil_modified,
                "Read-only stencil binding took write ownership");
        id = recreate(id);
        check(id, "read-only rebind");
        clear_stencil(id, 0x25);
        id = recreate(id);
        check(id, "GPU write across color reinterpretation");

        // A direct guest memory store can have no explicit post-write notification.
        clear_stencil(id, 0x79);
        const u8 changed = 0xa5;
        Require(memory->TryWriteBacking(reinterpret_cast<void*>(sb + 17), &changed, 1),
                "Direct guest stencil write failed");
        expected[17] = changed;
        id = recreate(id);
        check(id, "silent CPU byte surrounded by GPU bytes");

        // An explicit store still owns its bytes when their CPU-side values stay identical.
        u8 unchanged{};
        memory->CopySparseMemoryFromBacking(sb + 37, &unchanged, 1);
        clear_stencil(id, unchanged ^ 0xff);
        Require(memory->TryWriteBacking(reinterpret_cast<void*>(sb + 37), &unchanged, 1),
                "Explicit guest stencil write failed");
        cache.InvalidateMemory(sb + 37, 1, false, true);
        expected[37] = unchanged;
        id = recreate(id);
        check(id, "explicit same-value CPU byte surrounded by GPU bytes");

        clear_stencil(id, 0x49);
        cache.buffer_cache.FillBuffer(sb + 72, 16, 0xb8b8b8b8, false);
        std::fill_n(expected.begin() + 72, 16, 0xb8);
        id = recreate(id);
        check(id, "partial DMA fill preserves the adjacent GPU stencil");

        clear_stencil(id, 0x19);
        cache.buffer_cache.FillBuffer(sb, expected.size(), 0x5c5c5c5c, false);
        expected.fill(0x5c);
        id = recreate(id);
        check(id, "complete DMA fill replaces all prior GPU stencil");

        clear_stencil(id, 0x7d);
        const auto old_depth_id = id;
        Require(memory->UnmapMemory(sb, 16_KB) == 0, "Unmapping only the stencil plane failed");
        void* replacement{};
        Require(memory->MapMemory(&replacement, sb, 16_KB,
                                  Core::MemoryProt::CpuReadWrite | Core::MemoryProt::GpuReadWrite,
                                  Core::MemoryMapFlags::Fixed, Core::VMAType::Flexible,
                                  "Replacement stencil") == 0 &&
                    reinterpret_cast<VAddr>(replacement) == sb,
                "Remapping the stencil address to a new backing failed");
        expected.fill(0xc3);
        std::memcpy(replacement, expected.data(), expected.size());
        id = bind_depth();
        Require(id == old_depth_id, "Remapping stencil also retired the unrelated depth owner");
        check(id, "same-address replacement backing for stencil only");

        clear_stencil(id, 0x54);
        constexpr u32 DmaBytes = 16;
        const auto destination = base + 512_KB;
        cache.buffer_cache.CopyBuffer(destination, sb + 128, DmaBytes, false, false);
        if (cache.buffer_cache.IsRegionGpuModified(destination, DmaBytes)) {
            Require(cache.buffer_cache.ReadMemoryDirect(destination, DmaBytes),
                    "Publishing the GPU-owned stencil DMA destination failed");
        }
        std::array<u8, DmaBytes> copied{};
        memory->CopySparseMemoryFromBacking(destination, copied.data(), copied.size());
        Require(std::ranges::all_of(copied, [](u8 value) { return value == 0x54; }),
                "DMA interior stencil source read old backing instead of the GPU write");
        cache.UnmapMemory(base, mapping.bytes);
        scheduler.Finish();
        std::puts("STENCIL_RECREATE PASS read-only, GPU, silent CPU byte, explicit CPU byte, "
                  "partial/full DMA, plane remap, DMA source");
    }

    static void Check(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                      TextureCache& cache) {
        SamplerBorder(instance, cache);
        Stencil(instance, scheduler, cache);
        constexpr u32 Width = 1024, Height = 1024;
        constexpr u64 Bytes = u64{Width} * Height * 4;
        constexpr u32 Guard = 4096, Canary = 0x6a4c2e17;
        auto* memory = Core::Memory::Instance();
        Mapping mapping{*memory, 12_MB};
        cache.trigger_gc_memory = std::numeric_limits<u64>::max();
        const VAddr address = Common::AlignUp(mapping.Address(), 1_MB) + Guard;
        const auto make_info = [&](VAddr base, u32 width, u32 height, u32 layers = 1) {
            ImageInfo info{};
            info.guest_address = base;
            info.pixel_format = vk::Format::eR8G8B8A8Unorm;
            info.type = AmdGpu::ImageType::Color2D;
            info.resources = {1, layers};
            info.size = {width, height, 1};
            info.pitch = width;
            info.num_bits = 32;
            info.tile_mode = AmdGpu::TileMode::DisplayLinearGeneral;
            info.array_mode = AmdGpu::GetArrayMode(info.tile_mode);
            info.UpdateSize();
            return info;
        };
        std::vector<std::pair<ImageId, u64>> original_ids;
        const auto insert = [&](const ImageInfo& info) {
            const auto id = cache.slot_images.insert(instance, scheduler, cache.blit_helper,
                                                     cache.slot_image_views, info);
            cache.RegisterImage(id);
            original_ids.emplace_back(id, cache.GetImage(id).image_uid);
            return id;
        };
        const auto info = make_info(address, Width, Height);
        Require(info.guest_size == Bytes, "Unexpected fixture image footprint");
        Require((address >> 20) != ((address + info.guest_size - 1) >> 20),
                "Fixture image must cross page-table pages");
        std::vector<ImageId> bucket_nonmatches;
        const auto insert_nonmatches = [&](u64 offset, u32 count) {
            for (u32 i = 0; i < count; ++i) {
                const auto filler_info = make_info(address + offset + u64{i} * 4096, 16, 16);
                Require(filler_info.guest_address != address &&
                            (filler_info.guest_address >> 20) == (address >> 20) &&
                            ((filler_info.guest_address + filler_info.guest_size - 1) >> 20) ==
                                (address >> 20) &&
                            filler_info.guest_address >= mapping.Address() &&
                            filler_info.guest_address + filler_info.guest_size <=
                                mapping.Address() + mapping.bytes,
                        "Non-match must fit the same first page and guest mapping");
                bucket_nonmatches.push_back(insert(filler_info));
            }
        };
        // Surround the candidates with unrelated small images in the same
        // page-table bucket. Their address must never match the large image.
        insert_nonmatches(64_KB, 64);
        const auto first = insert(info);
        const auto second = insert(info);
        auto srgb_info = info;
        srgb_info.pixel_format = vk::Format::eR8G8B8A8Srgb;
        const auto compatible = insert(srgb_info);
        auto shifted_info = info;
        shifted_info.guest_address += Guard;
        const auto shifted = insert(shifted_info);
        insert_nonmatches(700_KB, 8);
        Require(bucket_nonmatches.size() == 72, "Missing first-page non-matches");

        const auto check_registration = [&](ImageId id, size_t expected_count) {
            const auto& registered_info = cache.GetImage(id).info;
            cache.ForEachPage(registered_info.guest_address, registered_info.guest_size,
                [&](u64 page) {
                    const auto* entries = cache.page_table.find(page);
                    Require(entries != nullptr, "Image page-table leaf is missing");
                    Require(std::count(entries->begin(), entries->end(), id) == expected_count,
                            "Image registration count is incorrect");
                    for (auto it = entries->begin(); it != entries->end(); ++it)
                        Require(std::find(entries->begin(), it, *it) == it,
                                "Page contains duplicate image IDs");
                });
        };
        for (auto id : {first, second, compatible, shifted}) check_registration(id, 1);
        for (const auto id : bucket_nonmatches) check_registration(id, 1);

        const auto oracle = [&](const TextureCache::ImageDesc& desc, bool exact_format) {
            ImageId result{};
            cache.ForEachImageInRegion(desc.info.guest_address, desc.info.guest_size,
                [&](ImageId id, Image& image) {
                    const auto& candidate = image.info;
                    if (candidate.guest_address == desc.info.guest_address &&
                        candidate.guest_size == desc.info.guest_size &&
                        candidate.size == desc.info.size &&
                        IsVulkanFormatCompatible(candidate.pixel_format, desc.info.pixel_format) &&
                        IsViewTypeCompatible(desc.info.type, candidate.type) &&
                        (!exact_format || candidate.pixel_format == desc.info.pixel_format))
                        result = id;
                });
            return result;
        };
        const auto lookup = [&](ImageId expected, bool exact_format) {
            TextureCache::ImageDesc desc{};
            desc.info = info;
            Require(oracle(desc, exact_format) == expected, "Independent oracle disagrees");
            const auto before_tick = scheduler.CurrentTick();
            const auto result = cache.FindImage(desc, exact_format);
            Require(result == expected, "Exact lookup changed candidate selection");
            Require(scheduler.CurrentTick() == before_tick, "Exact lookup submitted GPU work");
            Require(cache.GetImage(result).tick_accessed_last == before_tick,
                    "Exact lookup omitted access timestamp");
            for (auto id : {first, second, shifted})
                Require(False(cache.GetImage(id).flags & ImageFlagBits::Picked),
                        "Lookup leaked temporary Picked state");
            for (const auto id : bucket_nonmatches)
                Require(False(cache.GetImage(id).flags & ImageFlagBits::Picked),
                        "Lookup leaked temporary Picked state into a non-match");
            return result;
        };
        lookup(compatible, false);
        lookup(second, true);
        cache.GetImage(compatible).flags |= ImageFlagBits::Picked;
        lookup(second, false);
        Require(True(cache.GetImage(compatible).flags & ImageFlagBits::Picked),
                "Lookup changed a pre-existing Picked state");
        cache.GetImage(compatible).flags &= ~ImageFlagBits::Picked;

        Require(cache.FindImageFromRange(address, Bytes, false) == first,
                "Range lookup must return the first exact size match");
        Require(!cache.FindImageFromRange(address, Bytes - Guard, false),
                "Ambiguous partial matches must not select an alias");
        Require(!cache.FindImageFromRange(address + 5_MB, Guard, false),
                "Range lookup found an image at an unrelated address");
        Require(!cache.FindImageFromRange(address, 0, false),
                "A zero-length range must not match an image");
        // Only the second alias is download-safe. A sole valid candidate may
        // serve a smaller copy, regardless of the other aliases' sizes.
        cache.GetImage(second).flags &= ~ImageFlagBits::Dirty;
        cache.GetImage(second).flags |= ImageFlagBits::GpuModified;
        Require(cache.FindImageFromRange(address, Bytes - Guard, true) == second,
                "Range lookup lost the sole download-safe partial match");
        cache.GetImage(second).flags |= ImageFlagBits::Picked;
        Require(!cache.FindImageFromRange(address, Bytes, true),
                "Range lookup returned a previously picked image");
        cache.GetImage(second).flags &= ~ImageFlagBits::Picked;

        // A stencil view can cover part of the most recently registered same-base image.
        auto depth_info = make_info(address + 5_MB, 64, 64);
        depth_info.pixel_format = vk::Format::eD32Sfloat;
        depth_info.props.is_depth = true;
        depth_info.stencil_addr = address;
        depth_info.stencil_size = Bytes - Guard;
        const auto depth = insert(depth_info);
        cache.GetImage(depth).flags &= ~ImageFlagBits::Dirty;
        TextureCache::ImageDesc depth_desc{};
        depth_desc.type = TextureCache::BindingType::DepthTarget;
        depth_desc.info = depth_info;
        depth_desc.view_info.format = depth_info.pixel_format;
        (void)cache.FindDepthTarget(depth, depth_desc);
        Require(cache.GetAssociatedDepth(cache.GetImage(compatible)) == depth &&
                    !cache.GetAssociatedDepth(cache.GetImage(second)) &&
                    !cache.GetAssociatedDepth(cache.GetImage(shifted)),
                "Stencil registration order or base address changed");
        cache.GetImage(compatible).flags |= ImageFlagBits::Picked;
        (void)cache.FindDepthTarget(depth, depth_desc);
        Require(cache.GetAssociatedDepth(cache.GetImage(second)) == depth &&
                    True(cache.GetImage(compatible).flags & ImageFlagBits::Picked),
                "Stencil lookup failed to skip a previously picked alias");
        cache.GetImage(compatible).flags &= ~ImageFlagBits::Picked;

        // Give the selected duplicate distinctive GPU data. Lookups must neither
        // re-upload guest zeros nor replace the backing image with a sibling.
        auto& selected = cache.GetImage(second);
        selected.Transit(vk::ImageLayout::eTransferDstOptimal,
                         vk::AccessFlagBits2::eTransferWrite, {});
        const vk::ImageSubresourceRange whole{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        scheduler.CommandBuffer().clearColorImage(selected.GetImage(),
            vk::ImageLayout::eTransferDstOptimal,
            vk::ClearColorValue{std::array<float, 4>{1.f, 0.f, 1.f, 1.f}}, whole);
        selected.flags &= ~ImageFlagBits::Dirty;
        selected.flags |= ImageFlagBits::GpuModified;
        for (u32 repeat = 0; repeat < 256; ++repeat) lookup(second, true);
        Buffer readback{instance, scheduler, MemoryUsage::Download, 0, AllFlags,
                        Bytes + 2 * Guard};
        readback.Fill(0, readback.SizeBytes(), Canary);
        const vk::BufferMemoryBarrier2 before{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .buffer = readback.Handle(), .offset = 0, .size = readback.SizeBytes()};
        scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &before});
        selected.Transit(vk::ImageLayout::eTransferSrcOptimal,
                         vk::AccessFlagBits2::eTransferRead, {});
        const vk::BufferImageCopy copy{
            .bufferOffset = Guard,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageExtent = {Width, Height, 1}};
        scheduler.CommandBuffer().copyImageToBuffer(selected.GetImage(),
            vk::ImageLayout::eTransferSrcOptimal, readback.Handle(), copy);
        const vk::BufferMemoryBarrier2 after{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
            .buffer = readback.Handle(), .offset = 0, .size = readback.SizeBytes()};
        scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &after});
        scheduler.Finish();
        const auto* words = reinterpret_cast<const u32*>(readback.MapReadback());
        readback.InvalidateReadback();
        Require(std::all_of(words, words + Guard / 4,
                            [](u32 value) { return value == Canary; }), "Head guard changed");
        Require(std::all_of(words + (Guard + Bytes) / 4,
                            words + (2 * Guard + Bytes) / 4,
                            [](u32 value) { return value == Canary; }), "Tail guard changed");
        Require(std::all_of(words + Guard / 4, words + (Guard + Bytes) / 4,
                            [](u32 value) { return value == 0xffff00ff; }),
                "Exact lookup changed selected GPU content");

        cache.UnregisterImage(first);
        check_registration(first, 0);
        cache.RegisterImage(first);
        check_registration(first, 1);
        lookup(first, true); // Re-registration moves this candidate to the end.
        cache.UnregisterImage(second);
        check_registration(second, 0);
        cache.RegisterImage(second);
        check_registration(second, 1);
        lookup(second, true);

        cache.FreeImage(compatible);
        check_registration(compatible, 0);
        lookup(second, false);
        cache.FreeImage(second);
        check_registration(second, 0);
        // The second slot is still pending deletion until completion, but must
        // already be absent from all authoritative page-table lists.
        TextureCache::ImageDesc surviving_desc{};
        surviving_desc.info = info;
        Require(cache.FindImage(surviving_desc, true) == first,
                "Unregistered pending image was still selected");

        const auto parent_info = make_info(address + 6_MB, 128, 128, 2);
        const auto parent = insert(parent_info);
        TextureCache::ImageDesc slice_desc{};
        slice_desc.info = make_info(parent_info.guest_address + 128 * 128 * 4, 128, 128);
        Require(cache.FindImage(slice_desc) == parent,
                "Overlap fallback failed to retain an array parent");
        Require(slice_desc.view_info.range.base.layer == 1,
                "Overlap fallback lost the array layer offset");
        Require(False(cache.GetImage(parent).flags & ImageFlagBits::Picked),
                "Fallback leaked temporary Picked state");

        // All aliases must leave the index on unmap, including entries on later
        // pages. A new registration must not return the old deferred object.
        cache.UnmapMemory(address, info.guest_size + Guard);
        for (const auto id : bucket_nonmatches) check_registration(id, 0);
        TextureCache::ImageDesc recreated_desc{};
        recreated_desc.info = info;
        const auto recreated = cache.FindImage(recreated_desc, true);
        Require(recreated != first && recreated != second && recreated != compatible &&
                    recreated != shifted,
                "Unmap left an old exact-match candidate reachable");
        original_ids.emplace_back(recreated, cache.GetImage(recreated).image_uid);
        cache.UnmapMemory(mapping.Address(), mapping.bytes);
        scheduler.Finish();
        const auto reused = cache.FindImage(recreated_desc, true);
        const auto previous = std::find_if(original_ids.begin(), original_ids.end(),
            [&](const auto& entry) { return entry.first == reused; });
        Require(previous != original_ids.end(), "Fixture did not reuse a retired slot");
        Require(cache.GetImage(reused).image_uid != previous->second,
                "Retired image identity survived slot reuse");
        check_registration(reused, 1);
        Require(cache.FindImage(recreated_desc, true) == reused,
                "Reused slot cannot be found by exact lookup");
        cache.UnmapMemory(mapping.Address(), mapping.bytes);
        scheduler.Finish();
        std::puts("TEXTURE_LOOKUP_CONTRACT PASS pages=5 duplicates=2 compatible_format=1 "
                  "exact_format=1 picked=1 shifted_alias=1 bucket_nonmatches=72 repeated_hits=256 "
                  "gpu_bytes=4194304 guards=8192 unregister=1 reregister=1 slot_reuse=1 unique_lists=1 array_slice=1 unmap=1");
    }
};
} // namespace VideoCore

int main(int argc, char** argv) {
    const bool border_only = argc == 2 && std::string_view{argv[1]} == "--sampler-border";
    if (argc != 1 && !border_only) return 2;
    const auto path = std::filesystem::temp_directory_path() /
                      ("lumen-texture-lookup-contract-" + std::to_string(getpid()));
    try {
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("texture-lookup-contract.log");
        UserSettings.Load();
        EmulatorSettings.SetReadbacksMode(GpuReadbacksMode::Disabled);
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::info);
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen texture lookup contract", "texture-lookup-contract");
#ifdef __ANDROID__
            Require(LumenAndroidConfigureVulkanDriver("PS4", "", "", {}, "system"),
                    "Android system Vulkan loader could not be configured");
#endif
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            AmdGpu::Liverpool liverpool;
            Vulkan::Rasterizer rasterizer(instance, scheduler, &liverpool);
            std::exception_ptr failure;
            liverpool.SendCommand<true>([&] {
                try {
                    if (border_only) {
                        VideoCore::TextureLookupContractTest::SamplerBorder(instance, rasterizer.GetTextureCache());
                    } else {
                        VideoCore::TextureLookupContractTest::Check(
                            instance, scheduler, rasterizer.GetTextureCache());
                    }
                } catch (...) {
                    failure = std::current_exception();
                    scheduler.Finish();
                }
            });
            if (failure) std::rethrow_exception(failure);
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        std::puts("TEXTURE_LOOKUP_CONTRACT PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "TEXTURE_LOOKUP_CONTRACT FAIL: %s\n", error.what());
        return 1;
    }
}
