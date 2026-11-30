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
#include <unistd.h>
#include "shader_recompiler/backend/spirv/emit_spirv_quad_rect.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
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

std::vector<u32> Fragment() {
    Sirit::Module m{0x00010500};
    m.AddCapability(spv::Capability::Shader);
    m.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
    const auto f32 = m.TypeFloat(32), v4 = m.TypeVector(f32, 4), v = m.TypeVoid();
    const auto out = m.AddGlobalVariable(m.TypePointer(spv::StorageClass::Output, v4),
                                        spv::StorageClass::Output);
    m.Decorate(out, spv::Decoration::Location, 0);
    const auto color = m.ConstantComposite(v4, m.Constant(f32, 0.125f), m.Constant(f32, 0.25f),
                                          m.Constant(f32, 0.5f), m.Constant(f32, 1.f));
    const auto main = m.OpFunction(v, spv::FunctionControlMask::MaskNone, m.TypeFunction(v));
    m.AddLabel(); m.OpStore(out, color); m.OpReturn(); m.OpFunctionEnd();
    m.AddEntryPoint(spv::ExecutionModel::Fragment, main, "main", std::array{out});
    m.AddExecutionMode(main, spv::ExecutionMode::OriginUpperLeft);
    return m.Assemble();
}

// Observe real driver calls, including the deleters used by production RAII.
// The fixture never replaces a result or simulates a Vulkan object.
struct ModuleCalls {
    struct Record { VkShaderModule handle; bool auxiliary; bool alive; bool tracked; };
    PFN_vkCreateShaderModule create = VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateShaderModule;
    PFN_vkDestroyShaderModule destroy = VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyShaderModule;
    std::vector<Record> records;
    std::vector<std::vector<u32>> validated;
    int collecting{}; // 0 = unrelated fixture resource, 1 = borrowed guest, 2 = auxiliary
    bool unexpected_words{};
    bool duplicate_destroy{};
    static inline ModuleCalls* current{};
    ModuleCalls() {
        current = this;
        VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateShaderModule = Create;
        VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyShaderModule = Destroy;
    }
    ~ModuleCalls() {
        VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateShaderModule = create;
        VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyShaderModule = destroy;
        current = nullptr;
    }
    static VKAPI_ATTR VkResult VKAPI_CALL Create(VkDevice device,
        const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* allocator,
        VkShaderModule* module) {
        auto& self = *current;
        if (self.collecting) {
            const std::span words{info->pCode, info->codeSize / sizeof(u32)};
            bool found{};
            for (const auto& valid : self.validated)
                found |= std::ranges::equal(words, valid);
            self.unexpected_words |= !found;
            // All expected modules were validated before installing this hook.
            if (!found) return VK_ERROR_UNKNOWN;
        }
        const auto result = self.create(device, info, allocator, module);
        if (result == VK_SUCCESS)
            self.records.push_back({*module, self.collecting == 2, true, self.collecting != 0});
        return result;
    }
    static VKAPI_ATTR void VKAPI_CALL Destroy(VkDevice device, VkShaderModule module,
                                             const VkAllocationCallbacks* allocator) {
        auto& self = *current;
        for (auto it = self.records.rbegin(); it != self.records.rend(); ++it) {
            if (it->handle != module) continue;
            self.duplicate_destroy |= !it->alive;
            it->alive = false;
            break;
        }
        self.destroy(device, module, allocator);
    }
    u32 Count(bool auxiliary, bool alive) const {
        return std::ranges::count_if(records, [&](const Record& record) {
            return record.tracked && record.auxiliary == auxiliary && record.alive == alive;
        });
    }
    void Cleanup(vk::Device device) {
        // In the RED run only, free leaked auxiliary modules after pipeline/GPU retirement.
        for (const auto& record : records)
            if (record.tracked && record.alive) device.destroyShaderModule(record.handle);
    }
};

void Render(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
            const Vulkan::GraphicsPipeline& pipeline, bool quad) {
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
    struct Drain { Vulkan::Scheduler& scheduler; ~Drain() { scheduler.Finish(); } } drain{scheduler};
    color.Transit(vk::ImageLayout::eColorAttachmentOptimal,
                  vk::AccessFlagBits2::eColorAttachmentWrite, {});
    const vk::Rect2D scissor{{0, 0}, {Width, Width}};
    const vk::RenderingAttachmentInfo target{
        .imageView = *view, .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = {.color = vk::ClearColorValue{std::array<float, 4>{0.75f, 0.25f, 0.5f, 1}}}};
    const auto cmd = scheduler.CommandBuffer();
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
    if (instance.IsVertexInputDynamicState()) cmd.setVertexInputEXT({}, {});
    cmd.draw(quad ? 4 : 3, 1, 0, 0); cmd.endRendering();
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
    constexpr std::array expected{32, 64, 128, 255};
    for (u32 y = 8; y < 24; ++y) for (u32 x = 8; x < 24; ++x)
        for (u32 c = 0; c < 4; ++c)
            Require(std::abs(int(pixels[(y * Width + x) * 4 + c]) - expected[c]) <= 1,
                    "Pipeline stopped rendering after auxiliary module destruction");
    Require(std::abs(int(pixels[0]) - 191) <= 1, "Patch changed pixels outside geometry");
}

bool Run(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
         const std::filesystem::path& output, const std::filesystem::path& validator) {
    using SPV = Shader::Backend::SPIRV::AuxShaderType;
    Shader::Profile profile{};
    std::array<Shader::RuntimeInfo, Vulkan::MaxShaderStages> runtime{};
    const auto fs_stage = u32(Shader::LogicalStage::Fragment), vs_stage = u32(Shader::LogicalStage::Vertex);
    runtime[fs_stage].Initialize(Shader::Stage::Fragment);
    runtime[vs_stage].Initialize(Shader::Stage::Vertex);
    const auto fs = Fragment();
    const auto tes = Shader::Backend::SPIRV::EmitAuxilaryTessShader(SPV::PassthroughTES, runtime[fs_stage].fs_info, 0);
    std::array<std::vector<u32>, 2> vs, tcs;
    Validate(fs, output / "fragment.spv", validator); Validate(tes, output / "tes.spv", validator);
    for (u32 q = 0; q < 2; ++q) {
        vs[q] = FragmentAuxGpu::Producer(runtime[fs_stage], 0, q != 0);
        tcs[q] = Shader::Backend::SPIRV::EmitAuxilaryTessShader(q ? SPV::QuadListTCS : SPV::RectListTCS,
                                                             runtime[fs_stage].fs_info, 0);
        Validate(vs[q], output / (q ? "quad-vs.spv" : "rect-vs.spv"), validator);
        Validate(tcs[q], output / (q ? "quad-tcs.spv" : "rect-tcs.spv"), validator);
    }
    const auto device = instance.GetDevice();
    Vulkan::DescriptorHeap descriptors; // No shader resources; Commit is never called.
    ModuleCalls calls;
    calls.validated = {fs, tes, vs[0], vs[1], tcs[0], tcs[1]};
    bool passed = true;
    try {
        for (u32 q = 0; q < 2; ++q) {
            Vulkan::Program vertex, fragment;
            vertex.info.stage = Shader::Stage::Vertex; vertex.info.l_stage = Shader::LogicalStage::Vertex;
            fragment.info.stage = Shader::Stage::Fragment; fragment.info.l_stage = Shader::LogicalStage::Fragment;
            calls.collecting = 1;
            vertex.AddPermut(Vulkan::CompileSPV(vs[q], device), {});
            fragment.AddPermut(Vulkan::CompileSPV(fs, device), {});
            calls.collecting = 0;
            std::array<vk::ShaderModule, Vulkan::MaxShaderStages> modules{};
            modules[vs_stage] = vertex.modules[0].module; modules[fs_stage] = fragment.modules[0].module;
            std::array<const Shader::Info*, Vulkan::MaxShaderStages> infos{};
            infos[vs_stage] = &vertex.info; infos[fs_stage] = &fragment.info;
            Vulkan::GraphicsPipelineKey key{};
            key.prim_type = q ? AmdGpu::PrimitiveType::QuadList : AmdGpu::PrimitiveType::RectList;
            key.polygon_mode = AmdGpu::PolygonMode::Fill; key.clip_space = AmdGpu::ClipSpace::ZeroToW;
            key.depth_clip_enable = true; key.num_samples = key.depth_samples = 1;
            key.num_color_attachments = 1; key.color_buffers[0].data_format = AmdGpu::DataFormat::Format8_8_8_8;
            key.color_buffers[0].num_format = AmdGpu::NumberFormat::Unorm;
            key.logic_op = AmdGpu::ColorControl::LogicOp::Copy;
            key.write_masks[0] = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                  vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
            Vulkan::GraphicsPipeline::SerializationSupport serialized;
            for (bool preloading : {false, true}) {
                const u32 before_aux = calls.Count(true, true) + calls.Count(true, false);
                const u32 before_destroyed = calls.Count(true, false);
                const u32 before_guest_live = calls.Count(false, true);
                calls.collecting = 2;
                {
                    Vulkan::GraphicsPipeline pipeline{instance, scheduler, descriptors, profile, key,
                        {}, infos, runtime, std::nullopt, modules, serialized, preloading};
                    calls.collecting = 0;
                    const u32 made = calls.Count(true, true) + calls.Count(true, false) - before_aux;
                    const u32 destroyed = calls.Count(true, false) - before_destroyed;
                    Require(made == 2 && !calls.unexpected_words, "Constructor did not compile validated auxiliary pair");
                    Require(calls.Count(false, true) == before_guest_live && !calls.duplicate_destroy,
                            "GraphicsPipeline destroyed a borrowed guest module");
                    const bool balanced = destroyed == made;
                    passed &= balanced;
                    Render(instance, scheduler, pipeline, q != 0);
                    std::fprintf(stderr, "AUX_MODULE_%s topology=%s preloading=%u created=%u destroyed_at_constructor_return=%u borrowed_guest_alive=%u render_pixels=256\n",
                        balanced ? "PASS" : "FAIL", q ? "quad" : "rect", preloading, made, destroyed, before_guest_live);
                }
                Require(calls.Count(false, true) == before_guest_live, "Pipeline destructor destroyed cached guest module");
            }
            // The same valid TCS/TES may instead be supplied by the guest shader cache.
            // That path must borrow all four modules and create/destroy no auxiliary pair.
            Vulkan::Program hull, evaluation;
            hull.info.stage = Shader::Stage::Hull;
            hull.info.l_stage = Shader::LogicalStage::TessellationControl;
            evaluation.info.stage = Shader::Stage::Vertex;
            evaluation.info.l_stage = Shader::LogicalStage::TessellationEval;
            calls.collecting = 1;
            hull.AddPermut(Vulkan::CompileSPV(tcs[q], device), {});
            evaluation.AddPermut(Vulkan::CompileSPV(tes, device), {});
            calls.collecting = 0;
            const u32 tc_stage = u32(Shader::LogicalStage::TessellationControl);
            const u32 te_stage = u32(Shader::LogicalStage::TessellationEval);
            modules[tc_stage] = hull.modules[0].module; modules[te_stage] = evaluation.modules[0].module;
            infos[tc_stage] = &hull.info; infos[te_stage] = &evaluation.info;
            const u32 before_aux = calls.Count(true, true) + calls.Count(true, false);
            const u32 before_aux_destroyed = calls.Count(true, false);
            calls.collecting = 2;
            {
                Vulkan::GraphicsPipeline pipeline{instance, scheduler, descriptors, profile, key,
                    {}, infos, runtime, std::nullopt, modules, serialized, false};
                calls.collecting = 0;
                Require(calls.Count(true, true) + calls.Count(true, false) == before_aux &&
                            calls.Count(true, false) == before_aux_destroyed &&
                            calls.Count(false, true) == 4,
                        "Guest tessellation modules were adopted as auxiliary ownership");
                Render(instance, scheduler, pipeline, q != 0);
            }
            Require(calls.Count(false, true) == 4, "Pipeline destruction released a guest tessellation module");
            std::fprintf(stderr, "GUEST_TESS_MODULE_PASS topology=%s auxiliary_created=0 auxiliary_destroyed=0 borrowed_guest_alive=4 render_pixels=256\n",
                         q ? "quad" : "rect");
            device.destroyShaderModule(hull.modules[0].module);
            device.destroyShaderModule(evaluation.modules[0].module);
            // This fixture owns the Program entries, just as the cache owns their modules.
            device.destroyShaderModule(vertex.modules[0].module);
            device.destroyShaderModule(fragment.modules[0].module);
        }
        scheduler.Finish();
        calls.Cleanup(device);
        Require(!calls.duplicate_destroy && calls.Count(true, true) == 0 && calls.Count(false, true) == 0,
                "Module cleanup leaked or double-destroyed an object");
    } catch (...) {
        scheduler.Finish(); calls.Cleanup(device); throw;
    }
    return passed;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 1) { std::puts("Auxiliary module GPU contract SKIP: require --spirv-val and --output-dir"); return 77; }
    try {
        std::filesystem::path validator, output;
        for (int i = 1; i < argc; ++i) {
            const std::string_view option{argv[i]};
            Require(i + 1 < argc, "Expected option value");
            if (option == "--spirv-val") validator = argv[++i];
            else if (option == "--output-dir") output = argv[++i];
            else Require(false, "Unknown option");
        }
        Require(!validator.empty() && !output.empty(), "Require validator and output directory");
        std::filesystem::create_directories(output);
        const auto path = std::filesystem::temp_directory_path() / ("lumen-aux-lifetime-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("aux-lifetime.log"); UserSettings.Load();
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::warn);
        int result{};
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen auxiliary module lifetime", "aux-lifetime");
            Vulkan::Instance instance(window, -1, false, false);
            if (!instance.IsTessellationSupported()) {
                std::puts("Auxiliary module GPU contract SKIP: host tessellation unsupported"); result = 77;
            } else {
                Vulkan::Scheduler scheduler(instance);
                result = Run(instance, scheduler, output, validator) ? 0 : 1;
            }
        }
        Common::Log::Shutdown(); UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        return result;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Auxiliary module contract FAIL: %s\n", error.what()); return 1;
    }
}
