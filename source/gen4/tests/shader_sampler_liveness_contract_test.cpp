// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include "common/serdes.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/recompiler.h"

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::set<u32> SamplerBindings(std::span<const u32> words) {
    u32 sampler_type = 0, sampler_pointer = 0;
    std::map<u32, u32> bindings;
    std::set<u32> declared, loaded;
    for (size_t i = 5; i < words.size();) {
        const u32 count = words[i] >> 16;
        Require(count && count <= words.size() - i, "Invalid SPIR-V instruction");
        const auto op = static_cast<spv::Op>(words[i] & 0xffff);
        if (op == spv::Op::OpTypeSampler) sampler_type = words[i + 1];
        if (op == spv::Op::OpTypePointer && words[i + 3] == sampler_type)
            sampler_pointer = words[i + 1];
        if (op == spv::Op::OpDecorate && words[i + 2] == u32(spv::Decoration::Binding))
            bindings.emplace(words[i + 1], words[i + 3]);
        if (op == spv::Op::OpVariable && words[i + 1] == sampler_pointer)
            declared.insert(bindings.at(words[i + 2]));
        if (op == spv::Op::OpLoad && words[i + 1] == sampler_type)
            loaded.insert(bindings.at(words[i + 3]));
        i += count;
    }
    Require(declared == loaded, "Declared sampler has no load");
    return declared;
}

enum class Query { None, FirstSampler, SecondSampler, Standalone };

void Check(Query query, const std::filesystem::path& output) {
    using namespace Shader;
    // Both samples use image s[0:7]. The sample with sampler s[8:11] writes
    // v4, which is never read. The second writes v5 using s[12:15].
    const bool standalone = query == Query::Standalone;
    std::vector<u32> code{0xbeeb03ff, 0};
    if (!standalone) {
        code.insert(code.end(), {0xf0900100, 0x00400400, 0xf0900100, 0x00600500});
    }
    if (query != Query::None) {
        const u32 ssamp = query == Query::FirstSampler ? 2 : 3;
        code.insert(code.end(), {0xf1800100, (ssamp << 21) | 0x600});
    }
    const u32 red = standalone ? 6 : 5;
    const u32 green = query == Query::None ? 5 : 6;
    code.insert(code.end(), {0xf8000003, (green << 8) | red, 0xbf810000});
    std::array<u32, 16> user_data{};
    const auto image = AmdGpu::Image::Null(false);
    std::memcpy(user_data.data(), &image, sizeof(image));
    if (query != Query::FirstSampler) user_data[10] = 3u << 26; // Reserved MIP_FILTER in s[8:11].
    const ShaderParams params{.user_data = user_data, .code = code, .hash = 0x4c495645};
    Info info{Stage::Fragment, LogicalStage::Fragment, params};
    RuntimeInfo runtime{};
    runtime.Initialize(Stage::Fragment);
    runtime.num_allocated_vgprs = 8;
    runtime.num_user_data = 16;
    runtime.fs_info.color_buffers[0].export_format = AmdGpu::ShaderExportFormat::ABGR_32;
    runtime.fs_info.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;
    Profile profile{};
    profile.supported_spirv = 0x00010500;
    profile.subgroup_size = 64;
    profile.max_ubo_size = 16384;
    profile.max_shared_memory_size = 32768;
    Pools pools;
    auto program = TranslateProgram(code, pools, info, runtime, profile);
    Require(!info.translation_failed && info.samplers.size() == (standalone ? 1 : 2),
            "Sampler discovery failed");
    const bool first_used = standalone || query == Query::FirstSampler;
    Require(info.IsSamplerUsed(0) == first_used && (standalone || info.IsSamplerUsed(1)),
            "Incorrect final sampler usage");
    Require(info.samplers[0].sharp_fetch.offsets[0] == (standalone ? 12 : 8),
            "Standalone IMAGE_GET_LOD lost its SSAMP register");

    Backend::Bindings bindings{};
    const auto words = Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    // Binding 0 is the sampled image. Samplers retain bindings 1 and 2.
    Require(bindings.unified == 1 + info.samplers.size(), "Sampler hole shifted following stage bindings");
    std::set<u32> expected;
    if (first_used) expected.insert(1);
    if (!standalone) expected.insert(2);
    Require(SamplerBindings(words) == expected,
            "Sampler declaration/load does not match the original binding");
    if (!output.empty()) {
        std::filesystem::create_directories(output);
        const std::array filenames{"sample.spv", "query-first.spv", "query-second.spv", "query-only.spv"};
        std::ofstream file(output / filenames[std::size_t(query)], std::ios::binary);
        file.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(u32));
        Require(bool(file), "Could not save sampler SPIR-V");
    }

    Serialization::Archive archive;
    info.external_sampler_usage = true;
    Require(info.IsSamplerUsed(0), "An external shader lost access to an original layout slot");
    info.Serialize(archive);
    Serialization::Archive reader{archive.TakeOff()};
    Info loaded;
    Require(loaded.Deserialize(reader) && loaded.sampler_usage == info.sampler_usage &&
                loaded.IsSamplerUsed(0) == first_used && (standalone || loaded.IsSamplerUsed(1)),
            "Disk metadata lost the sampler usage");
}
} // namespace

int main(int argc, char** argv) {
    std::filesystem::path output;
    if (argc == 3 && std::string_view(argv[1]) == "--output-dir") output = argv[2];
    else if (argc != 1) return 2;
    try {
        for (const auto query : {Query::None, Query::FirstSampler, Query::SecondSampler, Query::Standalone}) {
            Check(query, output);
        }
        std::puts("Sampler liveness PASS: unused and live samples, both LOD query slots, standalone query, disk metadata");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Sampler liveness FAIL: %s\n", error.what());
        return 1;
    }
}
