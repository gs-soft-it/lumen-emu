// SPDX-License-Identifier: GPL-2.0-only
#include "emulator/src/Graphics/Metal/MetalVulkanInternal.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#define REQUIRE(condition) do { if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); std::abort(); } } while (false)
#define SUCCESS(call) REQUIRE((call) == VK_SUCCESS)

// Keep Metal execution real while counting the adapter's explicit residency calls.
@interface LumenMetalResidencyProbe : NSProxy
- (instancetype)initWithTarget:(id)target declarations:(unsigned*)declarations;
@end

@implementation LumenMetalResidencyProbe {
    id _target;
    LumenMetalResidencyProbe* _encoder;
    unsigned* _declarations;
}

- (instancetype)initWithTarget:(id)target declarations:(unsigned*)declarations {
    _target = target;
    _declarations = declarations;
    return self;
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    id<MTLComputeCommandEncoder> encoder = [_target computeCommandEncoder];
    if (encoder == nil) return nil;
    // Model Metal drivers that reopen the same encoder object after endEncoding.
    if (_encoder == nil) _encoder = [[LumenMetalResidencyProbe alloc] initWithTarget:encoder declarations:_declarations];
    else _encoder->_target = encoder;
    return (id<MTLComputeCommandEncoder>)_encoder;
}

- (void)useResources:(const id<MTLResource> __unsafe_unretained*)resources
               count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    *_declarations += static_cast<unsigned>(count);
    [_target useResources:resources count:count usage:usage];
}

- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector {
    return [_target methodSignatureForSelector:selector];
}

- (void)forwardInvocation:(NSInvocation*)invocation {
    [invocation invokeWithTarget:_target];
}

@end

// Compiled with glslangValidator --target-env vulkan1.2 -V -g0.
// The first shader does no work. The second stores a specialization constant
// through a buffer_reference passed in push constants, without a descriptor.
static constexpr uint32_t kOrdinaryCompute[] = {
    0x07230203, 0x00010500, 0x0008000b, 0x0000000a, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0005000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x00060010, 0x00000004, 0x00000011,
    0x00000001, 0x00000001, 0x00000001, 0x00040047, 0x00000009, 0x0000000b, 0x00000019, 0x00020013,
    0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00040015, 0x00000006, 0x00000020, 0x00000000,
    0x00040017, 0x00000007, 0x00000006, 0x00000003, 0x0004002b, 0x00000006, 0x00000008, 0x00000001,
    0x0006002c, 0x00000007, 0x00000009, 0x00000008, 0x00000008, 0x00000008, 0x00050036, 0x00000002,
    0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x000100fd, 0x00010038,
};

static constexpr uint32_t kPhysicalAddressCompute[] = {
    0x07230203, 0x00010500, 0x0008000b, 0x00000017, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
    0x000014e3, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
    0x000014e4, 0x00000001, 0x0006000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000b,
    0x00060010, 0x00000004, 0x00000011, 0x00000001, 0x00000001, 0x00000001, 0x00030047, 0x00000007,
    0x00000002, 0x00050048, 0x00000007, 0x00000000, 0x00000023, 0x00000000, 0x00030047, 0x00000009,
    0x00000002, 0x00050048, 0x00000009, 0x00000000, 0x00000023, 0x00000000, 0x00040047, 0x00000011,
    0x00000001, 0x00000000, 0x00040047, 0x00000016, 0x0000000b, 0x00000019, 0x00020013, 0x00000002,
    0x00030021, 0x00000003, 0x00000002, 0x00030027, 0x00000006, 0x000014e5, 0x0003001e, 0x00000007,
    0x00000006, 0x00040015, 0x00000008, 0x00000020, 0x00000000, 0x0003001e, 0x00000009, 0x00000008,
    0x00040020, 0x00000006, 0x000014e5, 0x00000009, 0x00040020, 0x0000000a, 0x00000009, 0x00000007,
    0x0004003b, 0x0000000a, 0x0000000b, 0x00000009, 0x00040015, 0x0000000c, 0x00000020, 0x00000001,
    0x0004002b, 0x0000000c, 0x0000000d, 0x00000000, 0x00040020, 0x0000000e, 0x00000009, 0x00000006,
    0x00040032, 0x00000008, 0x00000011, 0x00000000, 0x00040020, 0x00000012, 0x000014e5, 0x00000008,
    0x00040017, 0x00000014, 0x00000008, 0x00000003, 0x0004002b, 0x00000008, 0x00000015, 0x00000001,
    0x0006002c, 0x00000014, 0x00000016, 0x00000015, 0x00000015, 0x00000015, 0x00050036, 0x00000002,
    0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x00050041, 0x0000000e, 0x0000000f,
    0x0000000b, 0x0000000d, 0x0004003d, 0x00000006, 0x00000010, 0x0000000f, 0x00050041, 0x00000012,
    0x00000013, 0x00000010, 0x0000000d, 0x0005003e, 0x00000013, 0x00000011, 0x00000002, 0x00000004,
    0x000100fd, 0x00010038,
};

static void CheckPhysicalAddressDispatch(VkDevice device, VkQueue queue, VkCommandBuffer command,
                                         VkBuffer buffer, VkDeviceAddress address) {
    const auto originalAddress = address;
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(address)};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &range;
    VkPipelineLayout layout{};
    SUCCESS(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout));

    const auto dispatch = [&](const auto& words, const VkSpecializationInfo* specialization) {
        VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        moduleInfo.codeSize = sizeof(words);
        moduleInfo.pCode = words;
        VkShaderModule module{};
        SUCCESS(vkCreateShaderModule(device, &moduleInfo, nullptr, &module));
        VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipelineInfo.layout = layout;
        pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipelineInfo.stage.module = module;
        pipelineInfo.stage.pName = "main";
        pipelineInfo.stage.pSpecializationInfo = specialization;
        VkPipeline pipeline{};
        SUCCESS(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline));
        vkDestroyShaderModule(device, module, nullptr);

        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        SUCCESS(vkBeginCommandBuffer(command, &begin));
        unsigned declarations = 0;
        id<MTLCommandBuffer> nativeCommand = nil;
        command->operations.push_back({"install-residency-probe", [&](auto& context) {
            nativeCommand = context.commandBuffer;
            context.commandBuffer = (id<MTLCommandBuffer>)[[LumenMetalResidencyProbe alloc]
                initWithTarget:nativeCommand declarations:&declarations];
            return VK_SUCCESS;
        }});
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        if (specialization != nullptr)
            vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(address), &address);
        vkCmdDispatch(command, 1, 1, 1);
        if (specialization != nullptr) {
            const VkDeviceAddress nextWord = address + sizeof(uint32_t);
            vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(nextWord), &nextWord);
        }
        vkCmdDispatch(command, 1, 1, 1);
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 0, nullptr);
        if (specialization != nullptr) {
            const VkDeviceAddress thirdWord = address + 2 * sizeof(uint32_t);
            vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(thirdWord), &thirdWord);
        }
        vkCmdDispatch(command, 1, 1, 1);
        command->operations.push_back({"restore-native-command", [&](auto& context) {
            context.commandBuffer = nativeCommand;
            return VK_SUCCESS;
        }});
        SUCCESS(vkEndCommandBuffer(command));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        SUCCESS(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        SUCCESS(vkQueueWaitIdle(queue));
        SUCCESS(vkResetCommandBuffer(command, 0));
        vkDestroyPipeline(device, pipeline, nullptr);
        return declarations;
    };

    const auto hostWriteSeen = [buffer] {
        std::lock_guard lock(buffer->mutex);
        Lumen::MetalVulkan::SynchronizeDeviceAddressShadowLocked(buffer);
        return buffer->hostGpuWriteSeen;
    };
    REQUIRE(!hostWriteSeen());
    REQUIRE(dispatch(kOrdinaryCompute, nullptr) == 0);
    REQUIRE(hostWriteSeen());

    constexpr uint32_t expected = 0xBDA12345;
    const VkSpecializationMapEntry entry{0, 0, sizeof(expected)};
    const VkSpecializationInfo specialization{1, &entry, sizeof(expected), &expected};
    const unsigned physicalPasses = Lumen::MetalVulkan::MetalEncoderTraceEnabled() ? 3 : 2;
    REQUIRE(dispatch(kPhysicalAddressCompute, &specialization) == physicalPasses);
    void* mapped{};
    SUCCESS(vkMapMemory(device, buffer->memory, buffer->memoryOffset, 3 * sizeof(expected), 0, &mapped));
    const auto* words = static_cast<const uint32_t*>(mapped);
    REQUIRE(words[0] == expected && words[1] == expected && words[2] == expected);
    vkUnmapMemory(device, buffer->memory);

    // Exercise CPU-shadow consumers through real recorded buffer copies. A
    // private source initially has known bytes; an address-only GPU write
    // must make them unavailable to the CPU mirror, while the GPU copy and
    // readback still succeed with the newly written value.
    struct Resource { VkBuffer buffer{}; VkDeviceMemory memory{}; };
    std::vector<Resource> resources;
    const auto makeBuffer = [&](uint32_t memoryType, bool physical) {
        Resource resource;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = 4096;
        info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (physical) info.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        SUCCESS(vkCreateBuffer(device, &info, nullptr, &resource.buffer));
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device, resource.buffer, &requirements);
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = memoryType;
        SUCCESS(vkAllocateMemory(device, &allocation, nullptr, &resource.memory));
        SUCCESS(vkBindBufferMemory(device, resource.buffer, resource.memory, 0));
        resources.push_back(resource);
        return resource;
    };
    const auto source = makeBuffer(0, true);
    const auto destination = makeBuffer(0, false);
    const auto upload = makeBuffer(1, false);
    const auto readback = makeBuffer(1, false);
    SUCCESS(vkMapMemory(device, upload.memory, 0, 4096, 0, &mapped));
    constexpr uint32_t seed = 0x11223344;
    std::fill_n(static_cast<uint32_t*>(mapped), 1024, seed);
    vkUnmapMemory(device, upload.memory);
    VkBufferDeviceAddressInfo sourceAddress{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    sourceAddress.buffer = source.buffer;
    const auto privateAddress = vkGetBufferDeviceAddress(device, &sourceAddress);
    REQUIRE(privateAddress != 0);
    // A second Vulkan buffer in the same allocation needs no additional
    // Metal declaration. Retiring either alias must preserve the other.
    VkBufferCreateInfo aliasInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    aliasInfo.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    aliasInfo.size = 256;
    VkBuffer alias{};
    SUCCESS(vkCreateBuffer(device, &aliasInfo, nullptr, &alias));
    SUCCESS(vkBindBufferMemory(device, alias, source.memory, 256));
    VkBufferDeviceAddressInfo aliasAddress{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    aliasAddress.buffer = alias;
    REQUIRE(vkGetBufferDeviceAddress(device, &aliasAddress) == privateAddress + 256);

    const auto copy = [&](VkBuffer from, VkBuffer to, VkDeviceSize size, VkBuffer alsoReadback = VK_NULL_HANDLE) {
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        SUCCESS(vkBeginCommandBuffer(command, &begin));
        const VkBufferCopy region{0, 0, size};
        vkCmdCopyBuffer(command, from, to, 1, &region);
        if (alsoReadback != VK_NULL_HANDLE) vkCmdCopyBuffer(command, from, alsoReadback, 1, &region);
        SUCCESS(vkEndCommandBuffer(command));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        SUCCESS(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        SUCCESS(vkQueueWaitIdle(queue));
        SUCCESS(vkResetCommandBuffer(command, 0));
    };
    const auto shadowSize = [](VkBuffer target) {
        std::lock_guard lock(target->mutex);
        Lumen::MetalVulkan::SynchronizeDeviceAddressShadowLocked(target);
        size_t size = 0;
        for (const auto& range : target->cpuShadowRanges) size += range.bytes.size();
        return size;
    };
    copy(upload.buffer, source.buffer, 4096);
    copy(upload.buffer, destination.buffer, 4096);
    REQUIRE(shadowSize(source.buffer) == 4096 && shadowSize(destination.buffer) == 4096);
    address = privateAddress;
    REQUIRE(dispatch(kPhysicalAddressCompute, &specialization) == 2 * physicalPasses);
    vkDestroyBuffer(device, alias, nullptr);
    REQUIRE(dispatch(kPhysicalAddressCompute, &specialization) == 2 * physicalPasses);
    // Re-querying an exposed address must not bless stale CPU shadow bytes.
    REQUIRE(vkGetBufferDeviceAddress(device, &sourceAddress) == privateAddress);
    REQUIRE(shadowSize(destination.buffer) == 4096);
    copy(source.buffer, destination.buffer, sizeof(expected), readback.buffer);
    REQUIRE(shadowSize(source.buffer) == 0 && shadowSize(destination.buffer) == 0);
    SUCCESS(vkMapMemory(device, readback.memory, 0, sizeof(expected), 0, &mapped));
    REQUIRE(*static_cast<const uint32_t*>(mapped) == expected);
    vkUnmapMemory(device, readback.memory);

    // A known partial upload may create a fresh shadow after invalidation;
    // it must not preserve unknown bytes from the old full-buffer snapshot.
    copy(upload.buffer, source.buffer, sizeof(seed));
    copy(source.buffer, destination.buffer, sizeof(seed));
    REQUIRE(shadowSize(source.buffer) == sizeof(seed));
    REQUIRE(shadowSize(destination.buffer) == sizeof(seed));
    REQUIRE(dispatch(kOrdinaryCompute, nullptr) == 0);
    REQUIRE(vkGetBufferDeviceAddress(device, &sourceAddress) == privateAddress);
    REQUIRE(shadowSize(destination.buffer) == sizeof(seed));
    copy(source.buffer, destination.buffer, sizeof(seed));
    REQUIRE(shadowSize(source.buffer) == 0 && shadowSize(destination.buffer) == 0);

    // Host-visible BDA sources remain fail-closed for CPU mirroring even after
    // queue completion. The actual transfer is allowed, with no stale shadow.
    copy(upload.buffer, destination.buffer, sizeof(seed));
    REQUIRE(shadowSize(destination.buffer) == sizeof(seed));
    copy(buffer, destination.buffer, sizeof(expected));
    REQUIRE(shadowSize(destination.buffer) == 0);
    for (const auto& resource : resources) {
        vkDestroyBuffer(device, resource.buffer, nullptr);
        vkFreeMemory(device, resource.memory, nullptr);
    }
    address = originalAddress;
    REQUIRE(dispatch(kPhysicalAddressCompute, &specialization) == physicalPasses);
    vkDestroyPipelineLayout(device, layout, nullptr);
    std::puts("native Metal BDA residency, GPU writes, lazy/eager CPU shadow invalidation and fail-closed mirrors: PASS");
}

// Count native state creation while keeping shader compilation and execution real.
@interface LumenMetalDepthStateProbe : NSProxy
- (instancetype)initWithTarget:(id)target creations:(unsigned*)creations;
@end

@implementation LumenMetalDepthStateProbe {
    id _target;
    unsigned* _creations;
}
- (instancetype)initWithTarget:(id)target creations:(unsigned*)creations {
    _target = target;
    _creations = creations;
    return self;
}
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor*)descriptor {
    ++*_creations;
    return [_target newDepthStencilStateWithDescriptor:descriptor];
}
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector {
    return [_target methodSignatureForSelector:selector];
}
- (void)forwardInvocation:(NSInvocation*)invocation {
    [invocation invokeWithTarget:_target];
}
@end

// Compiled with glslangValidator --target-env vulkan1.2 -V -g0.
static constexpr uint32_t kDepthStateVertex[] = {
    0x07230203, 0x00010500, 0x0008000b, 0x00000046, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0009000f, 0x00000000, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000d, 0x0000001b, 0x00000032,
    0x00000042, 0x00030047, 0x0000000b, 0x00000002, 0x00050048, 0x0000000b, 0x00000000, 0x00000023,
    0x00000000, 0x00050048, 0x0000000b, 0x00000001, 0x00000023, 0x00000010, 0x00050048, 0x0000000b,
    0x00000002, 0x00000023, 0x00000014, 0x00040047, 0x0000001b, 0x0000000b, 0x0000002a, 0x00030047,
    0x00000030, 0x00000002, 0x00050048, 0x00000030, 0x00000000, 0x0000000b, 0x00000000, 0x00050048,
    0x00000030, 0x00000001, 0x0000000b, 0x00000001, 0x00050048, 0x00000030, 0x00000002, 0x0000000b,
    0x00000003, 0x00050048, 0x00000030, 0x00000003, 0x0000000b, 0x00000004, 0x00040047, 0x00000042,
    0x0000001e, 0x00000000, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00040015,
    0x00000006, 0x00000020, 0x00000000, 0x00040020, 0x00000007, 0x00000007, 0x00000006, 0x00030016,
    0x00000009, 0x00000020, 0x00040017, 0x0000000a, 0x00000009, 0x00000004, 0x0005001e, 0x0000000b,
    0x0000000a, 0x00000009, 0x00000006, 0x00040020, 0x0000000c, 0x00000009, 0x0000000b, 0x0004003b,
    0x0000000c, 0x0000000d, 0x00000009, 0x00040015, 0x0000000e, 0x00000020, 0x00000001, 0x0004002b,
    0x0000000e, 0x0000000f, 0x00000002, 0x00040020, 0x00000010, 0x00000009, 0x00000006, 0x0004002b,
    0x00000006, 0x00000013, 0x00000000, 0x00020014, 0x00000014, 0x0004002b, 0x00000006, 0x00000019,
    0x00000002, 0x00040020, 0x0000001a, 0x00000001, 0x0000000e, 0x0004003b, 0x0000001a, 0x0000001b,
    0x00000001, 0x00040017, 0x00000023, 0x00000009, 0x00000002, 0x0004002b, 0x00000006, 0x00000024,
    0x00000003, 0x0004001c, 0x00000025, 0x00000023, 0x00000024, 0x00040020, 0x00000026, 0x00000007,
    0x00000025, 0x0004002b, 0x00000009, 0x00000028, 0xbf800000, 0x0005002c, 0x00000023, 0x00000029,
    0x00000028, 0x00000028, 0x0004002b, 0x00000009, 0x0000002a, 0x40400000, 0x0005002c, 0x00000023,
    0x0000002b, 0x0000002a, 0x00000028, 0x0005002c, 0x00000023, 0x0000002c, 0x00000028, 0x0000002a,
    0x0006002c, 0x00000025, 0x0000002d, 0x00000029, 0x0000002b, 0x0000002c, 0x0004002b, 0x00000006,
    0x0000002e, 0x00000001, 0x0004001c, 0x0000002f, 0x00000009, 0x0000002e, 0x0006001e, 0x00000030,
    0x0000000a, 0x00000009, 0x0000002f, 0x0000002f, 0x00040020, 0x00000031, 0x00000003, 0x00000030,
    0x0004003b, 0x00000031, 0x00000032, 0x00000003, 0x0004002b, 0x0000000e, 0x00000033, 0x00000000,
    0x00040020, 0x00000035, 0x00000007, 0x00000023, 0x0004002b, 0x0000000e, 0x00000038, 0x00000001,
    0x00040020, 0x00000039, 0x00000009, 0x00000009, 0x0004002b, 0x00000009, 0x0000003c, 0x3f800000,
    0x00040020, 0x00000040, 0x00000003, 0x0000000a, 0x0004003b, 0x00000040, 0x00000042, 0x00000003,
    0x00040020, 0x00000043, 0x00000009, 0x0000000a, 0x00050036, 0x00000002, 0x00000004, 0x00000000,
    0x00000003, 0x000200f8, 0x00000005, 0x0004003b, 0x00000007, 0x00000008, 0x00000007, 0x0004003b,
    0x00000007, 0x00000016, 0x00000007, 0x0004003b, 0x00000026, 0x00000027, 0x00000007, 0x00050041,
    0x00000010, 0x00000011, 0x0000000d, 0x0000000f, 0x0004003d, 0x00000006, 0x00000012, 0x00000011,
    0x000500ab, 0x00000014, 0x00000015, 0x00000012, 0x00000013, 0x000300f7, 0x00000018, 0x00000000,
    0x000400fa, 0x00000015, 0x00000017, 0x0000001f, 0x000200f8, 0x00000017, 0x0004003d, 0x0000000e,
    0x0000001c, 0x0000001b, 0x0004007c, 0x00000006, 0x0000001d, 0x0000001c, 0x00050082, 0x00000006,
    0x0000001e, 0x00000019, 0x0000001d, 0x0003003e, 0x00000016, 0x0000001e, 0x000200f9, 0x00000018,
    0x000200f8, 0x0000001f, 0x0004003d, 0x0000000e, 0x00000020, 0x0000001b, 0x0004007c, 0x00000006,
    0x00000021, 0x00000020, 0x0003003e, 0x00000016, 0x00000021, 0x000200f9, 0x00000018, 0x000200f8,
    0x00000018, 0x0004003d, 0x00000006, 0x00000022, 0x00000016, 0x0003003e, 0x00000008, 0x00000022,
    0x0003003e, 0x00000027, 0x0000002d, 0x0004003d, 0x00000006, 0x00000034, 0x00000008, 0x00050041,
    0x00000035, 0x00000036, 0x00000027, 0x00000034, 0x0004003d, 0x00000023, 0x00000037, 0x00000036,
    0x00050041, 0x00000039, 0x0000003a, 0x0000000d, 0x00000038, 0x0004003d, 0x00000009, 0x0000003b,
    0x0000003a, 0x00050051, 0x00000009, 0x0000003d, 0x00000037, 0x00000000, 0x00050051, 0x00000009,
    0x0000003e, 0x00000037, 0x00000001, 0x00070050, 0x0000000a, 0x0000003f, 0x0000003d, 0x0000003e,
    0x0000003b, 0x0000003c, 0x00050041, 0x00000040, 0x00000041, 0x00000032, 0x00000033, 0x0003003e,
    0x00000041, 0x0000003f, 0x00050041, 0x00000043, 0x00000044, 0x0000000d, 0x00000033, 0x0004003d,
    0x0000000a, 0x00000045, 0x00000044, 0x0003003e, 0x00000042, 0x00000045, 0x000100fd, 0x00010038,
};

static constexpr uint32_t kDepthStateFragment[] = {
    0x07230203, 0x00010500, 0x0008000b, 0x0000000d, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0007000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000009, 0x0000000b, 0x00030010,
    0x00000004, 0x00000007, 0x00040047, 0x00000009, 0x0000001e, 0x00000000, 0x00040047, 0x0000000b,
    0x0000001e, 0x00000000, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016,
    0x00000006, 0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000004, 0x00040020, 0x00000008,
    0x00000003, 0x00000007, 0x0004003b, 0x00000008, 0x00000009, 0x00000003, 0x00040020, 0x0000000a,
    0x00000001, 0x00000007, 0x0004003b, 0x0000000a, 0x0000000b, 0x00000001, 0x00050036, 0x00000002,
    0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003d, 0x00000007, 0x0000000c,
    0x0000000b, 0x0003003e, 0x00000009, 0x0000000c, 0x000100fd, 0x00010038,
};

static void CheckDynamicDepthStencil(VkDevice device, VkQueue queue, VkCommandBuffer command,
                                    VkBuffer readback) {
    constexpr unsigned width = 8, height = 4;
    std::array<VkImage, 2> images{};
    std::array<VkDeviceMemory, 2> memories{};
    std::array<VkImageView, 2> views{};
    constexpr VkFormat formats[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT_S8_UINT};
    for (unsigned i = 0; i < images.size(); ++i) {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D; info.format = formats[i];
        info.extent = {width, height, 1}; info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT; info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = i == 0 ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                            : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        SUCCESS(vkCreateImage(device, &info, nullptr, &images[i]));
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, images[i], &requirements);
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size; allocation.memoryTypeIndex = 0;
        SUCCESS(vkAllocateMemory(device, &allocation, nullptr, &memories[i]));
        SUCCESS(vkBindImageMemory(device, images[i], memories[i], 0));
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = images[i]; view.viewType = VK_IMAGE_VIEW_TYPE_2D; view.format = formats[i];
        view.subresourceRange = {i == 0 ? VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}
                                      : VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT},
                                 0, 1, 0, 1};
        SUCCESS(vkCreateImageView(device, &view, nullptr, &views[i]));
    }
    struct Push {
        std::array<float, 4> color;
        float depth;
        uint32_t reverse;
        uint32_t padding[2]{};
    };
    const VkPushConstantRange pushRange{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.pushConstantRangeCount = 1; layoutInfo.pPushConstantRanges = &pushRange;
    VkPipelineLayout layout{};
    SUCCESS(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout));
    std::array<VkShaderModule, 2> modules{};
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    for (unsigned i = 0; i < modules.size(); ++i) {
        VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        module.codeSize = i == 0 ? sizeof(kDepthStateVertex) : sizeof(kDepthStateFragment);
        module.pCode = i == 0 ? kDepthStateVertex : kDepthStateFragment;
        SUCCESS(vkCreateShaderModule(device, &module, nullptr, &modules[i]));
        stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[i].stage = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[i].module = modules[i]; stages[i].pName = "main";
    }
    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const VkViewport viewport{0, 0, width, height, 0, 1};
    VkPipelineViewportStateCreateInfo viewportInfo{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportInfo.viewportCount = viewportInfo.scissorCount = 1; viewportInfo.pViewports = &viewport;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL; raster.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depthInfo{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1; blend.pAttachments = &blendAttachment;
    const VkDynamicState dynamics[] = {
        VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    };
    VkPipelineDynamicStateCreateInfo dynamicInfo{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicInfo.dynamicStateCount = std::size(dynamics); dynamicInfo.pDynamicStates = dynamics;
    VkPipelineRenderingCreateInfo renderInfo{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    renderInfo.colorAttachmentCount = 1; renderInfo.pColorAttachmentFormats = formats;
    renderInfo.depthAttachmentFormat = renderInfo.stencilAttachmentFormat = formats[1];
    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &renderInfo};
    pipelineInfo.stageCount = stages.size(); pipelineInfo.pStages = stages.data();
    pipelineInfo.pVertexInputState = &vertexInput; pipelineInfo.pInputAssemblyState = &assembly;
    pipelineInfo.pViewportState = &viewportInfo; pipelineInfo.pRasterizationState = &raster;
    pipelineInfo.pMultisampleState = &multisample; pipelineInfo.pDepthStencilState = &depthInfo;
    pipelineInfo.pColorBlendState = &blend; pipelineInfo.pDynamicState = &dynamicInfo; pipelineInfo.layout = layout;
    VkPipeline pipeline{};
    SUCCESS(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline));
    for (const auto module : modules) vkDestroyShaderModule(device, module, nullptr);

    SUCCESS(vkResetCommandBuffer(command, 0));
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    SUCCESS(vkBeginCommandBuffer(command, &begin));
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = views[0]; color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.clearValue.color.float32[3] = 1;
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depth.imageView = views[1]; depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth.clearValue.depthStencil = {0.5f, 0};
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea.extent = {width, height}; rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1; rendering.pColorAttachments = &color;
    rendering.pDepthAttachment = rendering.pStencilAttachment = &depth;
    vkCmdBeginRendering(command, &rendering);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    constexpr std::array<float, 4> red{1, 0, 0, 1}, green{0, 1, 0, 1}, blue{0, 0, 1, 1};
    unsigned draws = 0;
    const auto draw = [&](float z, const std::array<float, 4>& rgba, uint32_t reverse = 0) {
        const Push push{rgba, z, reverse};
        vkCmdPushConstants(command, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push), &push);
        vkCmdDraw(command, 3, 1, 0, 0);
        ++draws;
    };
    const auto stencilOp = [&](VkCompareOp compare, VkStencilOp pass, VkStencilOp fail = VK_STENCIL_OP_KEEP) {
        vkCmdSetStencilOp(command, VK_STENCIL_FACE_FRONT_AND_BACK, fail, pass, VK_STENCIL_OP_KEEP, compare);
    };
    for (unsigned column = 0; column < width; ++column) {
        const VkRect2D scissor{{static_cast<int32_t>(column), 0}, {1, height}};
        vkCmdSetScissor(command, 0, 1, &scissor);
        vkCmdSetDepthTestEnable(command, VK_TRUE); vkCmdSetDepthWriteEnable(command, VK_TRUE);
        vkCmdSetDepthCompareOp(command, VK_COMPARE_OP_LESS); vkCmdSetStencilTestEnable(command, VK_FALSE);
        vkCmdSetStencilCompareMask(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
        vkCmdSetStencilWriteMask(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
        vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
        stencilOp(VK_COMPARE_OP_ALWAYS, VK_STENCIL_OP_KEEP);
        if (column == 0) {
            // Distinct A -> B -> A states must survive cache reuse.
            draw(.25f, red); vkCmdSetDepthCompareOp(command, VK_COMPARE_OP_GREATER); draw(.75f, blue);
            vkCmdSetDepthCompareOp(command, VK_COMPARE_OP_LESS); draw(.4f, green);
        } else if (column == 1) {
            vkCmdSetDepthTestEnable(command, VK_FALSE); draw(.9f, red);
            vkCmdSetDepthTestEnable(command, VK_TRUE); draw(.75f, blue); draw(.25f, green);
        } else if (column == 2) {
            vkCmdSetDepthWriteEnable(command, VK_FALSE); draw(.25f, red);
            vkCmdSetDepthWriteEnable(command, VK_TRUE); draw(.4f, green);
        } else if (column == 3) {
            vkCmdSetDepthCompareOp(command, VK_COMPARE_OP_NEVER); draw(.25f, red);
            vkCmdSetDepthCompareOp(command, VK_COMPARE_OP_ALWAYS); draw(.75f, green);
        } else {
            vkCmdSetDepthTestEnable(command, VK_FALSE); vkCmdSetStencilTestEnable(command, VK_TRUE);
            if (column == 4) {
                stencilOp(VK_COMPARE_OP_ALWAYS, VK_STENCIL_OP_REPLACE);
                vkCmdSetStencilWriteMask(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0x0f);
                vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0x35); draw(.5f, red);
                vkCmdSetStencilWriteMask(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0xf0);
                vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0xa6); draw(.5f, blue);
                stencilOp(VK_COMPARE_OP_EQUAL, VK_STENCIL_OP_KEEP);
                vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0xa5); draw(.5f, green);
                vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0xa6); draw(.5f, red);
            } else if (column == 5) {
                stencilOp(VK_COMPARE_OP_ALWAYS, VK_STENCIL_OP_REPLACE);
                vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0x25); draw(.5f, red);
                stencilOp(VK_COMPARE_OP_EQUAL, VK_STENCIL_OP_KEEP);
                vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0x35);
                vkCmdSetStencilCompareMask(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0x0f); draw(.5f, green);
                vkCmdSetStencilCompareMask(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff); draw(.5f, blue);
            } else if (column == 6) {
                stencilOp(VK_COMPARE_OP_NEVER, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE);
                vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, 7); draw(.5f, red);
                stencilOp(VK_COMPARE_OP_EQUAL, VK_STENCIL_OP_KEEP); draw(.5f, green);
                stencilOp(VK_COMPARE_OP_EQUAL, VK_STENCIL_OP_ZERO); draw(.5f, blue);
                stencilOp(VK_COMPARE_OP_EQUAL, VK_STENCIL_OP_KEEP); draw(.5f, red);
            } else {
                stencilOp(VK_COMPARE_OP_ALWAYS, VK_STENCIL_OP_REPLACE);
                vkCmdSetStencilWriteMask(command, VK_STENCIL_FACE_FRONT_BIT, 1);
                vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_BIT, 1);
                vkCmdSetStencilWriteMask(command, VK_STENCIL_FACE_BACK_BIT, 2);
                vkCmdSetStencilReference(command, VK_STENCIL_FACE_BACK_BIT, 2);
                draw(.5f, red); draw(.5f, blue, 1);
                stencilOp(VK_COMPARE_OP_EQUAL, VK_STENCIL_OP_KEEP);
                vkCmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, 3); draw(.5f, green);
            }
        }
    }
    vkCmdEndRendering(command);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; copy.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(command, images[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
    SUCCESS(vkEndCommandBuffer(command));
    unsigned creations = 0;
    id<MTLDevice> nativeDevice = device->metalDevice;
    device->metalDevice = (id<MTLDevice>)[[LumenMetalDepthStateProbe alloc] initWithTarget:nativeDevice creations:&creations];
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1; submit.pCommandBuffers = &command;
    SUCCESS(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    device->metalDevice = nativeDevice;
    SUCCESS(vkQueueWaitIdle(queue));
    void* mapped{};
    SUCCESS(vkMapMemory(device, readback->memory, readback->memoryOffset, width * height * 4, 0, &mapped));
    for (unsigned i = 0; i < width * height; ++i) {
        const uint32_t expected = i % width == 6 ? 0xffff0000 : 0xff00ff00;
        const uint32_t actual = static_cast<const uint32_t*>(mapped)[i];
        if (actual != expected) std::fprintf(stderr, "dynamic depth/stencil pixel %u: %08x != %08x\n", i, actual, expected);
        REQUIRE(actual == expected);
    }
    vkUnmapMemory(device, readback->memory);
    if (Lumen::MetalVulkan::MetalDepthStencilStateCacheRequested()) {
        REQUIRE(creations > 0 && creations < draws);
    } else {
        REQUIRE(creations == draws);
    }
    SUCCESS(vkResetCommandBuffer(command, 0));
    vkDestroyPipeline(device, pipeline, nullptr);
    vkDestroyPipelineLayout(device, layout, nullptr);
    for (unsigned i = 0; i < images.size(); ++i) {
        vkDestroyImageView(device, views[i], nullptr);
        vkDestroyImage(device, images[i], nullptr);
        vkFreeMemory(device, memories[i], nullptr);
    }
    std::printf("native Metal dynamic depth/stencil A-B-A, enable/write/compare, front/back masks/ops/references: PASS draws=%u created=%u cached=%u\n",
                draws, creations, Lumen::MetalVulkan::MetalDepthStencilStateCacheRequested());
}


static void CheckMeshCapabilities(VkPhysicalDevice physical, VkDevice disabledDevice,
                                  const VkDeviceCreateInfo& deviceInfo)
{
    constexpr const char* privateExtension = "VK_LUMEN_mesh_shader";
    uint32_t count = 0;
    SUCCESS(vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr));
    std::vector<VkExtensionProperties> extensions(count);
    SUCCESS(vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, extensions.data()));
    const auto has = [&](const char* name) {
        return std::any_of(extensions.begin(), extensions.end(), [&](const auto& item) {
            return std::strcmp(item.extensionName, name) == 0;
        });
    };
    REQUIRE(!has(VK_EXT_MESH_SHADER_EXTENSION_NAME));
    VkPhysicalDeviceMeshShaderFeaturesEXT mesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &mesh};
    vkGetPhysicalDeviceFeatures2(physical, &features);
    REQUIRE(has(privateExtension) == bool(mesh.meshShader));
    REQUIRE(!mesh.taskShader && !mesh.multiviewMeshShader && !mesh.meshShaderQueries &&
            !mesh.primitiveFragmentShadingRateMeshShader);

    VkPhysicalDeviceMeshShaderPropertiesEXT limits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT};
    VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, &limits};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &subgroup};
    vkGetPhysicalDeviceProperties2(physical, &properties);
    REQUIRE(bool(subgroup.supportedStages & VK_SHADER_STAGE_MESH_BIT_EXT) == bool(mesh.meshShader));
    for (const char* name : {"vkCmdDrawMeshTasksEXT", "vkCmdDrawMeshTasksIndirectEXT",
                             "vkCmdDrawMeshTasksIndirectCountEXT"}) {
        REQUIRE(!vkGetDeviceProcAddr(disabledDevice, name));
    }
    VkDeviceCreateInfo request = deviceInfo;
    request.pNext = &mesh;
    VkDevice created = VK_NULL_HANDLE;
    mesh.meshShader = VK_TRUE;
    REQUIRE(vkCreateDevice(physical, &request, nullptr, &created) == VK_ERROR_FEATURE_NOT_PRESENT);
    request.enabledExtensionCount = 1;
    request.ppEnabledExtensionNames = &privateExtension;
    if (!has(privateExtension)) {
        REQUIRE(!limits.maxMeshWorkGroupInvocations);
        REQUIRE(vkCreateDevice(physical, &request, nullptr, &created) == VK_ERROR_EXTENSION_NOT_PRESENT);
        return;
    }

    REQUIRE(limits.maxMeshOutputMemorySize == 16 * 1024 && limits.maxMeshSharedMemorySize >= 12 * 1024);
    REQUIRE(limits.maxMeshWorkGroupTotalCount == Lumen::MetalVulkan::MaxMeshWorkGroups);
    REQUIRE(limits.maxMeshOutputLayers == properties.properties.limits.maxFramebufferLayers);
    REQUIRE(limits.maxMeshMultiviewViewCount == 1 && limits.maxTaskWorkGroupInvocations == 0);
    mesh.taskShader = VK_TRUE;
    REQUIRE(vkCreateDevice(physical, &request, nullptr, &created) == VK_ERROR_FEATURE_NOT_PRESENT);
    mesh.taskShader = VK_FALSE;
    SUCCESS(vkCreateDevice(physical, &request, nullptr, &created));
    for (const char* name : {"vkCmdDrawMeshTasksEXT", "vkCmdDrawMeshTasksIndirectEXT",
                             "vkCmdDrawMeshTasksIndirectCountEXT"}) {
        REQUIRE(vkGetDeviceProcAddr(created, name));
    }
    vkDestroyDevice(created, nullptr);
    std::puts("Native Metal private mesh profile, real limits and device dispatch PASS");
}

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc == 2 && std::strcmp(argv[1], "--empty-finalizers") == 0) {
            // No device, draw, or cache hit is required for a clean shutdown.
            // Exercise both the initial and already-finalized paths.
            for (unsigned i = 0; i < 2; ++i) {
                REQUIRE(Lumen::MetalVulkan::FinalizeMetalDepthStencilStateCache());
                REQUIRE(Lumen::MetalVulkan::FinalizeMetalStateOnlyRecordElision());
            }
            std::printf("native Metal empty optimization finalizers: PASS depth_cache=%u\n",
                        Lumen::MetalVulkan::MetalDepthStencilStateCacheRequested());
            return 0;
        }
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_2;
        const char* surfaceExtension = VK_EXT_METAL_SURFACE_EXTENSION_NAME;
        VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        instanceInfo.pApplicationInfo = &app;
        instanceInfo.enabledExtensionCount = 1;
        instanceInfo.ppEnabledExtensionNames = &surfaceExtension;
        VkInstance instance{};
        SUCCESS(vkCreateInstance(&instanceInfo, nullptr, &instance));
        uint32_t count = 1;
        VkPhysicalDevice physical{};
        SUCCESS(vkEnumeratePhysicalDevices(instance, &count, &physical));
        REQUIRE(physical != nullptr);
        VkPhysicalDeviceVulkan12Features features12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features12};
        vkGetPhysicalDeviceFeatures2(physical, &features);
        REQUIRE(features12.timelineSemaphore && features12.bufferDeviceAddress);
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(physical, &properties);
        REQUIRE(properties.apiVersion == VK_API_VERSION_1_2);

        const float priority = 1;
        VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queueInfo.queueCount = 1; queueInfo.pQueuePriorities = &priority;
        VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        deviceInfo.queueCreateInfoCount = 1; deviceInfo.pQueueCreateInfos = &queueInfo;
        VkDevice device{};
        SUCCESS(vkCreateDevice(physical, &deviceInfo, nullptr, &device));
        VkQueue queue{};
        vkGetDeviceQueue(device, 0, 0, &queue);

        // Resolve the exact API used by Vulkan-Hpp in DriverPipelineCache.
        // Missing dispatch previously crashed the renderer before its first frame.
        const auto createCache = reinterpret_cast<PFN_vkCreatePipelineCache>(vkGetDeviceProcAddr(device, "vkCreatePipelineCache"));
        const auto destroyCache = reinterpret_cast<PFN_vkDestroyPipelineCache>(vkGetDeviceProcAddr(device, "vkDestroyPipelineCache"));
        const auto getCacheData = reinterpret_cast<PFN_vkGetPipelineCacheData>(vkGetDeviceProcAddr(device, "vkGetPipelineCacheData"));
        const auto mergeCaches = reinterpret_cast<PFN_vkMergePipelineCaches>(vkGetDeviceProcAddr(device, "vkMergePipelineCaches"));
        REQUIRE(createCache && destroyCache && getCacheData && mergeCaches);
        VkPipelineCacheCreateInfo cacheInfo{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        VkPipelineCache cache{};
        SUCCESS(createCache(device, &cacheInfo, nullptr, &cache));
        REQUIRE(cache != VK_NULL_HANDLE);
        size_t cacheSize{};
        SUCCESS(getCacheData(device, cache, &cacheSize, nullptr));
        REQUIRE(cacheSize == 32);
        std::array<uint8_t, 40> cacheBytes;
        cacheBytes.fill(0xA5);
        cacheSize = 31;
        REQUIRE(getCacheData(device, cache, &cacheSize, cacheBytes.data()) == VK_INCOMPLETE);
        REQUIRE(cacheSize == 0);
        for (const auto byte : cacheBytes) REQUIRE(byte == 0xA5);
        cacheSize = cacheBytes.size();
        SUCCESS(getCacheData(device, cache, &cacheSize, cacheBytes.data()));
        REQUIRE(cacheSize == 32);
        std::array<uint32_t, 4> cacheHeader{};
        std::memcpy(cacheHeader.data(), cacheBytes.data(), sizeof(cacheHeader));
        REQUIRE(cacheHeader[0] == 32 && cacheHeader[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE);
        REQUIRE(cacheHeader[2] == properties.vendorID && cacheHeader[3] == properties.deviceID);
        REQUIRE(std::memcmp(cacheBytes.data() + 16, properties.pipelineCacheUUID, VK_UUID_SIZE) == 0);
        for (size_t i = cacheSize; i < cacheBytes.size(); ++i) REQUIRE(cacheBytes[i] == 0xA5);
        cacheInfo.initialDataSize = cacheSize;
        cacheInfo.pInitialData = cacheBytes.data();
        VkPipelineCache restoredCache{};
        SUCCESS(createCache(device, &cacheInfo, nullptr, &restoredCache));
        SUCCESS(mergeCaches(device, restoredCache, 1, &cache));
        std::array<uint8_t, 32> restoredBytes{};
        SUCCESS(getCacheData(device, restoredCache, &cacheSize, restoredBytes.data()));
        REQUIRE(std::memcmp(restoredBytes.data(), cacheBytes.data(), restoredBytes.size()) == 0);
        destroyCache(device, restoredCache, nullptr);
        // A cache from an incompatible device starts empty with this device's header.
        cacheBytes[8] ^= 0xFF;
        SUCCESS(createCache(device, &cacheInfo, nullptr, &restoredCache));
        SUCCESS(getCacheData(device, restoredCache, &cacheSize, cacheBytes.data()));
        REQUIRE(std::memcmp(restoredBytes.data(), cacheBytes.data(), restoredBytes.size()) == 0);
        destroyCache(device, restoredCache, nullptr);
        VkDevice otherDevice{};
        SUCCESS(vkCreateDevice(physical, &deviceInfo, nullptr, &otherDevice));
        REQUIRE(getCacheData(otherDevice, cache, &cacheSize, nullptr) == VK_ERROR_INITIALIZATION_FAILED);
        vkDestroyDevice(otherDevice, nullptr);
        destroyCache(device, cache, nullptr);
        destroyCache(device, VK_NULL_HANDLE, nullptr);

        CAMetalLayer* layer = [CAMetalLayer layer];
        VkMetalSurfaceCreateInfoEXT surfaceInfo{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT};
        surfaceInfo.pLayer = layer;
        VkSurfaceKHR surface{};
        SUCCESS(vkCreateMetalSurfaceEXT(instance, &surfaceInfo, nullptr, &surface));
        vkDestroySurfaceKHR(instance, surface, nullptr);

        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
        VkSemaphore semaphore{};
        SUCCESS(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &semaphore));
        uint64_t value{};
        SUCCESS(vkGetSemaphoreCounterValue(device, semaphore, &value));
        REQUIRE(value == 0);
        uint64_t waitValue = 1;
        VkSemaphoreWaitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        waitInfo.semaphoreCount = 1; waitInfo.pSemaphores = &semaphore; waitInfo.pValues = &waitValue;
        REQUIRE(vkWaitSemaphores(device, &waitInfo, 0) == VK_TIMEOUT);

        VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufferInfo.size = 4096;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        VkBuffer buffer{};
        SUCCESS(vkCreateBuffer(device, &bufferInfo, nullptr, &buffer));
        VkMemoryDedicatedRequirements dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        dedicated.prefersDedicatedAllocation = dedicated.requiresDedicatedAllocation = VK_TRUE;
        VkMemoryRequirements2 requirements2{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
        VkBufferMemoryRequirementsInfo2 bufferRequirements{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
        bufferRequirements.buffer = buffer;
        vkGetBufferMemoryRequirements2(device, &bufferRequirements, &requirements2);
        REQUIRE(!dedicated.prefersDedicatedAllocation && !dedicated.requiresDedicatedAllocation);
        const auto& requirements = requirements2.memoryRequirements;
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size + 256; allocation.memoryTypeIndex = 1;
        VkDeviceMemory memory{};
        SUCCESS(vkAllocateMemory(device, &allocation, nullptr, &memory));
        SUCCESS(vkBindBufferMemory(device, buffer, memory, 256));
        VkBufferDeviceAddressInfo addressInfo{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        addressInfo.buffer = buffer;
        const auto address = vkGetBufferDeviceAddress(device, &addressInfo);
        REQUIRE(address != 0);
        {
            std::lock_guard lock(device->mutex);
            REQUIRE(Lumen::MetalVulkan::QueryBufferAddressFromShader(device, buffer) == address);
        }

        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        VkCommandPool pool{};
        SUCCESS(vkCreateCommandPool(device, &poolInfo, nullptr, &pool));
        VkCommandBufferAllocateInfo commandInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        commandInfo.commandPool = pool; commandInfo.commandBufferCount = 1;
        VkCommandBuffer command{};
        SUCCESS(vkAllocateCommandBuffers(device, &commandInfo, &command));
        CheckPhysicalAddressDispatch(device, queue, command, buffer, address);
        CheckDynamicDepthStencil(device, queue, command, buffer);
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        SUCCESS(vkBeginCommandBuffer(command, &begin));
        vkCmdFillBuffer(command, buffer, 0, 4096, 0x1234ABCD);
        VkDependencyInfo barrier{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        barrier.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
        vkCmdPipelineBarrier2(command, &barrier);
        VkMemoryBarrier legacyBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        legacyBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        legacyBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             VK_DEPENDENCY_BY_REGION_BIT, 1, &legacyBarrier, 0, nullptr, 0, nullptr);
        SUCCESS(vkEndCommandBuffer(command));

        // Future timeline wait must not block vkQueueSubmit. The host signal is
        // deliberately issued only after submission has returned.
        uint64_t signalValue = 2;
        VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        timeline.waitSemaphoreValueCount = 1; timeline.pWaitSemaphoreValues = &waitValue;
        timeline.signalSemaphoreValueCount = 1; timeline.pSignalSemaphoreValues = &signalValue;
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, &timeline};
        submit.waitSemaphoreCount = 1; submit.pWaitSemaphores = &semaphore; submit.pWaitDstStageMask = &waitStage;
        submit.commandBufferCount = 1; submit.pCommandBuffers = &command;
        submit.signalSemaphoreCount = 1; submit.pSignalSemaphores = &semaphore;
        SUCCESS(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        signal.semaphore = semaphore; signal.value = 1;
        SUCCESS(vkSignalSemaphore(device, &signal));
        waitValue = 2;
        SUCCESS(vkWaitSemaphores(device, &waitInfo, 5'000'000'000));
        SUCCESS(vkQueueWaitIdle(queue));
        void* mapped{};
        SUCCESS(vkMapMemory(device, memory, 256, 4096, 0, &mapped));
        for (size_t i = 0; i < 1024; ++i) REQUIRE(static_cast<uint32_t*>(mapped)[i] == 0x1234ABCD);
        vkUnmapMemory(device, memory);

        // Dynamic rendering writes a real attachment; verify every pixel through
        // the same GPU-to-host copy contract consumed by the new renderer.
        VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imageInfo.imageType = VK_IMAGE_TYPE_2D; imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        imageInfo.extent = {4, 4, 1}; imageInfo.mipLevels = imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT; imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkImage image{};
        SUCCESS(vkCreateImage(device, &imageInfo, nullptr, &image));
        VkImageMemoryRequirementsInfo2 imageRequirements{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
        imageRequirements.image = image;
        dedicated.requiresDedicatedAllocation = VK_TRUE;
        vkGetImageMemoryRequirements2(device, &imageRequirements, &requirements2);
        REQUIRE(dedicated.prefersDedicatedAllocation && !dedicated.requiresDedicatedAllocation);
        allocation.allocationSize = requirements.size + requirements.alignment; allocation.memoryTypeIndex = 0;
        VkDeviceMemory imageMemory{};
        SUCCESS(vkAllocateMemory(device, &allocation, nullptr, &imageMemory));
        SUCCESS(vkBindImageMemory(device, image, imageMemory, requirements.alignment));
        VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewInfo.image = image; viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D; viewInfo.format = imageInfo.format;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view{};
        SUCCESS(vkCreateImageView(device, &viewInfo, nullptr, &view));
        SUCCESS(vkResetCommandBuffer(command, 0));
        SUCCESS(vkBeginCommandBuffer(command, &begin));
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = view; color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.clearValue.color.float32[0] = 1; color.clearValue.color.float32[3] = 1;
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea.extent = {4, 4}; rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1; rendering.pColorAttachments = &color;
        vkCmdBeginRendering(command, &rendering);
        vkCmdEndRendering(command);
        vkCmdPipelineBarrier2(command, &barrier);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; copy.imageExtent = {4, 4, 1};
        vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
        SUCCESS(vkEndCommandBuffer(command));
        VkSubmitInfo renderSubmit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        renderSubmit.commandBufferCount = 1; renderSubmit.pCommandBuffers = &command;
        SUCCESS(vkQueueSubmit(queue, 1, &renderSubmit, VK_NULL_HANDLE));
        SUCCESS(vkQueueWaitIdle(queue));
        SUCCESS(vkMapMemory(device, memory, 256, 4096, 0, &mapped));
        for (size_t i = 0; i < 16; ++i) REQUIRE(static_cast<uint32_t*>(mapped)[i] == 0xFF0000FF);
        vkUnmapMemory(device, memory);
        REQUIRE(vkGetDeviceProcAddr(device, "vkCmdBeginRenderingKHR") == vkGetDeviceProcAddr(device, "vkCmdBeginRendering"));
        REQUIRE(vkGetDeviceProcAddr(device, "vkWaitSemaphoresKHR") == vkGetDeviceProcAddr(device, "vkWaitSemaphores"));
        vkDestroyImageView(device, view, nullptr);
        vkDestroyImage(device, image, nullptr);
        vkFreeMemory(device, imageMemory, nullptr);

        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        vkDestroySemaphore(device, semaphore, nullptr);
        CheckMeshCapabilities(physical, device, deviceInfo);
        vkDestroyDevice(device, nullptr);
        vkDestroyInstance(instance, nullptr);
        std::puts("native Metal pipeline cache lifecycle, timeline/future-wait, BDA/macOS12 address path, fill, sync2, dynamic rendering pixels and extension aliases: PASS");
    }
}
