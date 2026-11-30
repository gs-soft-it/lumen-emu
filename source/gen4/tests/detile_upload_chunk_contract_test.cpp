// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <vector>
#include <unistd.h>
#include <vk_mem_alloc.h>
#include "common/alignment.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/user_settings.h"
#include "input/controller.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/tile_manager.h"
#include "video_core/texture_cache/tiling_upload_plan.h"

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen bounded detile upload contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
}
namespace {
constexpr u32 Canary = 0x5a7e913c;
constexpr u32 CompareBytes = 4_MB;
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
void FillPattern(u8* data, u32 bytes, u32 seed) {
    for (u32 i = 0; i < bytes; i += sizeof(u32)) {
        u32 word = (i / sizeof(u32)) ^ (seed * 0x9e3779b9u);
        word = (word ^ (word >> 16)) * 0x7feb352du;
        word = (word ^ (word >> 15)) * 0x846ca68bu;
        word ^= word >> 16;
        std::memcpy(data + i, &word, std::min<u32>(sizeof(word), bytes - i));
    }
}
struct Counts { u32 allocations; u64 bytes; };
Counts Count(const Vulkan::Instance& instance) {
    VmaTotalStatistics stats{};
    vmaCalculateStatistics(instance.GetAllocator(), &stats);
    return {stats.total.statistics.allocationCount, stats.total.statistics.allocationBytes};
}
void MemoryBarrier(Vulkan::Scheduler& scheduler, vk::PipelineStageFlags2 source_stage,
                   vk::AccessFlags2 source_access, vk::PipelineStageFlags2 target_stage,
                   vk::AccessFlags2 target_access) {
    const vk::MemoryBarrier2 barrier{.srcStageMask=source_stage, .srcAccessMask=source_access,
        .dstStageMask=target_stage, .dstAccessMask=target_access};
    scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount=1, .pMemoryBarriers=&barrier});
}
std::vector<vk::BufferImageCopy> Copies(const VideoCore::ImageInfo& info) {
    std::vector<vk::BufferImageCopy> result;
    for (u32 mip=0; mip<info.resources.levels; ++mip) {
        const auto& layout=info.mips_layout[mip];
        result.push_back({.bufferOffset=layout.offset, .bufferRowLength=layout.pitch,
            .bufferImageHeight=layout.height,
            .imageSubresource={.aspectMask=vk::ImageAspectFlagBits::eColor, .mipLevel=mip,
                .baseArrayLayer=0, .layerCount=info.resources.layers},
            .imageExtent={std::min(std::max(info.size.width>>mip,1u),layout.pitch),
                std::min(std::max(info.size.height>>mip,1u),layout.height),
                info.props.is_volume ? std::max(info.size.depth>>mip,1u) : 1u}});
    }
    return result;
}
VideoCore::ImageInfo Info(u32 width,u32 height,u32 depth,u32 layers,u32 mips,u32 bits,
                          vk::Format format,bool block,AmdGpu::TileMode mode) {
    VideoCore::ImageInfo info{};
    info.type=depth>1 ? AmdGpu::ImageType::Color3D :
        layers>1 ? AmdGpu::ImageType::Color2DArray : AmdGpu::ImageType::Color2D;
    info.size={width,height,depth}; info.pitch=width;
    info.resources={mips,layers}; info.num_bits=bits; info.pixel_format=format;
    info.props.is_volume=depth>1; info.props.is_block=block; info.props.is_tiled=true;
    info.tile_mode=mode; info.array_mode=AmdGpu::GetArrayMode(mode); info.UpdateSize();
    return info;
}

// This readback walks the original image dimensions independently of the upload
// planner, with tightly packed rows. Omitted mip/slice/row chunks cannot hide in
// a second use of the same planner. Every logical texel/block is compared.
void CompareImages(const Vulkan::Instance& instance,Vulkan::Scheduler& scheduler,
                   VideoCore::Image& reference,VideoCore::Image& candidate,
                   VideoCore::Buffer& readback,u32 guard) {
    const auto& info=reference.info;
    const u32 block=info.props.is_block ? 4 : 1;
    const u32 element_bytes=info.num_bits/8;
    const u32 stride=CompareBytes+2*guard;
    reference.Transit(vk::ImageLayout::eTransferSrcOptimal,vk::AccessFlagBits2::eTransferRead,{});
    candidate.Transit(vk::ImageLayout::eTransferSrcOptimal,vk::AccessFlagBits2::eTransferRead,{});
    for (u32 mip=0;mip<info.resources.levels;++mip) {
        const u32 width=std::max(info.size.width>>mip,1u);
        const u32 height=std::max(info.size.height>>mip,1u);
        const u32 rows=(height+block-1)/block;
        const u32 row_bytes=((width+block-1)/block)*element_bytes;
        const u32 slices=info.props.is_volume ? std::max(info.size.depth>>mip,1u) : info.resources.layers;
        Require(row_bytes<=CompareBytes,"Test row exceeds its comparison buffer");
        const u64 slice_bytes=u64{row_bytes}*rows;
        for (u32 slice=0;slice<slices;) {
            const u32 count=slice_bytes<=CompareBytes
                ? static_cast<u32>(std::min<u64>(slices-slice,CompareBytes/slice_bytes)) : 1;
            for (u32 first_row=0;first_row<rows;) {
                const u32 row_count=std::min(rows-first_row,CompareBytes/row_bytes);
                const u32 bytes=row_bytes*row_count*count;
                readback.Fill(0,readback.SizeBytes(),Canary);
                vk::BufferImageCopy copy{.bufferOffset=guard,
                    .imageSubresource={.aspectMask=vk::ImageAspectFlagBits::eColor,
                        .mipLevel=mip,.baseArrayLayer=info.props.is_volume ? 0u : slice,
                        .layerCount=info.props.is_volume ? 1u : count},
                    .imageOffset={0,static_cast<s32>(first_row*block),
                        info.props.is_volume ? static_cast<s32>(slice) : 0},
                    .imageExtent={width,std::min(row_count*block,height-first_row*block),
                        info.props.is_volume ? count : 1u}};
                scheduler.CommandBuffer().copyImageToBuffer(reference.GetImage(),
                    vk::ImageLayout::eTransferSrcOptimal,readback.Handle(),copy);
                copy.bufferOffset+=stride;
                scheduler.CommandBuffer().copyImageToBuffer(candidate.GetImage(),
                    vk::ImageLayout::eTransferSrcOptimal,readback.Handle(),copy);
                MemoryBarrier(scheduler,vk::PipelineStageFlagBits2::eTransfer,
                    vk::AccessFlagBits2::eTransferWrite,vk::PipelineStageFlagBits2::eHost,
                    vk::AccessFlagBits2::eHostRead);
                scheduler.Finish();
                const auto* data=readback.MapReadback();
                Require(data!=nullptr,"Comparison buffer cannot be mapped");
                readback.InvalidateReadback();
                Require(std::memcmp(data+guard,data+stride+guard,bytes)==0,
                    "Bounded detile output differs from whole-image GPU output");
                for (u32 i=0;i<readback.SizeBytes();++i) {
                    const bool payload=(i>=guard && i-guard<bytes) ||
                        (i>=stride+guard && i-stride-guard<bytes);
                    if (!payload) Require(data[i]==u8(Canary>>((i%4)*8)),
                        "Image copy wrote outside a comparison payload");
                }
                first_row+=row_count;
            }
            slice+=count;
        }
    }
}

void Check(const Vulkan::Instance& instance,Vulkan::Scheduler& scheduler,
           const char* name,const VideoCore::ImageInfo& info,u64 scratch_cap,
           u64 storage_cap,bool selected_mips=false) {
    auto all_copies=Copies(info);
    auto selected=all_copies;
    if (selected_mips) {
        std::erase_if(selected,[](const auto& c){return c.imageSubresource.mipLevel%2!=0;});
    }
    const auto effective_cap=std::min(scratch_cap,storage_cap ? storage_cap :
        u64{instance.GetPhysicalDevice().getProperties().limits.maxStorageBufferRange});
    const auto plan=VideoCore::PlanTilingUpload(info,selected,effective_cap);
    Require(plan && plan->chunks.size()>1 && plan->scratch_bytes<=effective_cap,
        "Fixture did not produce a bounded multi-chunk plan");
    Require(info.guest_size>effective_cap,"Fixture does not exceed the scratch limit");
    auto bad=selected; bad[0].bufferOffset+=4;
    Require(!VideoCore::PlanTilingUpload(info,bad,effective_cap),"Mispacked mip was admitted");
    bad=selected; bad.push_back(selected[0]);
    Require(!VideoCore::PlanTilingUpload(info,bad,effective_cap),"Duplicate mip was admitted");
    const u32 guard=static_cast<u32>(Common::AlignUp(u64{256},instance.StorageMinAlignment()));
    VideoCore::BlitHelper blit{instance,scheduler};
    Common::SlotVector<VideoCore::ImageView> views;
    VideoCore::Image reference{instance,scheduler,blit,views,info};
    VideoCore::Image candidate{instance,scheduler,blit,views,info};
    VideoCore::StreamBuffer upload{instance,scheduler,VideoCore::MemoryUsage::Upload,info.guest_size};
    // Only one parameter record fits this ring. Later windows force a real submit
    // while the scratch lease and image/source references must stay alive.
    VideoCore::StreamBuffer parameters{instance,scheduler,VideoCore::MemoryUsage::Upload,512};
    VideoCore::Buffer tiled{instance,scheduler,VideoCore::MemoryUsage::DeviceLocal,0,
        VideoCore::AllFlags|vk::BufferUsageFlagBits::eShaderDeviceAddress,info.guest_size+2*guard};
    VideoCore::Buffer readback{instance,scheduler,VideoCore::MemoryUsage::Download,0,
        VideoCore::AllFlags,2*(CompareBytes+2*guard)};
    VideoCore::TileManager manager{instance,scheduler,parameters,
        VideoCore::TilingLimits{.max_storage_buffer_range=storage_cap,
                               .max_detile_scratch_bytes=scratch_cap}};
    bool callback_ran{};
    struct Drain {Vulkan::Scheduler& scheduler;~Drain(){scheduler.Finish();}} drain{scheduler};

    tiled.Fill(0,tiled.SizeBytes(),Canary);
    auto [host,offset]=upload.Map(info.guest_size,4);
    FillPattern(host,info.guest_size,0xa7); upload.Commit();
    MemoryBarrier(scheduler,vk::PipelineStageFlagBits2::eHost,vk::AccessFlagBits2::eHostWrite,
        vk::PipelineStageFlagBits2::eTransfer,vk::AccessFlagBits2::eTransferRead);
    scheduler.CommandBuffer().copyBuffer(upload.Handle(),tiled.Handle(),
        vk::BufferCopy{offset,guard,info.guest_size});
    scheduler.Finish();

    // Initialize every destination mip identically, including those deliberately
    // omitted from the selected refresh. The tiled source stays GPU-only.
    auto [initial,initial_offset]=upload.Map(info.guest_size,4);
    FillPattern(initial,info.guest_size,0x29); upload.Commit();
    auto initial_copies=all_copies;
    for (auto& c:initial_copies)c.bufferOffset+=initial_offset;
    reference.Upload(initial_copies,upload.Handle(),initial_offset);
    candidate.Upload(initial_copies,upload.Handle(),initial_offset);
    scheduler.Finish();

    const auto [whole,whole_offset]=manager.DetileImage(tiled.Handle(),guard,info,
        tiled.BufferDeviceAddress());
    auto reference_copies=selected;
    for (auto& c:reference_copies)c.bufferOffset+=whole_offset;
    reference.Upload(reference_copies,whole,whole_offset);
    scheduler.Finish();
    const auto before=Count(instance);
    candidate.flags|=VideoCore::ImageFlagBits::CpuDirty|VideoCore::ImageFlagBits::GpuModified;
    scheduler.DeferOperation([&]{callback_ran=true;});
    const auto tick=scheduler.CurrentTick();
    Require(manager.TryDetileUpload(candidate,selected,tiled.Handle(),guard,tiled.BufferDeviceAddress()),
        "Bounded production upload unexpectedly declined a valid plan");
    Require(!callback_ran,"Uniform wrap ran a deferred callback before upload completed");
    const auto after=Count(instance);
    Require(after.allocations==before.allocations+1 &&
        after.bytes-before.bytes<=Common::AlignUp(u64{plan->scratch_bytes},64_KB),
        "Bounded detile allocated full-size or per-chunk scratch buffers");
    Require(False(candidate.flags&VideoCore::ImageFlagBits::Dirty) &&
        True(candidate.flags&VideoCore::ImageFlagBits::GpuModified),
        "Upload lost image ownership or left partial-refresh flags");
    Require(scheduler.CurrentTick()>tick,"Fixture did not force a uniform-ring submit");
    CompareImages(instance,scheduler,reference,candidate,readback,guard);
    Require(callback_ran,"Deferred callbacks did not resume after upload");
    const auto finished=Count(instance);
    Require(finished.allocations==before.allocations && finished.bytes==before.bytes,
        "Scratch was not retired after its final GPU use");
    readback.Fill(0,readback.SizeBytes(),Canary);
    scheduler.CommandBuffer().copyBuffer(tiled.Handle(),readback.Handle(),
        std::array<vk::BufferCopy,2>{{{0,0,guard},{guard+info.guest_size,guard,guard}}});
    MemoryBarrier(scheduler,vk::PipelineStageFlagBits2::eTransfer,vk::AccessFlagBits2::eTransferWrite,
        vk::PipelineStageFlagBits2::eHost,vk::AccessFlagBits2::eHostRead);
    scheduler.Finish();
    const auto* bytes=readback.MapReadback(); readback.InvalidateReadback();
    for(u32 i=0;i<2*guard;++i)Require(bytes[i]==u8(Canary>>((i%4)*8)),"Tiled source guard changed");
    std::printf("DETILE_UPLOAD_GPU PASS case=%s image_bytes=%u scratch_bytes=%u chunks=%zu "
        "allocation_delta=%llu mips=%u layers=%u depth=%u selected_mips=%zu "
        "source_offset=%u exact_image_bytes=all source_guards=2 callbacks=excluded\n",
        name,info.guest_size,plan->scratch_bytes,plan->chunks.size(),
        static_cast<unsigned long long>(after.bytes-before.bytes),info.resources.levels,
        info.resources.layers,info.size.depth,selected.size(),guard);
}
}
int main() {
    const auto path=std::filesystem::temp_directory_path()/
        ("lumen-detile-upload-contract-"+std::to_string(getpid()));
    try {
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("detile-upload-contract.log"); UserSettings.Load();
        for(auto& [name,logger]:Common::Log::ALL_LOGGERS)logger->set_level(spdlog::level::info);
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320,240,&controllers,"Lumen bounded detile contract","detile-upload-contract");
            Vulkan::Instance instance(window,-1,false,false);
            Vulkan::Scheduler scheduler(instance);
            const auto full_volume = Info(512,512,1024,1,1,16,vk::Format::eR16Uint,false,
                AmdGpu::TileMode::Thick1DThick);
            const auto full_plan = VideoCore::PlanTilingUpload(full_volume,Copies(full_volume),64_MB);
            Require(full_volume.guest_size==512_MB && full_plan &&
                full_plan->scratch_bytes==64_MB && full_plan->chunks.size()==8,
                "512 MiB volume did not plan eight bounded windows");
            for (u32 i=0;i<full_plan->chunks.size();++i) {
                const auto& chunk=full_plan->chunks[i];
                Require(chunk.linear_offset==i*64_MB && chunk.bytes==64_MB &&
                    chunk.copy.imageOffset.z==s32(i*128) && chunk.copy.imageExtent.depth==128,
                    "512 MiB volume changed slice coverage");
            }
            std::puts("DETILE_UPLOAD_PLAN PASS extent=512x512x1024 format=R16Uint tile=19 "
                "guest_bytes=536870912 scratch_bytes=67108864 chunks=8 slices_per_chunk=128 GPU_SUBMISSIONS=0");
            Check(instance,scheduler,"3d_r16_gt64MiB",
                Info(512,512,161,1,1,16,vk::Format::eR16Uint,false,AmdGpu::TileMode::Thick1DThick),64_MB,0);
            Check(instance,scheduler,"array_mips_rows_physical",
                Info(257,129,1,5,4,32,vk::Format::eR8G8B8A8Unorm,false,AmdGpu::TileMode::Display1DThin),8_KB,32_KB,true);
            Check(instance,scheduler,"3d_r8_rows",
                Info(65,39,9,1,3,8,vk::Format::eR8Uint,false,AmdGpu::TileMode::Thin1DThin),1_KB,0);
            Check(instance,scheduler,"bc1_edge_array_mips",
                Info(259,131,1,3,4,64,vk::Format::eBc1RgbaUnormBlock,true,AmdGpu::TileMode::Thin1DThin),1_KB,0,true);
            Check(instance,scheduler,"bc3_edge_rows",
                Info(129,67,1,2,3,128,vk::Format::eBc3UnormBlock,true,AmdGpu::TileMode::Thin1DThin),1_KB,4_KB);
            auto macro = Info(513,259,1,3,4,32,vk::Format::eR8G8B8A8Unorm,false,
                AmdGpu::TileMode::Thin2DThin);
            macro.bank_swizzle = 3;
            Check(instance,scheduler,"macro_array_bank_swizzle",macro,32_KB,64_KB,true);
        }
        Common::Log::Shutdown();UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        std::puts("DETILE_UPLOAD_CHUNK_CONTRACT PASS"); return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"DETILE_UPLOAD_CHUNK_CONTRACT FAIL: %s\n",error.what());return 1;
    }
}
