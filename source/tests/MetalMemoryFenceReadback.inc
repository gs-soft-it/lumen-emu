// SPDX-License-Identifier: GPL-2.0-only
#include <spirv_msl.hpp>

static void CheckMemoryFences(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    if (@available(macOS 15.0, iOS 18.0, *)) {
        if (![device supportsFamily:MTLGPUFamilyApple1]) return;
        const auto compile = [&](EShLanguage stage, spv::ExecutionModel model, const char* glsl) {
            spirv_cross::CompilerMSL compiler(CompileSource(glsl, stage));
            auto options = compiler.get_msl_options();
            options.set_msl_version(3, 2);
            options.platform = spirv_cross::CompilerMSL::Options::macOS;
            compiler.set_msl_options(options);
            const auto source = compiler.compile();
            // A divergent rendezvous may hang. Verify the lowered operations
            // before allowing any generated code to execute on the device.
            const auto fence = source.find("atomic_thread_fence(");
            const auto rendezvous = source.find("threadgroup_barrier(");
            if (model != spv::ExecutionModelVertex) {
                CHECK(fence != std::string::npos && source.find("atomic_thread_fence(", fence + 1) == std::string::npos);
                if (model == spv::ExecutionModelGLCompute) {
                    CHECK(rendezvous != std::string::npos && rendezvous > fence &&
                          source.find("threadgroup_barrier(", rendezvous + 1) == std::string::npos);
                } else {
                    CHECK(rendezvous == std::string::npos);
                }
            }
            auto nativeOptions = [MTLCompileOptions new];
            nativeOptions.languageVersion = MTLLanguageVersion3_2;
            NSError* error = nil;
            auto library = [device newLibraryWithSource:@(source.c_str()) options:nativeOptions error:&error];
            if (library == nil) std::fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
            CHECK(library != nil);
            const auto entry = compiler.get_cleansed_entry_point_name("main", model);
            auto function = [library newFunctionWithName:@(entry.c_str())];
            CHECK(function != nil);
            return function;
        };
        const auto cs = compile(EShLangCompute, spv::ExecutionModelGLCompute, R"(#version 450
layout(local_size_x=32) in;
layout(set=0,binding=0,std430) buffer Values { uint v[]; } result;
shared uint lanes[32];
void main() {
    uint lane = gl_LocalInvocationIndex;
    lanes[lane] = lane + 7u;
    if ((lane & 1u) == 0u) {
        atomicAdd(result.v[lane], lane + 1u);
        memoryBarrierBuffer();
    }
    barrier();
    result.v[32u + lane] = lanes[31u - lane];
})");
        const auto vs = compile(EShLangVertex, spv::ExecutionModelVertex, R"(#version 450
void main() {
    const vec2 vertices[3] = vec2[](vec2(-1,-1), vec2(3,-1), vec2(-1,3));
    gl_Position = vec4(vertices[gl_VertexIndex], 0, 1);
})");
        const auto ps = compile(EShLangFragment, spv::ExecutionModelFragment, R"(#version 450
layout(set=0,binding=0,std430) buffer Values { uint v[]; } result;
layout(location=0) out vec4 color;
void main() {
    uint pixel = uint(gl_FragCoord.x);
    if ((pixel & 1u) != 0u) {
        atomicAdd(result.v[64u + pixel], 10u);
        memoryBarrierBuffer();
        atomicAdd(result.v[64u + pixel], 3u);
    }
    color = vec4(1);
})");
        NSError* error = nil;
        auto compute = [device newComputePipelineStateWithFunction:cs error:&error];
        CHECK(compute != nil);
        auto descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = vs;
        descriptor.fragmentFunction = ps;
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        auto raster = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        CHECK(raster != nil);
        std::array<uint32_t, 72> zeros{};
        auto output = [device newBufferWithBytes:zeros.data() length:sizeof(zeros) options:MTLResourceStorageModeShared];
        auto textureInfo = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                              width:8 height:1 mipmapped:NO];
        textureInfo.usage = MTLTextureUsageRenderTarget;
        auto texture = [device newTextureWithDescriptor:textureInfo];
        auto command = [queue commandBuffer];
        auto computeEncoder = [command computeCommandEncoder];
        [computeEncoder setComputePipelineState:compute];
        [computeEncoder setBuffer:output offset:0 atIndex:0];
        [computeEncoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [computeEncoder endEncoding];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionDontCare;
        auto render = [command renderCommandEncoderWithDescriptor:pass];
        [render setRenderPipelineState:raster];
        [render setFragmentBuffer:output offset:0 atIndex:0];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [render endEncoding];
        [command commit];
        [command waitUntilCompleted];
        CHECK(command.status == MTLCommandBufferStatusCompleted);
        const auto* actual = static_cast<const uint32_t*>(output.contents);
        for (uint32_t i = 0; i < 32; ++i) {
            CHECK(actual[i] == (i % 2 == 0 ? i + 1 : 0));
            CHECK(actual[32 + i] == 38 - i);
        }
        for (uint32_t i = 0; i < 8; ++i) CHECK(actual[64 + i] == (i % 2 == 1 ? 13 : 0));
        std::puts("PASS per-invocation Metal 3.2 fences in divergent compute and fragment paths, uniform workgroup rendezvous");
    }
}
