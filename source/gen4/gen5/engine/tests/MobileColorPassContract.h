// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <cstring>

namespace Libs::Graphics::Tests {
template <typename Check>
void CheckReducedColorPass(Libs::Graphics::RenderContext& renderer, Check require) {
    using namespace Libs::Graphics;
    auto& graphics = renderer.GetGraphics();
    auto& scheduler = renderer.GetCommandScheduler();
    HW::Context registers {};
    HW::UserConfig config {};
    HW::Shader shaders {};
    scheduler.Begin(registers, config, shaders);
    auto& command = scheduler.Current();
    ImageInfo info {};
    info.pixel_format = vk::Format::eR8G8B8A8Unorm;
    info.extent = {1920, 1080, 1};
    info.bytes_per_block = 4;
    Image guest(graphics, scheduler, info);
    ImageViewInfo view {};
    view.format = info.pixel_format;
    view.usage = vk::ImageUsageFlagBits::eColorAttachment;
    RenderState native {};
    native.width = info.extent.width;
    native.height = info.extent.height;
    native.num_color_attachments = 1;
    native.color_attachments[0].image_view = guest.FindView(view);
    native.color_attachments[0].image_layout = vk::ImageLayout::eColorAttachmentOptimal;
    auto bind = [&] {
        guest.Transit(vk::ImageLayout::eColorAttachmentOptimal,
                      vk::AccessFlagBits2::eColorAttachmentRead |
                      vk::AccessFlagBits2::eColorAttachmentWrite, {}, command.Handle());
    };
    vk::BufferImageCopy probe {};
    probe.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    probe.imageExtent = {2, 1, 1};
    constexpr std::array<uint32_t, 2> sentinels {0xff010203, 0xffa1b2c3};
    StreamBuffer upload(graphics, scheduler, MemoryUsage::Upload, 4096);
    const auto [input, input_offset] = upload.Map(8, 4);
    std::memcpy(input, sentinels.data(), 8);
    upload.Commit();
    probe.bufferOffset = input_offset;
    guest.Upload(std::span {&probe, 1}, upload.Handle(), input_offset, 8);
    bind();
    auto loaded = native;
    command.UseReducedColorTarget(loaded, guest, view, std::nullopt);
    require(!loaded.reduced_color && loaded.width == 1920, "preserve arbitrary guest LOAD");
    command.BeginRendering(loaded);
    command.EndRendering();
    StreamBuffer download(graphics, scheduler, MemoryUsage::Download, 4096);
    const auto [before, before_offset] = download.Map(8, 4);
    download.Commit();
    probe.bufferOffset = before_offset;
    guest.Download(std::span {&probe, 1}, download.Handle(), before_offset, 8);

    bind();
    auto reduced = native;
    const std::array<uint32_t, 4> blue {0, 0, 0x3f800000, 0x3f800000};
    command.UseReducedColorTarget(reduced, guest, view, blue);
    require(reduced.width == 1280 && reduced.height == 720 &&
            reduced.reduced_color != guest.backing.image, "separate 720p raster target");
    command.BeginRendering(reduced);
    auto continued = native;
    command.UseReducedColorTarget(continued, guest, view, std::nullopt);
    require(continued == reduced, "continue the active reduced color pass");
    command.BeginRendering(continued);
    command.EndRendering();
    const auto [after, after_offset] = download.Map(8, 4);
    download.Commit();
    probe.bufferOffset = after_offset;
    probe.imageOffset = {1918, 1079, 0};
    guest.Download(std::span {&probe, 1}, download.Handle(), after_offset, 8);
    scheduler.Finish();
    download.Invalidate(before_offset, 8);
    download.Invalidate(after_offset, 8);
    require(std::memcmp(before, sentinels.data(), 8) == 0, "native LOAD preserves adjacent pixels");
    const std::array<uint32_t, 2> expected {0xffff0000, 0xffff0000};
    require(std::memcmp(after, expected.data(), 8) == 0, "720p pass reaches last guest texel");
}
} // namespace Libs::Graphics::Tests
