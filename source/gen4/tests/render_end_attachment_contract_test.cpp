// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <unistd.h>
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/user_settings.h"
#include "input/controller.h"
#include "sdl_window.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/depth_attachment_sampling.h"
#include "video_core/renderer_vulkan/mobile_render_target.h"
#include "video_core/renderer_vulkan/render_end_attachment_barrier.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/image.h"
#ifdef __ANDROID__
#include "AndroidVulkanDriver.h"
#endif

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen render end attachment contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
} // namespace Core

namespace {
constexpr u32 Width = 32, Height = 32, Pixels = Width * Height;
constexpr u32 GuardBytes = 256, ImageBytes = Pixels * sizeof(u32);
constexpr u32 TotalBytes = GuardBytes + ImageBytes * 2 + GuardBytes;
constexpr u32 Canary = 0x3c5a7e19;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void CheckContract(bool enabled) {
    using A = vk::ImageAspectFlagBits;
    using L = vk::ImageLayout;
    using O = vk::AttachmentStoreOp;
    const auto depth = Vulkan::SharedDepthAttachmentSampling(A::eDepth, true, false, true, true);
    const auto stencil = Vulkan::SharedDepthAttachmentSampling(A::eStencil, true, true, false, true);
    const auto both = Vulkan::SharedDepthAttachmentSampling(A::eDepth | A::eStencil, true, false, false, true);
    const auto depth_only = Vulkan::SharedDepthAttachmentSampling(A::eDepth, false, false, false, true);
    Require(depth && depth->layout == L::eDepthReadOnlyStencilAttachmentOptimal &&
                depth->depth_store == O::eNone && depth->stencil_store == O::eStore &&
                (depth->access & vk::AccessFlagBits2::eDepthStencilAttachmentWrite),
            "A depth sample must preserve independent stencil writes");
    Require(stencil && stencil->layout == L::eDepthAttachmentStencilReadOnlyOptimal &&
                stencil->stencil_store == O::eNone && stencil->depth_store == O::eStore,
            "A stencil sample must preserve independent depth writes");
    Require(both && both->layout == L::eDepthStencilReadOnlyOptimal &&
                both->depth_store == O::eNone && both->stencil_store == O::eNone &&
                !(both->access & vk::AccessFlagBits2::eDepthStencilAttachmentWrite) &&
                depth_only && depth_only->layout == L::eDepthReadOnlyOptimal,
            "Read-only aspects and depth-only formats select the wrong layout or stores");
    Require(!Vulkan::SharedDepthAttachmentSampling(A::eDepth, true, true, false, true) &&
                !Vulkan::SharedDepthAttachmentSampling(A::eStencil, true, false, true, true) &&
                !Vulkan::SharedDepthAttachmentSampling(A::eStencil, false, false, false, true) &&
                !Vulkan::SharedDepthAttachmentSampling({}, true, false, false, true),
            "Same-aspect writes, clears and absent sampled aspects require separate handling");
    Require(!Vulkan::SharedDepthAttachmentSampling(A::eDepth, true, false, true, false) &&
                !Vulkan::SharedDepthAttachmentSampling(A::eStencil, true, true, false, false),
            "An implementation with overlapping aspect stores cannot share a writable companion");
    const auto read_only_depth = Vulkan::SharedDepthAttachmentSampling(A::eDepth, true, false, false, false);
    Require(read_only_depth && read_only_depth->depth_store == O::eNone &&
                read_only_depth->stencil_store == O::eNone,
            "A companion stencil store can modify sampled depth even when the draw writes neither aspect");

    const VideoCore::SubresourceRange target{.base = {0, 1}, .extent = {1, 1}};
    Require(Vulkan::DepthSubresourcesOverlap(target, {{0, 0}, {1, 2}}) &&
                Vulkan::DepthSubresourcesOverlap(target, {{0, 1}, {2, 1}}) &&
                !Vulkan::DepthSubresourcesOverlap(target, {{0, 0}, {1, 1}}) &&
                !Vulkan::DepthSubresourcesOverlap(target, {{1, 1}, {1, 1}}),
            "Partially overlapping sampled or storage views must disqualify sharing");
    AmdGpu::DepthControl control{};
    AmdGpu::StencilControl ops{};
    AmdGpu::StencilRefMask front{}, back{};
    control.stencil_enable = 1;
    ops.stencil_zfail_back = AmdGpu::StencilFunc::ReplaceTest;
    back.stencil_write_mask = 0xff;
    Require(!Vulkan::StencilCanWrite(control, ops, front, back), "Disabled back face writes stencil");
    control.backface_enable = 1;
    Require(Vulkan::StencilCanWrite(control, ops, front, back), "Enabled back face write was lost");
    back.stencil_write_mask = 0;
    Require(!Vulkan::StencilCanWrite(control, ops, front, back), "A zero stencil mask writes");

    Require(Vulkan::RenderEndAttachmentBarrierEnabled() == enabled,
            "render end selector did not default on with exact-zero rollback");
    for (bool color : {false, true}) {
        for (bool depth : {false, true}) {
            const auto barrier = Vulkan::GetRenderEndAttachmentBarrier(color, depth);
            Require(barrier.has_value() == (enabled && (color || depth)),
                    "barrier decision includes disabled or attachment-free rendering");
            if (!barrier) continue;
            const auto required_stages =
                (color ? vk::PipelineStageFlags2{vk::PipelineStageFlagBits2::eColorAttachmentOutput}
                       : vk::PipelineStageFlags2{}) |
                (depth ? vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                             vk::PipelineStageFlagBits2::eLateFragmentTests
                       : vk::PipelineStageFlags2{});
            const auto required_access =
                (color ? vk::AccessFlags2{vk::AccessFlagBits2::eColorAttachmentWrite}
                       : vk::AccessFlags2{}) |
                (depth ? vk::AccessFlags2{vk::AccessFlagBits2::eDepthStencilAttachmentWrite}
                       : vk::AccessFlags2{});
            Require(barrier->srcStageMask == required_stages &&
                        barrier->srcAccessMask == required_access,
                    "attachment stores are missing their color/early/late source scopes");
            Require(barrier->dstStageMask == vk::PipelineStageFlagBits2::eAllCommands &&
                        barrier->dstAccessMask ==
                            (vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite),
                    "later attachment loads/writes and other consumers are not covered");
        }
    }
    // Process configuration must stay fixed even if the environment changes.
    Require(setenv("LUMEN_RENDER_END_ATTACHMENT_BARRIER", enabled ? "0" : "1", 1) == 0,
            "failed to change test environment");
    Require(Vulkan::RenderEndAttachmentBarrierEnabled() == enabled,
            "render end selector was not latched for the process");
}

constexpr std::string_view VertexShader = R"(
#version 450
void main() {
    const vec2 p[3] = vec2[3](vec2(-1, -1), vec2(3, -1), vec2(-1, 3));
    gl_Position = vec4(p[gl_VertexIndex], 0.5, 1.0);
}
)";
constexpr std::string_view FragmentShader = R"(
#version 450
layout(push_constant) uniform Params { uint round; uint consumer; } params;
layout(location = 0) out vec4 color;
void main() {
    if (params.consumer == 0) {
        gl_FragDepth = ((uint(gl_FragCoord.x) + params.round) & 1u) == 0u ? 0.25 : 0.75;
        color = vec4(12u + params.round, 31u, 77u, 255u) / 255.0;
    } else {
        gl_FragDepth = 0.5;
        color = vec4(211u, 53u + params.round, 19u, 255u) / 255.0;
    }
}
)";

struct TestImage {
    VideoCore::UniqueImage image;
    vk::UniqueImageView view;
    vk::ImageAspectFlags aspect;
    vk::ImageLayout attachment_layout;

    TestImage(const Vulkan::Instance& instance, bool depth, u32 width = Width, u32 height = Height)
        : image{instance.GetDevice(), instance.GetAllocator()},
          aspect{depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor},
          attachment_layout{depth ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                  : vk::ImageLayout::eColorAttachmentOptimal} {
        const auto format = depth ? vk::Format::eD32Sfloat : vk::Format::eR8G8B8A8Unorm;
        image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D, .format = format, .extent = {width, height, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
                     (depth ? vk::ImageUsageFlagBits::eDepthStencilAttachment
                            : vk::ImageUsageFlagBits::eColorAttachment),
        });
        auto result = instance.GetDevice().createImageViewUnique(vk::ImageViewCreateInfo{
            .image = image, .viewType = vk::ImageViewType::e2D, .format = format,
            .subresourceRange = {aspect, 0, 1, 0, 1},
        });
        Require(result.result == vk::Result::eSuccess, "attachment view creation failed");
        view = std::move(result.value);
    }
};

enum class TestPass { DepthProducer, DepthConsumer, Color720p };

vk::UniquePipeline MakePipeline(vk::Device device, vk::PipelineLayout layout, TestPass pass) {
    const bool color_only = pass == TestPass::Color720p;
    constexpr std::string_view stripe_shader = R"(
#version 450
layout(location = 0) out vec4 color;
void main() { color = (uint(gl_FragCoord.x) & 1u) == 0u ? vec4(1,0,0,1) : vec4(0,1,0,1); }
)";
    const auto vs = Vulkan::Compile(VertexShader, vk::ShaderStageFlagBits::eVertex, device);
    const auto fs = Vulkan::Compile(color_only ? stripe_shader : FragmentShader, vk::ShaderStageFlagBits::eFragment, device);
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eVertex, .module = vs, .pName = "main"},
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment, .module = fs, .pName = "main"},
    };
    const vk::PipelineVertexInputStateCreateInfo vertex{};
    const vk::PipelineInputAssemblyStateCreateInfo assembly{
        .topology = vk::PrimitiveTopology::eTriangleList};
    Vulkan::Viewports viewports{{0, 0, color_only ? 1920.f : float(Width),
                                  color_only ? 1080.f : float(Height), 0, 1}};
    Vulkan::Scissors scissors{{{0, 0}, {color_only ? 960u : Width, color_only ? 1080u : Height}}};
    if (color_only) Vulkan::ScaleMobileViewportScissors(viewports, scissors, 1280.f / 1920.f);
    const vk::PipelineViewportStateCreateInfo viewport{
        .viewportCount = 1, .pViewports = viewports.data(), .scissorCount = 1, .pScissors = scissors.data()};
    const vk::PipelineRasterizationStateCreateInfo raster{.lineWidth = 1.0f};
    const vk::PipelineMultisampleStateCreateInfo samples{
        .rasterizationSamples = vk::SampleCountFlagBits::e1};
    const vk::PipelineDepthStencilStateCreateInfo depth{
        .depthTestEnable = !color_only, .depthWriteEnable = !color_only,
        .depthCompareOp = pass == TestPass::DepthConsumer ? vk::CompareOp::eLess : vk::CompareOp::eAlways};
    const vk::PipelineColorBlendAttachmentState blend_attachment{
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA};
    const vk::PipelineColorBlendStateCreateInfo blend{
        .attachmentCount = 1, .pAttachments = &blend_attachment};
    const vk::Format color_format = vk::Format::eR8G8B8A8Unorm;
    const vk::PipelineRenderingCreateInfo rendering{
        .colorAttachmentCount = 1, .pColorAttachmentFormats = &color_format,
        .depthAttachmentFormat = color_only ? vk::Format::eUndefined : vk::Format::eD32Sfloat};
    auto result = device.createGraphicsPipelineUnique({}, vk::GraphicsPipelineCreateInfo{
        .pNext = &rendering, .stageCount = static_cast<u32>(stages.size()), .pStages = stages.data(),
        .pVertexInputState = &vertex, .pInputAssemblyState = &assembly,
        .pViewportState = &viewport, .pRasterizationState = &raster,
        .pMultisampleState = &samples, .pDepthStencilState = &depth,
        .pColorBlendState = &blend, .layout = layout,
    });
    device.destroyShaderModule(vs);
    device.destroyShaderModule(fs);
    Require(result.result == vk::Result::eSuccess, "attachment pipeline creation failed");
    return std::move(result.value);
}

void CheckReducedColor(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler) {
    constexpr u32 width = 1920, height = 1080;
    constexpr auto format = vk::Format::eR8G8B8A8Unorm;
    TestImage native(instance, false, width, height);
    auto layout = instance.GetDevice().createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{});
    Require(layout.result == vk::Result::eSuccess, "720p test layout creation failed");
    const auto graphics = MakePipeline(instance.GetDevice(), *layout.value, TestPass::Color720p);
    // One full native row is enough to distinguish a rasterized 720p pattern
    // from a high-resolution draw or a cropped upper-left 720p viewport.
    VideoCore::Buffer row{instance, scheduler, VideoCore::MemoryUsage::Download, 0,
                          VideoCore::AllFlags, width * 4};
    const auto cmd = scheduler.CommandBuffer();
    vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined, .newLayout = native.attachment_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = native.image, .subresourceRange = {native.aspect, 0, 1, 0, 1}};
    cmd.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    Vulkan::RenderState guest{};
    guest.width = width;
    guest.height = height;
    guest.num_layers = guest.num_color_attachments = 1;
    auto& color = guest.color_attachments[0];
    color.image_view = *native.view;
    color.image_layout = native.attachment_layout;
    Require(!scheduler.TryScaleColorPass(guest, native.image, format), "native LOAD must keep guest pixels");
    auto first = guest;
    first.color_attachments[0].is_clear = true;
    first.color_attachments[0].clear_value[2] = std::bit_cast<u32>(1.f);
    Require(scheduler.TryScaleColorPass(first, native.image, format) &&
            first.width == 1280 && first.height == 720 && first.color_attachments[0].image_view != color.image_view,
            "guest clear must bind a distinct 1280x720 color attachment");
    scheduler.BeginRendering(first);
    auto second = guest;
    Require(scheduler.TryScaleColorPass(second, native.image, format), "LOAD must inherit active 720p producer");
    scheduler.BeginRendering(second);
    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *graphics);
    cmd.draw(3, 1, 0, 0);
    scheduler.EndRendering();
    Require(!scheduler.TryScaleColorPass(guest, native.image, format), "next LOAD must see native alias");
    barrier.srcAccessMask = vk::AccessFlagBits2::eMemoryWrite;
    barrier.dstStageMask = vk::PipelineStageFlagBits2::eCopy;
    barrier.dstAccessMask = vk::AccessFlagBits2::eTransferRead;
    barrier.oldLayout = native.attachment_layout;
    barrier.newLayout = vk::ImageLayout::eTransferSrcOptimal;
    cmd.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    const vk::BufferImageCopy copy{.imageSubresource = {native.aspect, 0, 0, 1},
                                   .imageOffset = {0, height / 2, 0}, .imageExtent = {width, 1, 1}};
    cmd.copyImageToBuffer(native.image, barrier.newLayout, row.Handle(), copy);
    scheduler.Finish();
    const auto* pixels = row.MapReadback();
    row.InvalidateReadback();
    for (u32 x = 0; x < width; x += 3) {
        // Avoid nearest-filter ties at the center of each 3:2 pair.
        Require(x < width / 2 ? pixels[4 * x] == 255 && pixels[4 * (x + 2) + 1] == 255
                              : pixels[4 * x + 2] == 255 && pixels[4 * (x + 2) + 2] == 255,
                "native alias must contain upscaled 720p stripes and preserve the scissored clear");
    }
    std::fprintf(stderr, "GEN4_MOBILE_COLOR native=1920x1080 raster=1280x720 readback=PASS\n");
}

void CheckGpu(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler) {
    TestImage color(instance, false), depth(instance, true);
    VideoCore::Buffer readback{instance, scheduler, VideoCore::MemoryUsage::Download, 0,
                              VideoCore::AllFlags, TotalBytes};
    const auto device = instance.GetDevice();
    const vk::PushConstantRange range{vk::ShaderStageFlagBits::eFragment, 0, 2 * sizeof(u32)};
    auto layout_result = device.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
        .pushConstantRangeCount = 1, .pPushConstantRanges = &range});
    Require(layout_result.result == vk::Result::eSuccess, "attachment pipeline layout failed");
    auto layout = std::move(layout_result.value);
    const auto producer = MakePipeline(device, *layout, TestPass::DepthProducer);
    const auto consumer = MakePipeline(device, *layout, TestPass::DepthConsumer);
    const auto attachment_stages = vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                                   vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits2::eLateFragmentTests;
    const auto attachment_access = vk::AccessFlagBits2::eColorAttachmentRead |
                                   vk::AccessFlagBits2::eColorAttachmentWrite |
                                   vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                   vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
    for (u32 round = 0; round < 9; ++round) {
        auto commands = scheduler.CommandBuffer();
        commands.fillBuffer(readback.Handle(), 0, TotalBytes, Canary);
        const vk::BufferMemoryBarrier2 prepare_readback{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .buffer = readback.Handle(), .offset = 0, .size = TotalBytes};
        std::array<vk::ImageMemoryBarrier2, 2> image_barriers;
        u32 index = 0;
        for (auto* image : {&color, &depth}) {
            image_barriers[index++] = vk::ImageMemoryBarrier2{
                .srcStageMask = round ? vk::PipelineStageFlagBits2::eCopy
                                      : vk::PipelineStageFlagBits2::eNone,
                .srcAccessMask = round ? vk::AccessFlagBits2::eTransferRead
                                       : vk::AccessFlagBits2::eNone,
                .dstStageMask = attachment_stages, .dstAccessMask = attachment_access,
                .oldLayout = round ? vk::ImageLayout::eTransferSrcOptimal : vk::ImageLayout::eUndefined,
                .newLayout = image->attachment_layout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image->image, .subresourceRange = {image->aspect, 0, 1, 0, 1},
            };
        }
        commands.pipelineBarrier2(vk::DependencyInfo{
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &prepare_readback,
            .imageMemoryBarrierCount = 2, .pImageMemoryBarriers = image_barriers.data()});
        Vulkan::RenderState state{};
        state.width = Width; state.height = Height; state.num_layers = 1;
        state.num_color_attachments = 1;
        state.color_attachments[0].image_view = *color.view;
        state.color_attachments[0].image_layout = color.attachment_layout;
        state.color_attachments[0].is_clear = true;
        auto& ds = state.depth_stencil_attachment;
        ds.image_view = *depth.view; ds.image_layout = depth.attachment_layout;
        ds.has_depth = true; ds.depth_clear = true;
        ds.clear_value[0] = std::bit_cast<u32>(1.0f);
        scheduler.BeginRendering(state);
        commands.bindPipeline(vk::PipelineBindPoint::eGraphics, *producer);
        const std::array<u32, 2> producer_params{round, 0};
        commands.pushConstants(*layout, vk::ShaderStageFlagBits::eFragment, 0,
                               sizeof(producer_params), producer_params.data());
        commands.draw(3, 1, 0, 0);

        // No manual barrier, layout change, CPU wait or host upload separates
        // the producer from the LOAD consumer. Exercise production render ends:
        // explicit end, automatic clear-to-load state change, and queue submit.
        if (round % 3 == 0) {
            scheduler.EndRendering();
            scheduler.EndRendering(); // Already inactive: no new end/barrier.
        } else if (round % 3 == 2) {
            scheduler.Flush(); // No wait: next pass uses a fresh command buffer.
        }
        state.color_attachments[0].is_clear = false;
        ds.depth_clear = false;
        scheduler.BeginRendering(state);
        commands = scheduler.CommandBuffer();
        commands.bindPipeline(vk::PipelineBindPoint::eGraphics, *consumer);
        const std::array<u32, 2> consumer_params{round, 1};
        commands.pushConstants(*layout, vk::ShaderStageFlagBits::eFragment, 0,
                               sizeof(consumer_params), consumer_params.data());
        commands.draw(3, 1, 0, 0);
        scheduler.EndRendering();

        for (auto& barrier : image_barriers) {
            barrier.srcStageMask = attachment_stages;
            barrier.srcAccessMask = attachment_access;
            barrier.dstStageMask = vk::PipelineStageFlagBits2::eCopy;
            barrier.dstAccessMask = vk::AccessFlagBits2::eTransferRead;
            barrier.oldLayout = barrier.newLayout;
            barrier.newLayout = vk::ImageLayout::eTransferSrcOptimal;
        }
        commands.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = 2, .pImageMemoryBarriers = image_barriers.data()});
        index = 0;
        for (auto* image : {&color, &depth}) {
            const vk::BufferImageCopy copy{
                .bufferOffset = GuardBytes + index++ * ImageBytes,
                .imageSubresource = {image->aspect, 0, 0, 1},
                .imageExtent = {Width, Height, 1}};
            commands.copyImageToBuffer(image->image, vk::ImageLayout::eTransferSrcOptimal,
                                       readback.Handle(), copy);
        }
        const vk::BufferMemoryBarrier2 host_barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
            .buffer = readback.Handle(), .offset = 0, .size = TotalBytes};
        commands.pipelineBarrier2(vk::DependencyInfo{
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &host_barrier});
        scheduler.Finish();
        const auto* bytes = readback.MapReadback();
        readback.InvalidateReadback();
        const auto* words = reinterpret_cast<const u32*>(bytes);
        for (u32 i = 0; i < GuardBytes / sizeof(u32); ++i) {
            Require(words[i] == Canary && words[(TotalBytes - GuardBytes) / sizeof(u32) + i] == Canary,
                    "attachment readback overwrote a guard");
        }
        for (u32 pixel = 0; pixel < Pixels; ++pixel) {
            const bool accepted = ((pixel % Width + round) & 1) != 0;
            const std::array<int, 4> expected = accepted ? std::array<int, 4>{211, int(53 + round), 19, 255}
                                                        : std::array<int, 4>{int(12 + round), 31, 77, 255};
            for (u32 channel = 0; channel < 4; ++channel) {
                Require(std::abs(int(bytes[GuardBytes + pixel * 4 + channel]) - expected[channel]) <= 1,
                        "STORE->LOAD lost color or the loaded depth test selected the wrong pixels");
            }
            const float actual_depth = std::bit_cast<float>(words[(GuardBytes + ImageBytes) / sizeof(u32) + pixel]);
            Require(actual_depth == (accepted ? 0.5f : 0.25f), "STORE->LOAD lost depth contents");
        }
    }
    std::fprintf(stderr,
                 "RENDER_END_ATTACHMENT_GPU rounds=9 pixels=1024 explicit_end=3 state_restart=3 "
                 "submit_restart=3 color_load=1 depth_load=1 guards=1 PASS\n");
}
} // namespace

int main(int argc, char** argv) {
    try {
        const std::string_view mode = argc == 2 ? argv[1] : "";
        const bool selector_off = mode == "--selector-off";
        const bool contract_only = selector_off || mode == "--contract-only";
        const auto path = std::filesystem::temp_directory_path() /
                          ("lumen-render-end-attachment-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("render-end-attachment-contract.log");
        UserSettings.Load();
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::info);
        CheckContract(!selector_off);
        if (!contract_only) {
#ifdef __ANDROID__
            Require(LumenAndroidConfigureVulkanDriver("PS4", "", "", {}, "system"),
                    "Android system Vulkan loader could not be configured");
#endif
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen attachment contract",
                                       "render-end-attachment-contract");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            CheckGpu(instance, scheduler);
            CheckReducedColor(instance, scheduler);
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        std::puts(selector_off ? "render end attachment selector OFF PASS"
                               : "render end attachment contract PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "render end attachment contract failed: %s\n", error.what());
        return 1;
    }
}
