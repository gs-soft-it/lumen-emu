// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Included by the validated lane GPU harness after its common helpers.
namespace BufferAddTidGpu {
constexpr u32 Width = 8;
constexpr u32 InputWords = 1024;
constexpr u32 ResultBytes = Invocations * 3 * sizeof(u32);
struct Case { const char* name; bool swizzle; bool indexed; u32 stride; bool add_tid; };
constexpr std::array Cases{
    Case{"linear", false, true, 16, true}, Case{"swizzle", true, true, 16, true},
    Case{"no-index", false, false, 16, true}, Case{"zero-stride", false, true, 0, true},
    Case{"no-addtid", true, true, 16, false}};

u32 ExpectedAddress(const Case& test, u32 lane) {
    const u32 index = (test.indexed ? 3 : 0) + (test.add_tid ? lane & 63 : 0);
    // Scalar64 is outside the swizzle; vector4 + instruction8 are inside.
    const u32 bytes = 64 + (test.swizzle
        ? ((index / 16) * test.stride + 12) * 16 + (index % 16) * 4
        : index * test.stride + 12);
    return bytes / sizeof(u32);
}
u32 Pattern(u32 index) { return 0xa718320bu ^ (index * 0x00123457u); }

u32 EvaluateAddress(IR::Value value, u32 lane) {
    value = value.Resolve();
    if (value.IsImmediate()) return value.U32();
    const auto* inst = value.Inst();
    const auto arg = [&](u32 index) { return EvaluateAddress(inst->Arg(index), lane); };
    using enum IR::Opcode;
    switch (inst->GetOpcode()) {
    case LaneId: return lane;
    case IAdd32: return arg(0) + arg(1);
    case IMul32: return arg(0) * arg(1);
    case UDiv32: Require(arg(1) != 0, "IR address division by zero"); return arg(0) / arg(1);
    case UMod32: Require(arg(1) != 0, "IR address modulo by zero"); return arg(0) % arg(1);
    case ShiftRightLogical32: Require(arg(1) < 32, "IR address shift out of range"); return arg(0) >> arg(1);
    case BitwiseAnd32: return arg(0) & arg(1);
    default: throw std::runtime_error("Unsupported production address opcode in GPU safety preflight");
    }
}

std::vector<u32> Module(const Case& test, bool fragment, const Vulkan::Instance& instance) {
    Common::ObjectPool<IR::Inst> pool{64};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    Shader::Info info{};
    info.stage = fragment ? Shader::Stage::Fragment : Shader::Stage::Compute;
    info.l_stage = fragment ? Shader::LogicalStage::Fragment : Shader::LogicalStage::Compute;
    info.flattened_ud_buf.resize(16);
    info.buffers.push_back(Shader::BufferResource{.used_types = IR::Type::U32});
    info.buffers.push_back(Shader::BufferResource{.used_types = IR::Type::U32, .is_written = true});
    const IR::U32 local = [&] {
        if (!fragment) return ir.GetAttributeU32(IR::Attribute::LocalInvocationId, 0);
        const IR::U32 x{ir.ConvertFToU(32, ir.GetAttribute(IR::Attribute::FragCoord, 0))};
        const IR::U32 y{ir.ConvertFToU(32, ir.GetAttribute(IR::Attribute::FragCoord, 1))};
        return IR::U32{ir.IAdd(x, ir.IMul(y, ir.Imm32(Width)))};
    }();
    const auto coordinates = ir.CompositeConstruct(ir.Imm32(3u), ir.Imm32(4u), ir.Imm32(64u));
    block.AppendNewInst(IR::Opcode::LoadBufferU32, {ir.Imm32(0u), coordinates});
    auto& load = block.back();
    const IR::U32 loaded{IR::Value{&load}};
    IR::BufferInstInfo flags{};
    flags.index_enable.Assign(test.indexed);
    flags.voffset_enable.Assign(true);
    flags.inst_offset.Assign(8);
    load.SetFlags(flags);
    AmdGpu::Buffer sharp{};
    sharp.stride = test.stride;
    sharp.add_tid_enable = test.add_tid;
    sharp.swizzle_enable = test.swizzle;
    sharp.index_stride = 1; // sixteen records
    sharp.element_size = 1; // four bytes
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010500;
    profile.subgroup_size = instance.SubgroupSize();
    const auto host_stage = fragment ? vk::ShaderStageFlagBits::eFragment : vk::ShaderStageFlagBits::eCompute;
    profile.supports_subgroup_lane = instance.IsSubgroupLaneSupported(host_stage);
    profile.max_ubo_size = 16384;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    IR::IREmitter patch{block, IR::Block::InstructionList::s_iterator_to(load)};
    const auto address = Shader::Optimization::CalculateBufferAddress(
        patch, load, info, sharp, test.stride, profile);
    for (u32 lane = 0; lane < 64; ++lane) {
        const u32 actual = EvaluateAddress(address, lane);
        Require(actual < InputWords && actual == ExpectedAddress(test, lane),
                "Refusing GPU execution: production address IR failed range/oracle preflight");
    }
    load.SetArg(1, address);
    const auto lane = ir.LaneId();
    ir.StoreBufferU32(1, ir.Imm32(1u), local, loaded, {});
    ir.StoreBufferU32(1, ir.Imm32(1u), ir.IAdd(local, ir.Imm32(Invocations)), lane, {});
    ir.StoreBufferU32(1, ir.Imm32(1u), ir.IAdd(local, ir.Imm32(2 * Invocations)), address, {});
    if (fragment) {
        info.mrt_mask = 1;
        for (u32 component = 0; component < 4; ++component)
            ir.SetAttribute(IR::Attribute::RenderTarget0, ir.Imm32(1.0f), component);
    }
    IR::Program program{info};
    program.blocks.push_back(&block);
    program.post_order_blocks.push_back(&block);
    program.syntax_list.push_back({.data = {.block = &block}, .type = IR::AbstractSyntaxNode::Type::Block});
    program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(info.stage);
    if (fragment) runtime.fs_info.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;
    else runtime.cs_info.workgroup_size = {Invocations, 1, 1};
    Shader::Optimization::CollectShaderInfoPass(program, profile);
    Shader::Backend::Bindings bindings{};
    return Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

std::vector<u32> Vertex() {
    Sirit::Module module{0x00010500};
    module.AddCapability(spv::Capability::Shader);
    module.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
    const auto void_type = module.TypeVoid(), f32 = module.TypeFloat(32), u32_type = module.TypeInt(32, false);
    const auto vec4 = module.TypeVector(f32, 4);
    const auto vertex = module.AddGlobalVariable(module.TypePointer(spv::StorageClass::Input, u32_type), spv::StorageClass::Input);
    module.Decorate(vertex, spv::Decoration::BuiltIn, spv::BuiltIn::VertexIndex);
    const auto position = module.AddGlobalVariable(module.TypePointer(spv::StorageClass::Output, vec4), spv::StorageClass::Output);
    module.Decorate(position, spv::Decoration::BuiltIn, spv::BuiltIn::Position);
    const std::array<std::array<float, 4>, 3> corners{{{-1, -1, 0, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}}};
    std::array<Sirit::Id, 3> positions;
    for (u32 i = 0; i < 3; ++i) positions[i] = module.ConstantComposite(vec4,
        module.Constant(f32, corners[i][0]), module.Constant(f32, corners[i][1]),
        module.Constant(f32, 0.0f), module.Constant(f32, 1.0f));
    const auto array = module.TypeArray(vec4, module.Constant(u32_type, 3u));
    const auto data = module.AddGlobalVariable(module.TypePointer(spv::StorageClass::Private, array),
        spv::StorageClass::Private, module.ConstantComposite(array, positions));
    const auto main = module.OpFunction(void_type, spv::FunctionControlMask::MaskNone, module.TypeFunction(void_type));
    module.AddLabel();
    module.OpStore(position, module.OpLoad(vec4, module.OpAccessChain(
        module.TypePointer(spv::StorageClass::Private, vec4), data, module.OpLoad(u32_type, vertex))));
    module.OpReturn(); module.OpFunctionEnd();
    const std::array interfaces{vertex, position, data};
    module.AddEntryPoint(spv::ExecutionModel::Vertex, main, "main", interfaces);
    return module.Assemble();
}

void Check(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler, const Case& test,
           bool fragment, std::span<const u32> words, std::span<const u32> vertex) {
    const auto device = instance.GetDevice();
    const auto stage = fragment ? vk::ShaderStageFlagBits::eFragment : vk::ShaderStageFlagBits::eCompute;
    const auto pipeline_stage = fragment ? vk::PipelineStageFlagBits2::eFragmentShader : vk::PipelineStageFlagBits2::eComputeShader;
    const auto bind_point = fragment ? vk::PipelineBindPoint::eGraphics : vk::PipelineBindPoint::eCompute;
    const u32 guard = Common::AlignUp(u64{256}, instance.StorageMinAlignment());
    const u32 size = 2 * guard + ResultBytes;
    VideoCore::StreamBuffer input{instance, scheduler, VideoCore::MemoryUsage::Upload, 1_MB};
    VideoCore::Buffer output{instance, scheduler, VideoCore::MemoryUsage::DeviceLocal, 0, VideoCore::AllFlags, size};
    VideoCore::Buffer readback{instance, scheduler, VideoCore::MemoryUsage::Download, 0, VideoCore::AllFlags, size};
    const std::array bindings{
        vk::DescriptorSetLayoutBinding{.binding = 0, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = stage},
        vk::DescriptorSetLayoutBinding{.binding = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = stage}};
    auto descriptor_result = device.createDescriptorSetLayoutUnique({.bindingCount = 2, .pBindings = bindings.data()});
    Require(descriptor_result.result == vk::Result::eSuccess, "ADD_TID descriptor layout failed");
    auto descriptor_layout = std::move(descriptor_result.value);
    const auto raw_layout = *descriptor_layout;
    auto layout_result = device.createPipelineLayoutUnique({.setLayoutCount = 1, .pSetLayouts = &raw_layout});
    Require(layout_result.result == vk::Result::eSuccess, "ADD_TID pipeline layout failed");
    auto layout = std::move(layout_result.value);
    const auto shader = Vulkan::CompileSPV(words, device);
    vk::UniquePipeline pipeline;
    std::unique_ptr<VideoCore::BlitHelper> blit;
    Common::SlotVector<VideoCore::ImageView> views;
    std::unique_ptr<VideoCore::Image> color;
    vk::UniqueImageView view;
    const vk::Rect2D area{{0, 0}, {Width, Width}};
    if (fragment) {
        VideoCore::ImageInfo info{};
        info.type = AmdGpu::ImageType::Color2D; info.resources = {1, 1};
        info.size = {Width, Width, 1}; info.pitch = Width; info.num_bits = 32;
        info.pixel_format = vk::Format::eR8G8B8A8Unorm; info.UpdateSize();
        blit = std::make_unique<VideoCore::BlitHelper>(instance, scheduler);
        color = std::make_unique<VideoCore::Image>(instance, scheduler, *blit, views, info);
        auto view_result = device.createImageViewUnique(vk::ImageViewCreateInfo{.image = color->GetImage(),
            .viewType = vk::ImageViewType::e2D, .format = info.pixel_format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
        Require(view_result.result == vk::Result::eSuccess, "ADD_TID color view failed");
        view = std::move(view_result.value);
        const auto vs = Vulkan::CompileSPV(vertex, device);
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = vs, .pName = "main"},
            vk::PipelineShaderStageCreateInfo{.stage = stage, .module = shader, .pName = "main"}};
        const vk::PipelineVertexInputStateCreateInfo vertex_input{};
        const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
        const vk::Viewport viewport{0, 0, Width, Width, 0, 1};
        const vk::PipelineViewportStateCreateInfo viewport_state{.viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &area};
        const vk::PipelineRasterizationStateCreateInfo raster{.lineWidth = 1};
        const vk::PipelineMultisampleStateCreateInfo samples{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        const vk::PipelineColorBlendAttachmentState attachment{.colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA};
        const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 1, .pAttachments = &attachment};
        const vk::PipelineRenderingCreateInfo rendering{.colorAttachmentCount = 1, .pColorAttachmentFormats = &info.pixel_format};
        auto result = device.createGraphicsPipelineUnique({}, vk::GraphicsPipelineCreateInfo{
            .pNext = &rendering, .stageCount = 2, .pStages = stages.data(), .pVertexInputState = &vertex_input,
            .pInputAssemblyState = &assembly, .pViewportState = &viewport_state, .pRasterizationState = &raster,
            .pMultisampleState = &samples, .pColorBlendState = &blend, .layout = *layout});
        device.destroyShaderModule(vs);
        Require(result.result == vk::Result::eSuccess, "ADD_TID graphics pipeline failed");
        pipeline = std::move(result.value);
    } else {
        auto result = device.createComputePipelineUnique({}, vk::ComputePipelineCreateInfo{
            .stage = {.stage = stage, .module = shader, .pName = "main"}, .layout = *layout});
        Require(result.result == vk::Result::eSuccess, "ADD_TID compute pipeline failed");
        pipeline = std::move(result.value);
    }
    device.destroyShaderModule(shader);
    const vk::DescriptorPoolSize pool_size{vk::DescriptorType::eStorageBuffer, 2};
    auto pool_result = device.createDescriptorPoolUnique({.maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size});
    Require(pool_result.result == vk::Result::eSuccess, "ADD_TID descriptor pool failed");
    auto pool = std::move(pool_result.value);
    auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &raw_layout});
    Require(sets.result == vk::Result::eSuccess, "ADD_TID descriptor allocation failed");
    const auto descriptor = sets.value.front();
    std::array<u32, InputWords> pattern;
    for (u32 i = 0; i < InputWords; ++i) pattern[i] = Pattern(i);
    const auto input_offset = input.Copy(pattern.data(), sizeof(pattern), instance.StorageMinAlignment());
    const std::array infos{vk::DescriptorBufferInfo{input.Handle(), input_offset, sizeof(pattern)}, vk::DescriptorBufferInfo{output.Handle(), guard, ResultBytes}};
    std::array<vk::WriteDescriptorSet, 2> writes;
    for (u32 i = 0; i < 2; ++i) writes[i] = {.dstSet = descriptor, .dstBinding = i, .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &infos[i]};
    device.updateDescriptorSets(writes, {});
    auto commands = scheduler.CommandBuffer();
    output.Fill(0, size, Canary);
    Barrier(scheduler, input, vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostWrite, pipeline_stage, vk::AccessFlagBits2::eShaderRead);
    Barrier(scheduler, output, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite, pipeline_stage, vk::AccessFlagBits2::eShaderWrite);
    if (fragment) {
        color->Transit(vk::ImageLayout::eColorAttachmentOptimal, vk::AccessFlagBits2::eColorAttachmentWrite, {});
        const vk::RenderingAttachmentInfo target{.imageView = *view, .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore};
        commands.beginRendering(vk::RenderingInfo{.renderArea = area, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &target});
    }
    commands.bindPipeline(bind_point, *pipeline);
    commands.bindDescriptorSets(bind_point, *layout, 0, descriptor, {});
    if (fragment) { commands.draw(3, 1, 0, 0); commands.endRendering(); }
    else commands.dispatch(1, 1, 1);
    Barrier(scheduler, output, pipeline_stage | vk::PipelineStageFlagBits2::eTransfer,
            vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    commands.copyBuffer(output.Handle(), readback.Handle(), vk::BufferCopy{0, 0, size});
    Barrier(scheduler, readback, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
            vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead);
    scheduler.Finish();
    const auto* data = reinterpret_cast<const u32*>(readback.MapReadback()); readback.InvalidateReadback();
    for (u32 i = 0; i < size / sizeof(u32); ++i)
        if (i < guard / sizeof(u32) || i >= (guard + ResultBytes) / sizeof(u32))
            Require(data[i] == Canary, "ADD_TID modified output guard");
    data += guard / sizeof(u32);
    for (u32 local = 0; local < Invocations; ++local) {
        const auto lane = data[Invocations + local];
        Require(lane < instance.SubgroupSize(), "ADD_TID did not export a valid observed lane");
        const auto address = ExpectedAddress(test, lane);
        if (data[local] != Pattern(address) || data[2 * Invocations + local] != address) {
            std::fprintf(stderr, "ADD_TID stage=%s case=%s local=%u lane=%u actual=%u expected=%u\n",
                fragment ? "fragment" : "compute", test.name, local, lane, data[2 * Invocations + local], address);
            Require(false, "ADD_TID GPU address/data disagree with CPU oracle");
        }
    }
    std::printf("ADD_TID GPU stage=%s case=%s PASS outputs=64 data=oracle address=oracle observed_lane=1 guards=2\n",
                fragment ? "fragment" : "compute", test.name);
    std::fflush(stdout);
}

void Run(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
         const std::filesystem::path& output, const std::filesystem::path& validator,
         bool execute) {
    const auto vertex = Vertex();
    Preflight(vertex, output / "addtid-fullscreen-vs.spv", validator);
    for (bool fragment : {false, true}) {
        const auto stage = fragment ? vk::ShaderStageFlagBits::eFragment : vk::ShaderStageFlagBits::eCompute;
        Require(instance.IsSubgroupLaneSupported(stage), "Host does not support ADD_TID lane builtin in requested stage");
        for (const auto& test : Cases) {
            for (u32 lane = 0; lane < 64; ++lane)
                Require(ExpectedAddress(test, lane) < InputWords, "Fixture address exceeds allocated input");
            const auto words = Module(test, fragment, instance);
            Preflight(words, output / (std::string{"addtid-"} + (fragment ? "fs-" : "cs-") + test.name + ".spv"), validator);
            if (execute) Check(instance, scheduler, test, fragment, words, vertex);
            else std::printf("ADD_TID CPU preflight stage=%s case=%s PASS lanes=64 IR_bounds=valid IR_oracle=equal SPIRV=valid GPU_dispatches=0\n",
                             fragment ? "fragment" : "compute", test.name);
        }
    }
}
} // namespace BufferAddTidGpu
