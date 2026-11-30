#include "common/assert.h"
#include "common/common.h"
#include "common/profiler.h"
#include "common/threads.h"
#include "gen4/mobileVideoMode.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <algorithm>
#include <bit>
#include <cstring>
namespace Libs::Graphics {

CommandBuffer::CommandBuffer(CommandScheduler& scheduler)
    : m_context(scheduler.Context()), m_graphics(scheduler.Graphics()) {}

void CommandBuffer::Begin() {
	EXIT_IF(m_rendering || IsInvalid());
	auto buffer = Handle();

	vk::CommandBufferBeginInfo begin_info {};
	begin_info.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;

	auto result = buffer.begin(&begin_info);

	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
}

void CommandBuffer::End() const {
	EndRendering();
	auto buffer = Handle();

	auto result = buffer.end();

	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
}

void CommandBuffer::SetDebugInfo(uint32_t op, uint64_t submit_id, uint32_t arg0, uint32_t arg1,
                                 uint32_t arg2, uint32_t arg3, uint64_t arg4) {
	m_debug_op        = op;
	m_debug_submit_id = submit_id;
	m_debug_arg0      = arg0;
	m_debug_arg1      = arg1;
	m_debug_arg2      = arg2;
	m_debug_arg3      = arg3;
	m_debug_arg4      = arg4;
}

#if defined(LUMEN_PS5_DIRECT_ENGINE)
void CommandBuffer::UseReducedColorTarget(RenderState& state, const Image& guest,
                                          const ImageViewInfo& view,
                                          const std::optional<std::array<uint32_t, 4>>& clear) {
	if (!clear) {
		// A native LOAD can contain detail outside this draw's coverage.
		if (m_rendering && m_render_state.guest_color == guest.backing.image) {
			state = m_render_state;
		}
		return;
	}
	EndRendering();
	constexpr vk::Extent3D extent {MobileVideoMode::Width720p, MobileVideoMode::Height720p, 1};
	auto found = std::ranges::find_if(m_reduced_color_targets, [&](const auto& image) {
		return image->backing.format == guest.backing.format;
	});
	if (found == m_reduced_color_targets.end()) {
		ImageInfo info {};
		info.extent = extent;
		info.pixel_format = guest.backing.format;
		info.bytes_per_block = guest.info.bytes_per_block;
		m_reduced_color_targets.push_back(std::make_unique<Image>(
		    m_graphics, m_context.GetCommandScheduler(), info));
		found = std::prev(m_reduced_color_targets.end());
	}
	auto& reduced = **found;
	state.guest_color = guest.backing.image;
	state.guest_extent = {state.width, state.height};
	state.reduced_color = reduced.backing.image;
	state.color_attachments[0].image_view = reduced.FindView(view);
	state.color_attachments[0].is_clear = true;
	state.color_attachments[0].clear_value = *clear;
	state.width = extent.width;
	state.height = extent.height;
}
#endif

static vk::ImageMemoryBarrier ColorBarrier(vk::Image image, vk::ImageLayout from, vk::ImageLayout to,
                                           vk::AccessFlags before, vk::AccessFlags after) {
	vk::ImageMemoryBarrier barrier {};
	barrier.image = image;
	barrier.oldLayout = from;
	barrier.newLayout = to;
	barrier.srcAccessMask = before;
	barrier.dstAccessMask = after;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	return barrier;
}

static void StoreReducedColor(vk::CommandBuffer command, const RenderState& state) {
	constexpr auto attachment = vk::ImageLayout::eColorAttachmentOptimal;
	constexpr auto transfer_src = vk::ImageLayout::eTransferSrcOptimal;
	constexpr auto transfer_dst = vk::ImageLayout::eTransferDstOptimal;
	constexpr auto color_access = vk::AccessFlagBits::eColorAttachmentRead |
	                              vk::AccessFlagBits::eColorAttachmentWrite;
	const std::array barriers {
		ColorBarrier(state.reduced_color, attachment, transfer_src, color_access, vk::AccessFlagBits::eTransferRead),
		ColorBarrier(state.guest_color, attachment, transfer_dst, color_access, vk::AccessFlagBits::eTransferWrite)
	};
	command.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                        vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, barriers);
	vk::ImageBlit region {};
	region.srcSubresource = region.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	region.srcOffsets[1] = {static_cast<int32_t>(state.width), static_cast<int32_t>(state.height), 1};
	region.dstOffsets[1] = {static_cast<int32_t>(state.guest_extent.width),
	                        static_cast<int32_t>(state.guest_extent.height), 1};
	command.blitImage(state.reduced_color, transfer_src, state.guest_color, transfer_dst,
	                  region, vk::Filter::eNearest);
	// A subsequent guest access starts from the cache's tracked attachment layout.
	const auto restore = ColorBarrier(state.guest_color, transfer_dst, attachment,
	                                  vk::AccessFlagBits::eTransferWrite, color_access);
	command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                        vk::PipelineStageFlagBits::eColorAttachmentOutput, {}, {}, {}, restore);
}

void CommandBuffer::BeginRendering(const RenderState& state) const {
	if (m_rendering && m_render_state == state) {
		return;
	}
	EXIT_IF(state.width == 0 || state.height == 0 || state.num_layers == 0 ||
	        state.num_color_attachments > RENDER_COLOR_ATTACHMENTS_MAX);
	EndRendering();
	if (state.guest_color) {
		// Reuse the scratch only after the previous pass's resolve, discarding it.
		const auto barrier = ColorBarrier(state.reduced_color, vk::ImageLayout::eUndefined,
		    vk::ImageLayout::eColorAttachmentOptimal, {}, vk::AccessFlagBits::eColorAttachmentWrite);
		Handle().pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
		                         vk::PipelineStageFlagBits::eColorAttachmentOutput, {}, {}, {}, barrier);
	}

	std::array<vk::RenderingAttachmentInfo, RENDER_COLOR_ATTACHMENTS_MAX> colors {};
	for (uint32_t i = 0; i < state.num_color_attachments; i++) {
		const auto& attachment = state.color_attachments[i];
		colors[i].imageView    = attachment.image_view;
		colors[i].imageLayout  = attachment.image_layout;
		colors[i].loadOp =
		    attachment.is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad;
		colors[i].storeOp                 = vk::AttachmentStoreOp::eStore;
		colors[i].clearValue.color.uint32 = attachment.clear_value;
	}

	const auto&                 depth_stencil = state.depth_stencil_attachment;
	vk::RenderingAttachmentInfo depth {};
	depth.imageView   = depth_stencil.image_view;
	depth.imageLayout = depth_stencil.image_layout;
	depth.loadOp =
	    depth_stencil.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad;
	depth.storeOp                       = vk::AttachmentStoreOp::eStore;
	depth.clearValue.depthStencil.depth = std::bit_cast<float>(depth_stencil.clear_value[0]);

	vk::RenderingAttachmentInfo stencil {};
	stencil.imageView   = depth_stencil.image_view;
	stencil.imageLayout = depth_stencil.image_layout;
	stencil.loadOp =
	    depth_stencil.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad;
	stencil.storeOp                         = vk::AttachmentStoreOp::eStore;
	stencil.clearValue.depthStencil.stencil = depth_stencil.clear_value[1];

	vk::RenderingInfo rendering {};
	rendering.renderArea.extent    = {state.width, state.height};
	rendering.layerCount           = state.num_layers;
	rendering.colorAttachmentCount = state.num_color_attachments;
	rendering.pColorAttachments    = colors.data();
	rendering.pDepthAttachment     = depth_stencil.has_depth ? &depth : nullptr;
	rendering.pStencilAttachment   = depth_stencil.has_stencil ? &stencil : nullptr;
	Handle().beginRendering(rendering);
	m_render_state = state;
	m_rendering    = true;
}

void CommandBuffer::EndRendering() const {
	if (!m_rendering) {
		return;
	}
	Handle().endRendering();
	if (m_render_state.guest_color) {
		StoreReducedColor(Handle(), m_render_state);
	}
	m_rendering    = false;
	m_render_state = {};
}

} // namespace Libs::Graphics
