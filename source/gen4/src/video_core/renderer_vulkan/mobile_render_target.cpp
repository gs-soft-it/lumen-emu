// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/mobile_render_target.h"

#include <algorithm>
#include <cmath>
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include <vk_mem_alloc.h>

namespace Vulkan {

// The guest cache keeps its native dimensions, views and address ranges. A cleared
// color pass can rasterize into a smaller attachment and publish its pixels when
// the scheduler ends the pass, before any alias, copy, sample or readback.
struct MobileColorTarget {
    VideoCore::UniqueImage image;
    vk::UniqueImageView view;
    u64 last_used_tick{};
};

namespace {
constexpr auto Color = vk::ImageAspectFlagBits::eColor;
constexpr auto Attachment = vk::ImageLayout::eColorAttachmentOptimal;

vk::ImageMemoryBarrier2 ColorBarrier(vk::Image image, vk::ImageLayout before,
                                      vk::ImageLayout after) {
    return {
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .oldLayout = before, .newLayout = after,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = {Color, 0, 1, 0, 1},
    };
}

std::shared_ptr<MobileColorTarget> CreateTarget(const Instance& instance, vk::Format format) {
    auto target = std::make_shared<MobileColorTarget>();
    auto& image = target->image;
    image.allocator = instance.GetAllocator();
    image.device = instance.GetDevice();
    image.image_ci = {
        .imageType = vk::ImageType::e2D, .format = format,
        .extent = {MobileVideoMode::Width720p, MobileVideoMode::Height720p, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc |
                 vk::ImageUsageFlagBits::eSampled,
    };
    const VkImageCreateInfo ci = image.image_ci;
    const VmaAllocationCreateInfo alloc{
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT, .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage result{};
    if (vmaCreateImage(image.allocator, &ci, &alloc, &result, &image.allocation, nullptr) != VK_SUCCESS) {
        return {};
    }
    image.image = result;
    auto view = image.device.createImageViewUnique(vk::ImageViewCreateInfo{
        .image = image.image, .viewType = vk::ImageViewType::e2D, .format = format,
        .subresourceRange = {Color, 0, 1, 0, 1},
    });
    if (view.result != vk::Result::eSuccess) {
        return {};
    }
    target->view = std::move(view.value);
    return target;
}

bool CanScaleDraw(const GraphicsPipeline& pipeline) {
    const auto& key = pipeline.GetGraphicsKey();
    if (key.num_samples != 1 || key.polygon_mode != AmdGpu::PolygonMode::Fill) return false;
    switch (key.prim_type) {
    case AmdGpu::PrimitiveType::TriangleList:
    case AmdGpu::PrimitiveType::TriangleStrip:
    case AmdGpu::PrimitiveType::TriangleFan:
    case AmdGpu::PrimitiveType::RectList:
    case AmdGpu::PrimitiveType::QuadList:
        break;
    default:
        return false;
    }
    const auto* ps = pipeline.GetStages()[u32(Shader::LogicalStage::Fragment)];
    return ps && ps->supports_reduced_color_pass;
}
} // namespace

void Rasterizer::BeginGuestDraw(const GraphicsPipeline* pipeline, bool is_indexed, RenderState& state) {
    pipeline->BindResources(set_writes, buffer_barriers, push_data);
    float scale = 1.f;
    if (mobile_720p && state.height > MobileVideoMode::Height720p && state.width * 9u == state.height * 16u &&
        state.num_color_attachments == 1 && cb_descs[0].first && !state.depth_stencil_attachment.image_view &&
        !attachment_feedback_loop && CanScaleDraw(*pipeline)) {
        const auto& [id, desc] = cb_descs[0];
        const auto& image = texture_cache.GetImage(id);
        const auto& ci = image.backing->image.image_ci;
        if (ci.imageType == vk::ImageType::e2D && ci.extent.width == state.width &&
            ci.extent.height == state.height && ci.mipLevels == 1 && ci.arrayLayers == 1 &&
            ci.samples == vk::SampleCountFlagBits::e1 && ci.format == desc.view_info.format) {
            const auto guest_width = state.width;
            if (scheduler.TryScaleColorPass(state, image.GetImage(), ci.format)) {
                scale = static_cast<float>(state.width) / guest_width;
            }
        }
    }
    UpdateDynamicState(pipeline, is_indexed, scale);
    scheduler.BeginRendering(state);
}

bool Scheduler::TryScaleColorPass(RenderState& state, vk::Image target, vk::Format format) {
    auto& color = state.color_attachments[0];
    if (color.image_layout != Attachment) return false;
    if (!color.is_clear) {
        // A LOAD on native contents may include high-resolution pixels outside the
        // draw. Only inherit a low-resolution LOAD while its producer is still open.
        if (!is_rendering || target != mobile_destination) return false;
        state = render_state;
        return true;
    }
    constexpr auto features = vk::FormatFeatureFlagBits2::eColorAttachment |
                              vk::FormatFeatureFlagBits2::eBlitSrc | vk::FormatFeatureFlagBits2::eBlitDst |
                              vk::FormatFeatureFlagBits2::eSampledImageFilterLinear;
    if (!instance.IsFormatSupported(format, features)) return false;
    EndRendering();
    if (!mobile_target || mobile_target->image.image_ci.format != format) {
        // Keep at most one scratch allocation alive. Alternating formats within
        // in-flight work can still draw at guest size without waiting on the GPU.
        if (mobile_target && !IsFree(mobile_target->last_used_tick)) return false;
        mobile_target = CreateTarget(instance, format);
        if (!mobile_target) return false;
    }

    const auto barrier = ColorBarrier(mobile_target->image, vk::ImageLayout::eUndefined, Attachment);
    current_cmdbuf.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    mobile_target->last_used_tick = CurrentTick();
    mobile_destination = target;
    mobile_destination_extent = vk::Extent2D{state.width, state.height};
    state.width = MobileVideoMode::Width720p;
    state.height = MobileVideoMode::Height720p;
    color.image_view = *mobile_target->view;
    return true;
}

void Scheduler::PublishMobileColorTarget() {
    const auto destination = std::exchange(mobile_destination, {});
    const auto src = vk::ImageLayout::eTransferSrcOptimal;
    const auto dst = vk::ImageLayout::eTransferDstOptimal;
    const std::array barriers{ColorBarrier(mobile_target->image, Attachment, src),
                              ColorBarrier(destination, Attachment, dst)};
    current_cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = barriers.size(), .pImageMemoryBarriers = barriers.data()});
    vk::ImageBlit copy{};
    copy.srcSubresource = copy.dstSubresource = {Color, 0, 0, 1};
    copy.srcOffsets[1] = vk::Offset3D{MobileVideoMode::Width720p, MobileVideoMode::Height720p, 1};
    copy.dstOffsets[1] = vk::Offset3D{static_cast<s32>(mobile_destination_extent.width),
                                      static_cast<s32>(mobile_destination_extent.height), 1};
    current_cmdbuf.blitImage(mobile_target->image, src, destination, dst, copy, vk::Filter::eNearest);
    const auto barrier = ColorBarrier(destination, dst, Attachment);
    current_cmdbuf.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

void ScaleMobileViewportScissors(Viewports& viewports, Scissors& scissors, float scale) {
    for (auto& vp : viewports) {
        vp.x *= scale;
        vp.y *= scale;
        vp.width *= scale;
        vp.height *= scale;
    }
    // Include a raster pixel exactly when its center lies in the guest scissor.
    const auto edge = [scale](s64 value, u32 limit) {
        return static_cast<s32>(std::clamp(std::ceil(value * static_cast<double>(scale) - 0.5),
                                           0., static_cast<double>(limit)));
    };
    for (auto& rect : scissors) {
        const auto left = edge(rect.offset.x, MobileVideoMode::Width720p);
        const auto top = edge(rect.offset.y, MobileVideoMode::Height720p);
        const auto right = edge(s64(rect.offset.x) + rect.extent.width, MobileVideoMode::Width720p);
        const auto bottom = edge(s64(rect.offset.y) + rect.extent.height, MobileVideoMode::Height720p);
        rect = vk::Rect2D{{left, top}, {u32(right - left), u32(bottom - top)}};
    }
}
} // namespace Vulkan
