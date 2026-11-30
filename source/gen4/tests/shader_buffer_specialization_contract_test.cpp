// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <stdexcept>
#include "common/serdes.h"
#include "shader_recompiler/specialization.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void SetDescriptor(Shader::Info& info, const AmdGpu::Buffer& sharp) {
    const auto words = std::bit_cast<std::array<u32, 4>>(sharp);
    info.flattened_ud_buf.assign(words.begin(), words.end());
}

Shader::StageSpecialization Specialize(const Shader::Info& info) {
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(info.stage);
    Shader::Profile profile{};
    profile.max_ubo_size = 16384;
    return Shader::StageSpecialization{info, runtime, profile, {}};
}

Shader::StageSpecialization RoundTrip(const Shader::StageSpecialization& source) {
    Serialization::Archive output;
    source.Serialize(output);
    Serialization::Archive input{output.TakeOff()};
    Shader::StageSpecialization restored;
    Require(restored.Deserialize(input) && input.IsEoS(), "Specialization archive failed roundtrip");
    // Production LoadPipelineStage restores the owner pointer after metadata load.
    restored.info = source.info;
    return restored;
}

void Check(Shader::Stage stage, Shader::LogicalStage logical, bool formatted, bool swizzled) {
    Vulkan::Program program;
    auto& info = program.info;
    info.stage = stage;
    info.l_stage = logical;
    Shader::BufferResource resource{};
    resource.used_types = Shader::IR::Type::U32;
    resource.is_formatted = formatted;
    resource.sharp_fetch.load_mask = 0xf;
    resource.sharp_fetch.offsets = {0, 1, 2, 3};
    info.buffers.push_back(resource);
    AmdGpu::Buffer sharp{};
    sharp.base_address = 0x1000; // Descriptor value only; this fixture never accesses guest memory.
    sharp.stride = 16;
    sharp.num_records = 128;
    sharp.data_format = u32(AmdGpu::DataFormat::Format32);
    sharp.num_format = u32(AmdGpu::NumberFormat::Uint);
    sharp.swizzle_enable = swizzled;
    sharp.index_stride = 2;
    sharp.element_size = 1;
    SetDescriptor(info, sharp);
    auto off = Specialize(info);
    Require(off.buffers.size() == 1 && off.bitset[0], "Descriptor was not specialized");
    program.AddPermut({}, Shader::StageSpecialization{off});

    sharp.add_tid_enable = 1;
    SetDescriptor(info, sharp);
    auto on = Specialize(info);
    Require(!(off == on) && !(on == off),
            "add_tid_enable toggle aliases the previous shader specialization");
    // Use the exact production Program list and lookup projection. A missing
    // identity bit would select the old address arithmetic without recompiling.
    Require(std::ranges::find(program.modules, on, &Vulkan::Program::Module::spec) ==
                program.modules.end(),
            "add_tid_enable toggle reused the old cached module permutation");
    program.AddPermut({}, Shader::StageSpecialization{on});
    for (u32 round = 0; round < 6; ++round) {
        const bool enable = (round & 1) != 0;
        sharp.add_tid_enable = enable;
        // The address is dynamic descriptor data, not a shader specialization.
        sharp.base_address += 0x1000;
        SetDescriptor(info, sharp);
        const auto current = Specialize(info);
        const auto match = std::ranges::find(program.modules, current, &Vulkan::Program::Module::spec);
        Require(match != program.modules.end() && std::distance(program.modules.begin(), match) == enable,
                "Alternating descriptor variants lost stable permutation identity");
    }
    const auto restored_off = RoundTrip(off);
    const auto restored_on = RoundTrip(on);
    Require(restored_off == off && restored_on == on && !(restored_off == restored_on) &&
                !(restored_on == restored_off),
            "Serialized buffer specialization lost the thread-ID addressing distinction");
    Require(restored_off.buffers[0].stride == 16 && restored_on.buffers[0].stride == 16 &&
                restored_on.buffers[0].swizzle_enable == swizzled &&
                restored_on.buffers[0].is_formatted == formatted,
            "Thread-ID identity changed adjacent buffer specialization fields");
}
} // namespace

int main() {
    unsigned failures{};
    for (bool vertex : {false, true}) {
        for (bool formatted : {false, true}) {
            for (bool swizzled : {false, true}) {
                try {
                    Check(vertex ? Shader::Stage::Vertex : Shader::Stage::Compute,
                          vertex ? Shader::LogicalStage::Vertex : Shader::LogicalStage::Compute,
                          formatted, swizzled);
                    std::printf("Buffer specialization stage=%s formatted=%d swizzled=%d PASS "
                                "toggle=distinct reuse=stable archive=preserved\n",
                                vertex ? "vertex" : "compute", formatted, swizzled);
                } catch (const std::exception& error) {
                    ++failures;
                    std::fprintf(stderr, "Buffer specialization stage=%s formatted=%d swizzled=%d FAIL: %s\n",
                                 vertex ? "vertex" : "compute", formatted, swizzled, error.what());
                }
            }
        }
    }
    std::printf("Buffer specialization cases=8 failures=%u bytes=%zu GPU_submissions=0\n",
                failures, sizeof(Shader::BufferSpecialization));
    return failures ? 1 : 0;
}
