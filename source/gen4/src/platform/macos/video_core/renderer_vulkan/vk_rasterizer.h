// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <functional>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "common/recursive_lock.h"
#include "common/shared_first_mutex.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/cpu_write_journal.h"
#include "video_core/page_manager.h"
#include "video_core/guest_publication_inspection.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/texture_cache/texture_cache.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {

class Scheduler;
class RenderState;
class GraphicsPipeline;

class Rasterizer {
public:
    explicit Rasterizer(const Instance& instance, Scheduler& scheduler,
                        AmdGpu::Liverpool* liverpool);
    ~Rasterizer();

    [[nodiscard]] Scheduler& GetScheduler() noexcept {
        return scheduler;
    }

    [[nodiscard]] VideoCore::BufferCache& GetBufferCache() noexcept {
        return buffer_cache;
    }

    [[nodiscard]] VideoCore::TextureCache& GetTextureCache() noexcept {
        return texture_cache;
    }

    void Draw(bool is_indexed, u32 index_offset = 0);
    void DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 size, u32 max_count,
                      VAddr count_address);

    void DispatchDirect();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);

    void ScopeMarkerBegin(const std::string_view& str, bool from_guest = false);
    void ScopeMarkerEnd(bool from_guest = false);
    void ScopedMarkerInsert(const std::string_view& str, bool from_guest = false);
    void ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                 bool from_guest = false);

    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds);
    u32 ReadDataFromGds(u32 gsd_offset);
    bool InvalidateMemory(VAddr addr, u64 size, bool is_write_fault = false);
    bool ReadMemory(VAddr addr, u64 size, bool download = true, bool trace = false);
    void PublishMemory(VAddr addr, u64 size, const std::function<void()>& write);
    bool IsMapped(VAddr addr, u64 size);
    void MapMemory(VAddr addr, u64 size);
    void UnmapMemory(VAddr addr, u64 size);

    void BeginGuestPublication();
    void EndGuestPublication(bool inspect_host_writes = true);
    // Only for a packet proven to issue no guest or resource GPU writes.
    [[nodiscard]] bool CanDeferGuestPublication();
    [[nodiscard]] VideoCore::GuestPublicationInspection::CallbackScope
    TrackGuestPublicationCallback(bool nested);

    void CpSync();
    u64 Flush();
    void Finish();
    void OnSubmit();

    void ProcessPendingCpuWrites() {
        buffer_cache.ProcessPendingCpuWrites();
    }

    PipelineCache& GetPipelineCache() {
        return pipeline_cache;
    }

    template <typename Func>
    void ForEachMappedRangeInRange(VAddr addr, u64 size, Func&& func) {
        const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        for (const auto& mapped_range : (mapped_ranges & range)) {
            func(mapped_range);
        }
    }

private:
    void PrepareRenderState(const GraphicsPipeline* pipeline);
    RenderState BeginRendering(const GraphicsPipeline* pipeline);
    void Resolve();
    void DepthStencilCopy(bool is_depth, bool is_stencil);
    void EliminateFastClear();
    VideoCore::Buffer& GetAutomaticQuadIndexBuffer(u32 index_count);

    void BeginGuestDraw(const GraphicsPipeline* pipeline, bool is_indexed, RenderState& state);
    void UpdateDynamicState(const GraphicsPipeline* pipeline, bool is_indexed, float scale) const;
    void UpdateViewportScissorState(float scale) const;
    void UpdateDepthStencilState() const;
    void UpdatePrimitiveState(bool is_indexed) const;
    void UpdateRasterizationState() const;
    void UpdateColorBlendingState(const GraphicsPipeline* pipeline) const;

    bool FilterDraw();

    void BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                     Shader::PushData& push_data, bool can_snapshot_buffers);
    bool CanSnapshotGraphicsBuffers(const Pipeline& pipeline) const;
    void BindImageTable(const Shader::Info& stage, const Shader::ImageResource& image_desc);
    void BindTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                      std::span<const vk::Sampler> samplers);
    bool BindResources(const Pipeline* pipeline);
    bool PrepareShaderSourcePage(VAddr address, u64 size);
    std::unique_ptr<VideoCore::Buffer> IsolateReadConstGuestBuffer(VAddr addr, u64 size);
    void RetireIsolatedReadConstSnapshots();

    bool ReadSourcePage(VAddr address);
    void RecordSourceWrites(u64 first_generation);

    void ResetBindings() {
        for (auto& image_id : bound_images) {
            texture_cache.GetImage(image_id).binding = {};
        }
        bound_images.clear();
    }

    bool IsComputeMetaClear(const Pipeline* pipeline);
    bool IsComputeImageCopy(const Pipeline* pipeline);
    bool IsComputeImageClear(const Pipeline* pipeline);

private:
    friend class VideoCore::BufferCache;
    friend class SharedMemorySpillContractTest;

    const bool mobile_720p;
    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::PageManager page_manager;
    VideoCore::GuestPublicationInspection publication_inspection;
    VideoCore::BufferCache buffer_cache;
    VideoCore::TextureCache texture_cache;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    boost::icl::interval_set<VAddr> mapped_ranges;
    Common::SharedFirstMutex mapped_ranges_mutex;
    PipelineCache pipeline_cache;

    using RenderTargetInfo = std::pair<VideoCore::ImageId, VideoCore::TextureCache::ImageDesc>;
    std::array<RenderTargetInfo, AmdGpu::NUM_COLOR_BUFFERS> cb_descs;
    std::pair<VideoCore::ImageId, VideoCore::TextureCache::ImageDesc> db_desc;
    boost::container::small_vector<vk::DescriptorImageInfo,
                                   Shader::NUM_IMAGES + Shader::NUM_SAMPLERS>
        image_infos;
    boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS> buffer_infos;
    boost::container::small_vector<VideoCore::ImageId, Shader::NUM_IMAGES> bound_images;

    u32 set_write_index{};
    Pipeline::DescriptorWrites set_writes;
    Pipeline::BufferBarriers buffer_barriers;
    u64 shader_buffer_command_id{};
    Shader::PushData push_data;

    using BufferBindingInfo = std::tuple<VideoCore::BufferId, AmdGpu::Buffer, u64>;
    boost::container::static_vector<BufferBindingInfo, Shader::NUM_BUFFERS> buffer_bindings;
    std::vector<std::unique_ptr<VideoCore::Buffer>> isolated_readconst_buffers;
    u32 isolated_readconst_hits{};
    std::unique_ptr<VideoCore::Buffer> shared_memory_spill_buffer;
    std::optional<std::array<u32, 3>> shared_memory_dispatch_groups;
    std::unique_ptr<VideoCore::Buffer> automatic_quad_indices;
    u32 automatic_quad_index_capacity{};
    using ImageBindingInfo = std::pair<VideoCore::ImageId, VideoCore::TextureCache::ImageDesc>;
    boost::container::small_vector<ImageBindingInfo, Shader::NUM_IMAGES> image_bindings;
    bool fault_process_pending{};
    std::vector<VideoCore::CpuWriteJournal::Range> cpu_write_batch;
    bool pending_gpu_write{};
    bool attachment_feedback_loop{};

    struct SourceWriteEvent {
        vk::UniqueEvent event;
        u64 tick{};
        u64 first_generation{};
        u64 last_generation{};
    };
    std::array<SourceWriteEvent, 256> source_write_events;
    u32 source_write_event_index{};
};

} // namespace Vulkan
