// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>
#include <sys/wait.h>
#include <sys/mman.h>
#include <unistd.h>
#include "shader_recompiler/backend/spirv/emit_spirv_quad_rect.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "video_core/buffer_cache/vertex_buffer_bind_path.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "fragment_aux_interface_gpu.h"

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void Validate(const std::vector<u32>& words, const std::filesystem::path& path,
              const std::filesystem::path& validator) {
    std::ofstream stream(path, std::ios::binary);
    stream.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(u32));
    stream.close();
    Require(bool(stream), "Cannot write shader evidence");
    const auto child = fork();
    Require(child >= 0, "Cannot start spirv-val");
    if (!child) {
        execl(validator.c_str(), validator.c_str(), "--target-env", "vulkan1.3", path.c_str(),
              static_cast<char*>(nullptr));
        _exit(127);
    }
    int status{}; pid_t result;
    do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
    Require(result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "Refusing pipeline creation for invalid SPIR-V");
}


std::vector<u32> Module(bool vertex, bool color_input) {
    Sirit::Module m{0x00010500};
    m.AddCapability(spv::Capability::Shader);
    m.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
    const auto f32 = m.TypeFloat(32), v4 = m.TypeVector(f32, 4), v = m.TypeVoid();
    auto variable = [&](spv::StorageClass storage, u32 location) {
        const auto result = m.AddGlobalVariable(m.TypePointer(storage, v4), storage);
        m.Decorate(result, spv::Decoration::Location, location); return result;
    };
    std::vector<Sirit::Id> interfaces;
    Sirit::Id position, input, output;
    if (vertex) {
        input = variable(spv::StorageClass::Input, 0); interfaces.push_back(input);
        position = m.AddGlobalVariable(m.TypePointer(spv::StorageClass::Output, v4), spv::StorageClass::Output);
        m.Decorate(position, spv::Decoration::BuiltIn, spv::BuiltIn::Position); interfaces.push_back(position);
    }
    const auto color = vertex && !color_input ? Sirit::Id{} : variable(spv::StorageClass::Input, vertex ? 2 : 0);
    if (color.value) interfaces.push_back(color);
    output = variable(spv::StorageClass::Output, 0); interfaces.push_back(output);
    const auto fixed_color = m.ConstantComposite(v4, m.Constant(f32, .75f), m.Constant(f32, .5f),
                                                 m.Constant(f32, .25f), m.Constant(f32, 1.f));
    const auto main = m.OpFunction(v, spv::FunctionControlMask::MaskNone, m.TypeFunction(v));
    m.AddLabel();
    if (vertex) m.OpStore(position, m.OpLoad(v4, input));
    m.OpStore(output, color.value ? m.OpLoad(v4, color) : fixed_color);
    m.OpReturn(); m.OpFunctionEnd();
    m.AddEntryPoint(vertex ? spv::ExecutionModel::Vertex : spv::ExecutionModel::Fragment,
                    main, "main", interfaces);
    if (!vertex) m.AddExecutionMode(main, spv::ExecutionMode::OriginUpperLeft);
    return m.Assemble();
}

struct LiveBacking {
    void* allocation = MAP_FAILED;
    static constexpr u64 Bytes = 4096;
    LiveBacking() {
        allocation = mmap(reinterpret_cast<void*>(0x50000000), Bytes, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANON, -1, 0);
        Require(allocation != MAP_FAILED, "Cannot allocate valid live vertex backing");
        if (reinterpret_cast<u64>(allocation) + Bytes > (1ULL << 40)) {
            munmap(allocation, Bytes); allocation = MAP_FAILED;
            throw std::runtime_error("Host did not provide live backing representable by40-bit descriptor");
        }
        constexpr std::array<std::array<float, 4>, 3> positions{{
            {-.8f, -.8f, 0, 1}, {.8f, -.8f, 0, 1}, {0, .8f, 0, 1}}};
        constexpr std::array<std::array<float, 4>, 3> colors{{
            {.125f, .25f, .5f, 1}, {.125f, .25f, .5f, 1}, {.125f, .25f, .5f, 1}}};
        std::memcpy(allocation, positions.data(), sizeof(positions));
        std::memcpy(static_cast<char*>(allocation) + 256, colors.data(), sizeof(colors));
    }
    ~LiveBacking() { if (allocation != MAP_FAILED) munmap(allocation, Bytes); }
    u64 Address(bool color) const { return reinterpret_cast<u64>(allocation) + (color ? 256 : 0); }
};

bool Preflight(const Vulkan::GraphicsPipeline& pipeline, const LiveBacking& live, bool color,
               Vulkan::VertexInputs<vk::VertexInputAttributeDescription2EXT>& attributes,
               Vulkan::VertexInputs<vk::VertexInputBindingDescription2EXT>& bindings,
               Vulkan::VertexInputs<AmdGpu::Buffer>& buffers) {
    Vulkan::VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    pipeline.GetVertexInputs(attributes, bindings, divisors, buffers, 1, 1);
    const u32 expected = color ? 2 : 1;
    if (attributes.size() != expected || bindings.size() != expected || buffers.size() != expected) {
        std::fprintf(stderr, "VERTEX_BIND_RED expected=%u actual_attributes=%zu actual_buffers=%zu gpu_submissions=0\n",
                     expected, attributes.size(), buffers.size());
        return false;
    }
    for (u32 i = 0; i < expected; ++i) {
        const auto semantic = i ? 2u : 0u;
        if (attributes[i].location != semantic || attributes[i].binding != i || bindings[i].binding != i ||
            buffers[i].base_address != live.Address(i != 0) || buffers[i].GetSize() != 48 ||
            buffers[i].GetStride() != 16 || attributes[i].offset != 0) {
            std::fprintf(stderr, "VERTEX_BIND_RED slot=%u location=%u binding=%u bytes=%u gpu_submissions=0\n",
                         i, attributes[i].location, attributes[i].binding, buffers[i].GetSize());
            return false;
        }
    }
    return true;
}
void Render(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
            const Vulkan::GraphicsPipeline& pipeline,
            const Vulkan::VertexInputs<vk::VertexInputAttributeDescription2EXT>& attributes,
            const Vulkan::VertexInputs<vk::VertexInputBindingDescription2EXT>& bindings,
            const Vulkan::VertexInputs<AmdGpu::Buffer>& guest_buffers, bool color_input) {
    constexpr u32 Width = 32, Bytes = Width * Width * 4;
    const auto device = instance.GetDevice();
    VideoCore::ImageInfo image_info{};
    image_info.type = AmdGpu::ImageType::Color2D; image_info.resources = {1, 1};
    image_info.size = {Width, Width, 1}; image_info.pitch = Width; image_info.num_bits = 32;
    image_info.pixel_format = vk::Format::eR8G8B8A8Unorm; image_info.UpdateSize();
    VideoCore::BlitHelper blit{instance, scheduler};
    Common::SlotVector<VideoCore::ImageView> views;
    VideoCore::Image color{instance, scheduler, blit, views, image_info};
    VideoCore::Buffer readback{instance, scheduler, VideoCore::MemoryUsage::Download, 0,
                               VideoCore::AllFlags, Bytes};
    auto view_result = device.createImageViewUnique(vk::ImageViewCreateInfo{
        .image = color.GetImage(), .viewType = vk::ImageViewType::e2D,
        .format = image_info.pixel_format,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
    Require(view_result.result == vk::Result::eSuccess, "Image view failed");
    auto view = std::move(view_result.value);
    VideoCore::StreamBuffer upload{instance, scheduler, VideoCore::MemoryUsage::Upload, 128_KB};
    struct Drain { Vulkan::Scheduler& scheduler; ~Drain() { scheduler.Finish(); } } drain{scheduler};
    color.Transit(vk::ImageLayout::eColorAttachmentOptimal,
                  vk::AccessFlagBits2::eColorAttachmentWrite, {});
    const vk::Rect2D scissor{{0, 0}, {Width, Width}};
    const vk::RenderingAttachmentInfo target{
        .imageView = *view, .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = {.color = vk::ClearColorValue{std::array<float, 4>{0.75f, 0.25f, 0.5f, 1}}}};
    std::vector<vk::Buffer> buffers;
    std::vector<vk::DeviceSize> offsets, sizes, strides;
    for (const auto& guest : guest_buffers) {
        offsets.push_back(upload.Copy(reinterpret_cast<const void*>(guest.base_address), guest.GetSize(), 16));
        buffers.push_back(upload.Handle());
        sizes.push_back(guest.GetSize());
        strides.push_back(guest.GetStride());
    }
    const auto cmd = scheduler.CommandBuffer();
    const vk::BufferMemoryBarrier2 upload_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eHost, .srcAccessMask = vk::AccessFlagBits2::eHostWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eVertexInput, .dstAccessMask = vk::AccessFlagBits2::eVertexAttributeRead,
        .buffer = upload.Handle(), .offset = 0, .size = upload.SizeBytes()};
    cmd.pipelineBarrier2(vk::DependencyInfo{.bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &upload_barrier});
    cmd.beginRendering(vk::RenderingInfo{.renderArea = scissor, .layerCount = 1,
                                        .colorAttachmentCount = 1, .pColorAttachments = &target});
    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline.Handle());
    cmd.setViewportWithCount(vk::Viewport{0, 0, Width, Width, 0, 1});
    cmd.setScissorWithCount(scissor);
    constexpr float blend_constants[4]{}; cmd.setBlendConstants(blend_constants);
    cmd.setDepthTestEnable(false); cmd.setDepthWriteEnable(false);
    cmd.setDepthCompareOp(vk::CompareOp::eAlways); cmd.setDepthBiasEnable(false);
    cmd.setDepthBias(0, 0, 0); cmd.setStencilTestEnable(false);
    const auto faces = vk::StencilFaceFlagBits::eFrontAndBack;
    cmd.setStencilReference(faces, 0); cmd.setStencilCompareMask(faces, ~0u);
    cmd.setStencilWriteMask(faces, ~0u);
    cmd.setStencilOp(faces, vk::StencilOp::eKeep, vk::StencilOp::eKeep,
                     vk::StencilOp::eKeep, vk::CompareOp::eAlways);
    cmd.setCullMode(vk::CullModeFlagBits::eNone); cmd.setFrontFace(vk::FrontFace::eCounterClockwise);
    cmd.setRasterizerDiscardEnable(false); cmd.setLineWidth(1); cmd.setPrimitiveRestartEnable(false);
    if (instance.IsDepthBoundsSupported()) {
        cmd.setDepthBoundsTestEnable(false); cmd.setDepthBounds(0, 1);
    }
    if (instance.IsDynamicColorWriteMaskSupported())
        cmd.setColorWriteMaskEXT(0, vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                  vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA);
    if (instance.IsVertexInputDynamicState()) cmd.setVertexInputEXT(bindings, attributes);
    const auto bind_path = VideoCore::SelectVertexBufferBindPath(instance.IsVertexInputDynamicState());
    std::fprintf(stderr, "VERTEX_BIND_PATH dynamic_vertex_input=%u core=%u count=%zu\n",
                 instance.IsVertexInputDynamicState(), bind_path == VideoCore::VertexBufferBindPath::Core,
                 buffers.size());
    if (bind_path == VideoCore::VertexBufferBindPath::Core) {
        cmd.bindVertexBuffers(0, buffers, offsets);
    } else {
        cmd.bindVertexBuffers2(0, buffers, offsets, sizes, strides);
    }
    cmd.draw(3, 1, 0, 0); cmd.endRendering();
    const vk::BufferImageCopy copy{.bufferRowLength = Width, .bufferImageHeight = Width,
        .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .imageExtent = {Width, Width, 1}};
    color.Download(std::span{&copy, 1}, readback.Handle(), 0, Bytes);
    const vk::BufferMemoryBarrier2 barrier{.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost, .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        .buffer = readback.Handle(), .offset = 0, .size = Bytes};
    cmd.pipelineBarrier2(vk::DependencyInfo{.bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &barrier});
    scheduler.Finish();
    const auto* pixels = readback.MapReadback(); readback.InvalidateReadback();
    const auto expected = color_input ? std::array{32, 64, 128, 255} : std::array{191, 128, 64, 255};
    for (u32 y = 14; y < 18; ++y) for (u32 x = 14; x < 18; ++x)
        for (u32 c = 0; c < 4; ++c)
            Require(std::abs(int(pixels[(y * Width + x) * 4 + c]) - expected[c]) <= 1,
                    "Vertex semantic-to-dense-binding mapping changed position/color");
    Require(std::abs(int(pixels[0]) - 191) <= 1, "Patch changed pixels outside geometry");
}

bool Run(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
         const std::filesystem::path& output, const std::filesystem::path& validator,
         bool binder_only) {
    const auto fs_words = Module(false, true);
    const std::array vs_words{Module(true, true), Module(true, false)};
    Validate(fs_words, output / "fragment.spv", validator);
    Validate(vs_words[0], output / "vertex-pos-color.spv", validator);
    Validate(vs_words[1], output / "vertex-pos-fixed.spv", validator);
    LiveBacking live;
    std::array<AmdGpu::Buffer, 3> descriptors{};
    for (auto& descriptor : descriptors) {
        descriptor.stride = 16; descriptor.num_records = 3;
        descriptor.data_format = u32(AmdGpu::DataFormat::Format32_32_32_32);
        descriptor.num_format = u32(AmdGpu::NumberFormat::Float);
        descriptor.dst_sel_x = 4; descriptor.dst_sel_y = 5;
        descriptor.dst_sel_z = 6; descriptor.dst_sel_w = 7;
    }
    descriptors[0].base_address = live.Address(false); descriptors[2].base_address = live.Address(true);
    descriptors[1].base_address = 1; descriptors[1].num_records = 0x08000000;
    Require(descriptors[1].GetSize() >= 1_GB, "Dead descriptor is not a large invalid range");
    std::array<u32, 16> user_data{};
    std::memcpy(user_data.data(), descriptors.data(), sizeof(descriptors));
    Shader::Gcn::FetchShaderData fetch;
    for (u32 i = 0; i < descriptors.size(); ++i) fetch.attributes.push_back({
        .semantic = u8(i), .dest_vgpr = u8(i * 4), .num_elements = 4,
        .sgpr_base = Shader::IR::NumScalarRegs, .dword_offset = u8(i * 4)});
    Vulkan::Program vertex, fragment;
    vertex.info.stage = Shader::Stage::Vertex; vertex.info.l_stage = Shader::LogicalStage::Vertex;
    vertex.info.user_data = user_data;
    fragment.info.stage = Shader::Stage::Fragment; fragment.info.l_stage = Shader::LogicalStage::Fragment;
    const auto device = instance.GetDevice();
    for (u32 i = 0; i < 2; ++i) {
        Shader::StageSpecialization spec{}; spec.vertex_input_mask = i ? 1 : 5;
        spec.fetch_shader_data = fetch;
        vertex.AddPermut(Vulkan::CompileSPV(vs_words[i], device), std::move(spec));
    }
    fragment.AddPermut(Vulkan::CompileSPV(fs_words, device), {});
    struct ModuleOwner {
        vk::Device device; Vulkan::Program& vertex; Vulkan::Program& fragment;
        ~ModuleOwner() {
            for (const auto& module : vertex.modules) device.destroyShaderModule(module.module);
            for (const auto& module : fragment.modules) device.destroyShaderModule(module.module);
        }
    } owner{device, vertex, fragment};
    const u32 vs = u32(Shader::LogicalStage::Vertex), fs = u32(Shader::LogicalStage::Fragment);
    std::array<Shader::RuntimeInfo, Vulkan::MaxShaderStages> runtime{};
    runtime[vs].Initialize(Shader::Stage::Vertex); runtime[fs].Initialize(Shader::Stage::Fragment);
    std::array<const Shader::Info*, Vulkan::MaxShaderStages> infos{};
    infos[vs] = &vertex.info; infos[fs] = &fragment.info;
    std::array<vk::ShaderModule, Vulkan::MaxShaderStages> modules{};
    modules[fs] = fragment.modules[0].module;
    Shader::Profile profile{}; Vulkan::DescriptorHeap heap;
    Vulkan::GraphicsPipelineKey key{};
    key.prim_type = AmdGpu::PrimitiveType::TriangleList; key.polygon_mode = AmdGpu::PolygonMode::Fill;
    key.clip_space = AmdGpu::ClipSpace::ZeroToW; key.depth_clip_enable = true;
    key.num_samples = key.depth_samples = 1; key.num_color_attachments = 1;
    key.color_buffers[0].data_format = AmdGpu::DataFormat::Format8_8_8_8;
    key.color_buffers[0].num_format = AmdGpu::NumberFormat::Unorm;
    key.logic_op = AmdGpu::ColorControl::LogicOp::Copy;
    key.write_masks[0] = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                         vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
    std::array<Vulkan::GraphicsPipeline::SerializationSupport, 2> serialization;
    // Alternate the selected Program variant, then reuse the same modules/layout metadata.
    for (bool warm : {false, true}) for (u32 variant : {0u, 1u, 0u}) {
        auto& selected = vertex.modules[variant];
        modules[vs] = selected.module;
        vertex.info.active_vertex_input_mask = selected.spec.vertex_input_mask;
        Vulkan::GraphicsPipeline pipeline{instance, scheduler, heap, profile, key, {}, infos,
            runtime, selected.spec.fetch_shader_data, modules, serialization[variant], warm};
        // Shared Info can change with later permutations; this pipeline must use its snapshot.
        vertex.info.active_vertex_input_mask = variant ? 5 : 1;
        vertex.info.loads.Set(Shader::IR::Attribute::Param0 + 1, 0);
        Vulkan::VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
        Vulkan::VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
        Vulkan::VertexInputs<AmdGpu::Buffer> buffers;
        if (!Preflight(pipeline, live, variant == 0, attributes, bindings, buffers)) return false;
        if (!binder_only) Render(instance, scheduler, pipeline, attributes, bindings, buffers, variant == 0);
        std::fprintf(stderr, "VERTEX_INPUT_HOST_PASS warm=%u variant=%u mask=%x bindings=%zu dead_semantic_1_absent=1 info_poisoned=1 gpu=%u\n",
                     warm, variant, selected.spec.vertex_input_mask, bindings.size(), !binder_only);
    }
    return true;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 1) { std::puts("Vertex input GPU contract SKIP: require --spirv-val and --output-dir"); return 77; }
    try {
        std::filesystem::path validator, output; bool binder_only{};
        for (int i = 1; i < argc; ++i) {
            const std::string_view option{argv[i]};
            if (option == "--bind-only") { binder_only = true; continue; }
            Require(i + 1 < argc, "Expected option value");
            if (option == "--spirv-val") validator = argv[++i];
            else if (option == "--output-dir") output = argv[++i];
            else Require(false, "Unknown option");
        }
        Require(!validator.empty() && !output.empty(), "Require validator and output directory");
        std::filesystem::create_directories(output);
        const auto path = std::filesystem::temp_directory_path() / ("lumen-vertex-input-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("vertex-input.log"); UserSettings.Load();
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::warn);
        bool passed;
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen vertex input contract", "vertex-input");
            Vulkan::Instance instance(window, -1, false, false); Vulkan::Scheduler scheduler(instance);
            passed = Run(instance, scheduler, output, validator, binder_only);
        }
        Common::Log::Shutdown(); UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path); return passed ? 0 : 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Vertex input GPU contract FAIL: %s\n", error.what()); return 1;
    }
}
