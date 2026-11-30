// SPDX-License-Identifier: GPL-2.0-only
// Lumen's private bridge accepts disjoint channel writes to the same color
// subresource. The native pass must never attach that subresource twice.
static void CheckAliasedColorTargets(VkDevice device, VkQueue queue, VkCommandBuffer command,
                                     VkBuffer readback, VkDeviceMemory readbackMemory) {
    constexpr uint32_t width = 8;
    const VkFormat format = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = format;
    imageInfo.extent = {width, 1, 1};
    imageInfo.mipLevels = imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImage image{};
    OK(vkCreateImage(device, &imageInfo, nullptr, &image));
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device, image, &requirements);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    VkDeviceMemory memory{};
    OK(vkAllocateMemory(device, &allocation, nullptr, &memory));
    OK(vkBindImageMemory(device, image, memory, 0));
    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view{};
    OK(vkCreateImageView(device, &viewInfo, nullptr, &view));

    const auto vertex = CompileSource(R"(#version 450
void main() {
    vec2 positions[3] = vec2[](vec2(-1,-1), vec2(3,-1), vec2(-1,3));
    gl_Position = vec4(positions[gl_VertexIndex], 0, 1);
})", EShLangVertex);
    const auto fragment = CompileSource(R"(#version 450
layout(push_constant) uniform Draw { uint index; } draw;
layout(location=0) out vec4 first;
layout(location=1) out vec4 second;
void main() {
    int x = int(gl_FragCoord.x);
    if (draw.index == 0) {
        if (x >= 5 || x == 3) discard;
        first = vec4(0.5, 0.25, 0.9375, 0.25);
        second = vec4(0.125, 0.75, 0.375, 0.875);
    } else {
        if (x < 1 || x > 5 || x == 4) discard;
        first = vec4(0.25, 0.75, 0.5, 0.5);
        second = vec4(0.75, 0.375, 0.8125, 0.125);
    }
})", EShLangFragment);
    VkShaderModule modules[2]{};
    VkPipelineShaderStageCreateInfo stages[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        const auto& words = i ? fragment : vertex;
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = words.size() * sizeof(uint32_t);
        info.pCode = words.data();
        OK(vkCreateShaderModule(device, &info, nullptr, &modules[i]));
        stages[i] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                     i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, modules[i], "main"};
    }
    VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &range;
    VkPipelineLayout layout{};
    OK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout));
    VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport viewport{0, 0, float(width), 1, 0, 1};
    VkRect2D rect{{0, 0}, {width, 1}};
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    vp.pViewports = &viewport;
    vp.pScissors = &rect;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blending[2]{};
    blending[0].blendEnable = VK_TRUE;
    blending[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    blending[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blending[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT;
    blending[1].colorWriteMask = VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo colors{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colors.attachmentCount = 2;
    colors.pAttachments = blending;
    const VkFormat formats[]{format, format};
    VkPipelineRenderingCreateInfo targets{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    targets.colorAttachmentCount = 2;
    targets.pColorAttachmentFormats = formats;
    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &targets};
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &input;
    pipelineInfo.pInputAssemblyState = &assembly;
    pipelineInfo.pViewportState = &vp;
    pipelineInfo.pRasterizationState = &raster;
    pipelineInfo.pMultisampleState = &samples;
    pipelineInfo.pColorBlendState = &colors;
    pipelineInfo.layout = layout;

    VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    attachment.imageView = view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingAttachmentInfo attachments[]{attachment, attachment};
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = rect;
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 2;
    rendering.pColorAttachments = attachments;
    const std::array<float, 4> initial{0.125f, 0.25f, 0.5f, 0.75f};
    constexpr float first[2][4]{{0.5f, 0.25f, 0.9375f, 0.25f}, {0.25f, 0.75f, 0.5f, 0.5f}};
    constexpr float second[2][4]{{0.125f, 0.75f, 0.375f, 0.875f}, {0.75f, 0.375f, 0.8125f, 0.125f}};
    struct Scenario {
        VkBlendFactor factor;
        bool swapMasks;
    };
    for (const auto scenario : {Scenario{VK_BLEND_FACTOR_SRC_ALPHA, false}, Scenario{VK_BLEND_FACTOR_DST_COLOR, false},
                                Scenario{VK_BLEND_FACTOR_SRC_ALPHA, true}, Scenario{VK_BLEND_FACTOR_DST_ALPHA, false}}) {
        const auto factor = scenario.factor;
        blending[0].srcColorBlendFactor = factor;
        VkPipeline pipeline{};
        OK(vkCreateGraphicsPipelines(device, {}, 1, &pipelineInfo, nullptr, &pipeline));
        VkPipeline secondPipeline = pipeline;
        if (scenario.swapMasks) {
            std::swap(blending[0].colorWriteMask, blending[1].colorWriteMask);
            OK(vkCreateGraphicsPipelines(device, {}, 1, &pipelineInfo, nullptr, &secondPipeline));
            std::swap(blending[0].colorWriteMask, blending[1].colorWriteMask);
        }
        OK(vkResetCommandBuffer(command, 0));
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        OK(vkBeginCommandBuffer(command, &begin));
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = viewInfo.subresourceRange;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
        VkClearColorValue clear{};
        std::copy(initial.begin(), initial.end(), clear.float32);
        vkCmdClearColorImage(command, image, VK_IMAGE_LAYOUT_GENERAL, &clear, 1, &viewInfo.subresourceRange);
        barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
        vkCmdBeginRendering(command, &rendering);
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        for (uint32_t draw = 0; draw < 2; ++draw) {
            if (draw == 1 && scenario.swapMasks)
                vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, secondPipeline);
            vkCmdPushConstants(command, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(draw), &draw);
            vkCmdDraw(command, 3, 1, 0, 0);
        }
        vkCmdEndRendering(command);
        barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = imageInfo.extent;
        vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_GENERAL, readback, 1, &copy);
        OK(vkEndCommandBuffer(command));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        const auto submitted = vkQueueSubmit(queue, 1, &submit, {});
        // With overlapping primitives in a draw, RT0 cannot obtain the
        // destination alpha concurrently written by RT1 in another texture.
        if (factor == VK_BLEND_FACTOR_DST_ALPHA) {
            CHECK(submitted == VK_ERROR_FEATURE_NOT_PRESENT);
            vkDestroyPipeline(device, pipeline, nullptr);
            continue;
        }
        OK(submitted);
        OK(vkQueueWaitIdle(queue));
        void* bytes{};
        OK(vkMapMemory(device, readbackMemory, 0, width * 8, 0, &bytes));
        for (uint32_t x = 0; x < width; ++x) {
            auto expected = initial;
            for (uint32_t i = 0; i < 2; ++i) {
                const bool covered = i == 0 ? x < 5 && x != 3 : x >= 1 && x <= 5 && x != 4;
                if (!covered) continue;
                if (i == 1 && scenario.swapMasks) {
                    expected[0] = second[i][0];
                    expected[1] = second[i][1];
                    expected[2] += first[i][2] * first[i][3];
                    expected[3] = first[i][3];
                    continue;
                }
                for (uint32_t channel = 0; channel < 2; ++channel) {
                    const float weight = factor == VK_BLEND_FACTOR_SRC_ALPHA ? first[i][3] : expected[channel];
                    expected[channel] += first[i][channel] * weight;
                }
                expected[2] = second[i][2];
                expected[3] = second[i][3];
            }
            for (uint32_t channel = 0; channel < 4; ++channel) {
                const auto actual = float(static_cast<const __fp16*>(bytes)[x * 4 + channel]);
                if (actual != expected[channel])
                    std::fprintf(stderr, "Aliased MRT factor %u pixel %u channel %u expected %f, read %f\n",
                                 unsigned(factor), x, channel, expected[channel], actual);
                CHECK(actual == expected[channel]);
            }
        }
        vkUnmapMemory(device, readbackMemory);
        if (scenario.swapMasks) vkDestroyPipeline(device, secondPipeline, nullptr);
        vkDestroyPipeline(device, pipeline, nullptr);
    }
    vkDestroyPipelineLayout(device, layout, nullptr);
    for (auto module : modules) vkDestroyShaderModule(device, module, nullptr);
    vkDestroyImageView(device, view, nullptr);
    vkDestroyImage(device, image, nullptr);
    vkFreeMemory(device, memory, nullptr);
    std::puts("PASS aliased RGBA16Float MRT, SRC_ALPHA/DST_COLOR, consecutive draws and discard, "
              "channel ownership change, dependent DST_ALPHA rejection");
}
