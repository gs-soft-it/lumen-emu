// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/recompiler.h"
#include "video_core/amdgpu/resource.h"

namespace {
void Require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
struct Case {
    const char* name;
    u16 swizzle;
    bool constant_lane;
    bool shuffle_supported{true};
    u32 subgroup_size{32};
};
constexpr std::array Cases{
    Case{"bitmask-xor16", 0x401f, false},
    Case{"quad-reverse", 0x801b, false},
    Case{"quad-identity", 0x80e4, false},
    Case{"constant-lane7", 0, true},
    Case{"bitmask-fallback32", 0x401f, false, false, 32},
    Case{"bitmask-fallback64", 0x401f, false, false, 64},
};

std::vector<u32> Compile(const Case& test) {
    // v0 is the real compute local invocation ID from the GCN prologue.
    // DS_SWIZZLE or V_READLANE reads v0; BUFFER_STORE_DWORD exports the result
    // at index v0 through an ordinary descriptor, keeping it live end-to-end.
    std::vector<u32> code{0xbeeb03ff, 0}; // s_mov_b32 vcc_hi, 0
    if (test.constant_lane) {
        code.push_back((1u << 25) | (4u << 17) | (135u << 9) | 256u); // v_readlane_b32 s4,v0,7
        code.push_back(0x7e060204); // v_mov_b32 v3,s4
    } else {
        code.push_back(0xd8000000 | (53u << 18) | test.swizzle); // ds_swizzle_b32 v3,v0
        code.push_back(3u << 24);
    }
    code.push_back(0xe0000000 | (28u << 18) | (1u << 13)); // buffer_store_dword v3,v0,s[0:3],0 idxen
    code.push_back(0x80000300);
    code.push_back(0xbf810000); // s_endpgm
    AmdGpu::Buffer output{};
    output.base_address = 0x1000; // Descriptor identity only; fixture never dereferences guest memory.
    output.stride = sizeof(u32);
    output.num_records = 64;
    const auto descriptor = std::bit_cast<std::array<u32, 4>>(output);
    std::array<u32, 16> user_data{};
    std::copy(descriptor.begin(), descriptor.end(), user_data.begin());
    Shader::ShaderParams params{.user_data = user_data, .code = code, .hash = 0x4c414e45434f4e54ULL};
    Shader::Info info{Shader::Stage::Compute, Shader::LogicalStage::Compute, params};
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(Shader::Stage::Compute);
    runtime.num_allocated_vgprs = 4;
    runtime.num_user_data = 4;
    runtime.cs_info.workgroup_size = {64, 1, 1};
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010500;
    profile.subgroup_size = test.subgroup_size;
    profile.supports_group_shuffle = test.shuffle_supported;
    profile.max_ubo_size = 16384;
    profile.max_shared_memory_size = 32768;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    profile.support_fp32_denorm_flush = true;
    Shader::Pools pools;
    auto program = Shader::TranslateProgram(code, pools, info, runtime, profile);
    Require(!info.translation_failed, "Real GCN translation failed");
    Require(info.buffers.size() == 1 && info.buffers.front().is_written,
            "Real GCN output buffer was not retained");
    Shader::Backend::Bindings bindings{};
    return Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

void Inspect(const std::vector<u32>& words, const Case& test) {
    std::map<u32, u32> constants;
    std::set<spv::Capability> capabilities;
    unsigned broadcast{}, shuffle{}, quad{}, stores{};
    for (std::size_t offset = 5; offset < words.size();) {
        const auto* w = words.data() + offset;
        const u32 count = w[0] >> 16;
        Require(count != 0 && count <= words.size() - offset, "Malformed production SPIR-V");
        switch (spv::Op(w[0] & 0xffff)) {
        case spv::Op::OpCapability: capabilities.insert(spv::Capability(w[1])); break;
        case spv::Op::OpConstant: if (count == 4) constants[w[2]] = w[3]; break;
        case spv::Op::OpGroupNonUniformBroadcast:
            ++broadcast;
            Require(constants.contains(w[5]),
                    "Nonconstant per-lane ID incorrectly lowered to subgroup Broadcast");
            break;
        case spv::Op::OpGroupNonUniformQuadBroadcast:
            ++quad;
            Require(constants.contains(w[5]) && constants.at(w[5]) < 4,
                    "Per-lane quad permutation incorrectly lowered to dynamic QuadBroadcast");
            break;
        case spv::Op::OpGroupNonUniformShuffle: ++shuffle; break;
        case spv::Op::OpStore: ++stores; break;
        default: break;
        }
        offset += count;
    }
    Require(stores == 1, "GCN result must reach exactly one real buffer store");
    if (test.constant_lane) Require(broadcast == 1 && shuffle == 0 && quad == 0,
                                   "Constant ReadLane lost its valid broadcast path");
    else if (test.swizzle & 0x8000) Require(quad == 4 && shuffle == 0,
                                         "Dynamic quad permutation must preserve quad broadcasts");
    else if (test.shuffle_supported)
        Require(shuffle == 1 && capabilities.contains(spv::Capability::GroupNonUniformShuffle),
                "Per-lane DS_SWIZZLE requires a shuffle with its capability");
    else Require(shuffle == 0 && broadcast == test.subgroup_size &&
                     !capabilities.contains(spv::Capability::GroupNonUniformShuffle),
                 "Unsupported Shuffle must use valid constant broadcasts at the actual width");
}

void Validate(const std::filesystem::path& executable, const std::filesystem::path& module) {
    const auto child = fork();
    Require(child >= 0, "Cannot start spirv-val");
    if (child == 0) {
        execl(executable.c_str(), executable.c_str(), "--target-env", "vulkan1.3",
              module.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    int status{}; pid_t result;
    do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
    Require(result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "spirv-val rejected production module");
}
} // namespace

int main(int argc, char** argv) {
    try {
        std::filesystem::path output, validator;
        for (int i = 1; i < argc; ++i) {
            const std::string_view option{argv[i]};
            Require(i + 1 < argc, "Expected option value");
            if (option == "--output-dir") output = argv[++i];
            else if (option == "--spirv-val") validator = argv[++i];
            else Require(false, "Unknown lane test option");
        }
        Require(validator.empty() || !output.empty(), "Validation requires output directory");
        if (!output.empty()) std::filesystem::create_directories(output);
        unsigned failures{};
        for (const auto& test : Cases) {
            const auto words = Compile(test);
            if (!output.empty()) {
                const auto path = output / (std::string{test.name} + ".spv");
                std::ofstream stream(path, std::ios::binary);
                stream.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(u32));
                stream.close();
                Require(bool(stream), "Cannot write module");
                if (!validator.empty()) Validate(validator, path);
            }
            try { Inspect(words, test); std::printf("Lane contract %s PASS actual-GCN=1 buffer-store=1\n", test.name); }
            catch (const std::exception& error) {
                ++failures; std::fprintf(stderr, "Lane contract %s FAIL: %s\n", test.name, error.what());
            }
        }
        return failures == 0 ? 0 : 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Lane contract FAIL: %s\n", error.what()); return 1;
    }
}
