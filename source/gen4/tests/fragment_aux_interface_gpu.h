// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cmath>
#include <memory>
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/user_settings.h"
#include "input/controller.h"
#include "sdl_window.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen fragment auxiliary interface contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
} // namespace Core

namespace FragmentAuxGpu {
inline void Check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

inline std::array<float, 4> Attribute(u32 location) {
    switch (location) {
    case 7: return {0.125f, 0.25f, 0.5f, 1.0f};
    case 12: return {0.75f, 0.625f, 0.875f, 1.0f};
    case 3: return {0.375f, 0.5f, 0.25f, 1.0f};
    default: throw std::runtime_error("GPU producer requested an unexpected location");
    }
}

// The producer declares only locations actually consumed by this permutation.
// In particular it never invents Location5 to satisfy an over-declared TCS.
inline std::vector<u32> Producer(const Shader::RuntimeInfo& runtime, u32 mask, bool quad) {
    Sirit::Module module{0x00010500};
    module.AddCapability(spv::Capability::Shader);
    module.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
    const auto void_type = module.TypeVoid();
    const auto f32_type = module.TypeFloat(32);
    const auto u32_type = module.TypeInt(32, false);
    const auto vec4_type = module.TypeVector(f32_type, 4);
    const auto constant = [&](const std::array<float, 4>& values) {
        return module.ConstantComposite(vec4_type,
            module.Constant(f32_type, values[0]), module.Constant(f32_type, values[1]),
            module.Constant(f32_type, values[2]), module.Constant(f32_type, values[3]));
    };
    const auto vertex = module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Input, u32_type), spv::StorageClass::Input);
    module.Decorate(vertex, spv::Decoration::BuiltIn, spv::BuiltIn::VertexIndex);
    const auto position = module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Output, vec4_type), spv::StorageClass::Output);
    module.Decorate(position, spv::Decoration::BuiltIn, spv::BuiltIn::Position);
    const std::array<std::array<float, 4>, 4> rectangle{{
        {-0.8f, -0.8f, 0, 1}, {0.8f, -0.8f, 0, 1},
        {-0.8f, 0.8f, 0, 1}, {0.8f, 0.8f, 0, 1}}};
    const std::array<u32, 4> order = quad ? std::array<u32, 4>{2, 0, 1, 3}
                                          : std::array<u32, 4>{0, 1, 2, 3};
    std::array<Sirit::Id, 4> positions;
    for (u32 index = 0; index < 4; ++index) positions[index] = constant(rectangle[order[index]]);
    const auto array = module.TypeArray(vec4_type, module.Constant(u32_type, 4u));
    const auto data = module.AddGlobalVariable(module.TypePointer(spv::StorageClass::Private, array),
        spv::StorageClass::Private, module.ConstantComposite(array, positions));
    std::vector<Sirit::Id> interfaces{vertex, position, data};
    std::vector<std::pair<Sirit::Id, Sirit::Id>> outputs;
    for (u32 slot = 0; slot < runtime.fs_info.num_inputs; ++slot) {
        const auto& input = runtime.fs_info.inputs[slot];
        if (!(mask & (1u << slot)) || input.IsDefault()) continue;
        const auto output = module.AddGlobalVariable(
            module.TypePointer(spv::StorageClass::Output, vec4_type), spv::StorageClass::Output);
        module.Decorate(output, spv::Decoration::Location, input.param_index);
        interfaces.push_back(output);
        outputs.emplace_back(output, constant(Attribute(input.param_index)));
    }
    const auto main = module.OpFunction(void_type, spv::FunctionControlMask::MaskNone,
                                         module.TypeFunction(void_type));
    module.AddLabel();
    const auto index = module.OpLoad(u32_type, vertex);
    module.OpStore(position, module.OpLoad(vec4_type, module.OpAccessChain(
        module.TypePointer(spv::StorageClass::Private, vec4_type), data, index)));
    for (const auto& [output, value] : outputs) module.OpStore(output, value);
    module.OpReturn(); module.OpFunctionEnd();
    module.AddEntryPoint(spv::ExecutionModel::Vertex, main, "main", interfaces);
    return module.Assemble();
}

inline void Render(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                   const Shader::RuntimeInfo& runtime, u32 mask, bool quad,
                   const std::vector<u32>& fs, const std::vector<u32>& tcs,
                   const std::vector<u32>& tes) {
    constexpr u32 Width = 32, Bytes = Width * Width * 4;
    const auto device = instance.GetDevice();
    VideoCore::ImageInfo info{};
    info.type = AmdGpu::ImageType::Color2D; info.resources = {1, 1};
    info.size = {Width, Width, 1}; info.pitch = Width; info.num_bits = 32;
    info.pixel_format = vk::Format::eR8G8B8A8Unorm; info.UpdateSize();
    VideoCore::BlitHelper blit{instance, scheduler};
    Common::SlotVector<VideoCore::ImageView> views;
    VideoCore::Image color{instance, scheduler, blit, views, info};
    VideoCore::Buffer readback{instance, scheduler, VideoCore::MemoryUsage::Download, 0,
                               VideoCore::AllFlags, Bytes};
    auto view_result = device.createImageViewUnique(vk::ImageViewCreateInfo{
        .image = color.GetImage(), .viewType = vk::ImageViewType::e2D,
        .format = info.pixel_format,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
    Check(view_result.result == vk::Result::eSuccess, "Color image view failed");
    auto view = std::move(view_result.value);
    auto layout_result = device.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{});
    Check(layout_result.result == vk::Result::eSuccess, "Interface pipeline layout failed");
    auto layout = std::move(layout_result.value);
    const auto vs = Producer(runtime, mask, quad);
    std::array<vk::ShaderModule, 4> modules{
        Vulkan::CompileSPV(vs, device), Vulkan::CompileSPV(tcs, device),
        Vulkan::CompileSPV(tes, device), Vulkan::CompileSPV(fs, device)};
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = modules[0], .pName = "main"},
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eTessellationControl, .module = modules[1], .pName = "main"},
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eTessellationEvaluation, .module = modules[2], .pName = "main"},
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment, .module = modules[3], .pName = "main"}};
    const vk::PipelineVertexInputStateCreateInfo vertex{};
    const vk::PipelineInputAssemblyStateCreateInfo assembly{
        .topology = vk::PrimitiveTopology::ePatchList};
    const vk::PipelineTessellationStateCreateInfo tessellation{.patchControlPoints = quad ? 4u : 3u};
    const vk::Viewport viewport{0, 0, Width, Width, 0, 1};
    const vk::Rect2D scissor{{0, 0}, {Width, Width}};
    const vk::PipelineViewportStateCreateInfo viewport_state{
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor};
    const vk::PipelineRasterizationStateCreateInfo raster{.lineWidth = 1};
    const vk::PipelineMultisampleStateCreateInfo samples{.rasterizationSamples = vk::SampleCountFlagBits::e1};
    const vk::PipelineColorBlendAttachmentState attachment{.colorWriteMask =
        vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
        vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA};
    const vk::PipelineColorBlendStateCreateInfo blend{
        .attachmentCount = 1, .pAttachments = &attachment};
    const vk::PipelineRenderingCreateInfo rendering{
        .colorAttachmentCount = 1, .pColorAttachmentFormats = &info.pixel_format};
    auto pipeline_result = device.createGraphicsPipelineUnique({}, vk::GraphicsPipelineCreateInfo{
        .pNext = &rendering, .stageCount = u32(stages.size()), .pStages = stages.data(),
        .pVertexInputState = &vertex, .pInputAssemblyState = &assembly,
        .pTessellationState = &tessellation, .pViewportState = &viewport_state,
        .pRasterizationState = &raster, .pMultisampleState = &samples,
        .pColorBlendState = &blend, .layout = *layout});
    for (const auto module : modules) device.destroyShaderModule(module);
    Check(pipeline_result.result == vk::Result::eSuccess, "Valid VS→auxTCS→TES→fullFS pipeline failed");
    auto pipeline = std::move(pipeline_result.value);
    struct Drain { Vulkan::Scheduler& scheduler; ~Drain() { scheduler.Finish(); } } drain{scheduler};
    color.Transit(vk::ImageLayout::eColorAttachmentOptimal,
                  vk::AccessFlagBits2::eColorAttachmentWrite, {});
    const vk::RenderingAttachmentInfo target{
        .imageView = *view, .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = {.color = vk::ClearColorValue{std::array<float, 4>{0.75f, 0.25f, 0.5f, 1}}}};
    auto commands = scheduler.CommandBuffer();
    commands.beginRendering(vk::RenderingInfo{
        .renderArea = scissor, .layerCount = 1, .colorAttachmentCount = 1,
        .pColorAttachments = &target});
    commands.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);
    commands.draw(quad ? 4 : 3, 1, 0, 0);
    commands.endRendering();
    const vk::BufferImageCopy copy{
        .bufferRowLength = Width, .bufferImageHeight = Width,
        .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .imageExtent = {Width, Width, 1}};
    color.Download(std::span{&copy, 1}, readback.Handle(), 0, Bytes);
    const vk::BufferMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        .buffer = readback.Handle(), .offset = 0, .size = Bytes};
    commands.pipelineBarrier2(vk::DependencyInfo{.bufferMemoryBarrierCount = 1,
                                               .pBufferMemoryBarriers = &barrier});
    scheduler.Finish();
    const auto* pixels = readback.MapReadback(); readback.InvalidateReadback();
    std::array<float, 4> expected{0, 0, 0, 1};
    u32 component{};
    for (u32 slot = 0; slot < runtime.fs_info.num_inputs; ++slot)
        if (mask & (1u << slot))
            expected[component++] = Attribute(runtime.fs_info.inputs[slot].param_index)[slot % 4];
    for (u32 y = 8; y < 24; ++y) for (u32 x = 8; x < 24; ++x)
        for (u32 c = 0; c < 4; ++c)
            Check(std::abs(int(pixels[(y * Width + x) * 4 + c]) -
                           int(std::lround(expected[c] * 255))) <= 1,
                  "Auxiliary tessellation lost a genuinely consumed fragment value");
    Check(std::abs(int(pixels[0]) - 191) <= 1,
          "Auxiliary patch changed pixels outside its geometry");
    std::fprintf(stderr, "FRAGMENT_AUX_GPU PASS topology=%s mask=%#x interior_pixels=256 "
        "producer_locations=exact consumed_values=preserved\n", quad ? "quad" : "rect", mask);
}

template<class MakeFragment, class MakeAux>
void Run(const Shader::RuntimeInfo& runtime, std::span<const u32> masks,
         MakeFragment fragment, MakeAux auxiliary) {
    const auto path = std::filesystem::temp_directory_path() /
        ("lumen-fragment-aux-gpu-" + std::to_string(getpid()));
    Common::FS::InitializeUserPaths(path);
    EmulatorState::SetInstance(std::make_shared<EmulatorState>());
    EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
    Core::PthreadWaitContractTest::InitializeBootMetadata();
    Common::Log::Setup("fragment-aux-interface.log"); UserSettings.Load();
    {
        Input::GameControllers controllers;
        Frontend::WindowSDL window(320, 240, &controllers, "Lumen fragment auxiliary interface",
                                   "fragment-aux-interface");
        Vulkan::Instance instance(window, -1, false, false);
        Vulkan::Scheduler scheduler(instance);
        for (const auto mask : masks) for (const bool quad : {false, true}) {
            const auto tcs = auxiliary(quad ? Shader::Backend::SPIRV::AuxShaderType::QuadListTCS
                                           : Shader::Backend::SPIRV::AuxShaderType::RectListTCS,
                                       runtime, mask);
            const auto tes = auxiliary(Shader::Backend::SPIRV::AuxShaderType::PassthroughTES,
                                       runtime, mask);
            Render(instance, scheduler, runtime, mask, quad, fragment(runtime, mask), tcs, tes);
        }
    }
    Common::Log::Shutdown(); UserSettingsImpl::SetInstance(nullptr);
    std::filesystem::remove_all(path);
}
} // namespace FragmentAuxGpu
