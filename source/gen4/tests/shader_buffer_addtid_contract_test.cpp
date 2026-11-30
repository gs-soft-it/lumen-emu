// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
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
    Shader::Stage stage;
    Shader::LogicalStage logical;
    bool swizzle{};
    bool idxen{true};
    u32 stride{16};
    bool add_tid{true};
    bool lane_supported{true};
    bool reject{};
};
constexpr std::array Cases{
    Case{"compute-linear", Shader::Stage::Compute, Shader::LogicalStage::Compute},
    Case{"vertex-linear", Shader::Stage::Vertex, Shader::LogicalStage::Vertex},
    Case{"fragment-linear", Shader::Stage::Fragment, Shader::LogicalStage::Fragment},
    Case{"vertex-swizzle", Shader::Stage::Vertex, Shader::LogicalStage::Vertex, true},
    Case{"fragment-swizzle", Shader::Stage::Fragment, Shader::LogicalStage::Fragment, true},
    Case{"fragment-no-vindex", Shader::Stage::Fragment, Shader::LogicalStage::Fragment, false, false},
    Case{"vertex-zero-stride", Shader::Stage::Vertex, Shader::LogicalStage::Vertex,
         false, true, 0, true, false},
    Case{"vertex-no-addtid", Shader::Stage::Vertex, Shader::LogicalStage::Vertex,
         true, true, 16, false, false},
    Case{"unsupported-vertex", Shader::Stage::Vertex, Shader::LogicalStage::Vertex,
         false, true, 16, true, false, true},
    Case{"unsupported-compute", Shader::Stage::Compute, Shader::LogicalStage::Compute,
         false, true, 16, true, false, true},
};

u32 Evaluate(Shader::IR::Value value, u32 lane) {
    value = value.Resolve();
    if (value.IsImmediate()) return value.U32();
    const auto* inst = value.Inst();
    const auto arg = [&](unsigned i) { return Evaluate(inst->Arg(i), lane); };
    using enum Shader::IR::Opcode;
    switch (inst->GetOpcode()) {
    case LaneId: return lane;
    case IAdd32: return arg(0) + arg(1);
    case IMul32: return arg(0) * arg(1);
    case UDiv32: return arg(0) / arg(1);
    case UMod32: return arg(0) % arg(1);
    case ShiftRightLogical32: return arg(0) >> arg(1);
    case ShiftLeftLogical32: return arg(0) << arg(1);
    case BitwiseAnd32: return arg(0) & arg(1);
    default: throw std::runtime_error("Unexpected production address opcode");
    }
}

std::vector<u32> Compile(const Case& test) {
    // Actual GCN: index v0=3, data v1=7, BUFFER_STORE_DWORD, end.
    // A constant VGPR index makes any vertex/local ID substitution observable.
    const std::array<u32, 7> code{
        0xbeeb03ff, 0, 0x7e000283, 0x7e020287,
        0xe0000000 | (28u << 18) | (u32(test.idxen) << 13), 0x80000100, 0xbf810000};
    AmdGpu::Buffer buffer{};
    buffer.base_address = 0x1000; // Descriptor identity; never dereferenced.
    buffer.stride = test.stride;
    buffer.num_records = 4096;
    buffer.add_tid_enable = test.add_tid;
    buffer.swizzle_enable = test.swizzle;
    buffer.index_stride = 1; // Sixteen indices per block.
    buffer.element_size = 1; // Four bytes per element.
    std::array<u32, 16> user_data{};
    const auto descriptor = std::bit_cast<std::array<u32, 4>>(buffer);
    std::copy(descriptor.begin(), descriptor.end(), user_data.begin());
    Shader::ShaderParams params{.user_data = user_data, .code = code,
                                .hash = 0x4144445449445445ULL};
    Shader::Info info{test.stage, test.logical, params};
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(test.stage);
    runtime.num_allocated_vgprs = 4;
    runtime.num_user_data = 4;
    if (test.logical == Shader::LogicalStage::Compute) runtime.cs_info.workgroup_size = {64, 1, 1};
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010500;
    profile.subgroup_size = 64;
    profile.supports_subgroup_lane = test.lane_supported;
    profile.max_ubo_size = 16384;
    profile.max_shared_memory_size = 32768;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    profile.support_float64 = true;
    profile.support_fp32_denorm_flush = true;
    Shader::Pools pools;
    auto program = Shader::TranslateProgram(code, pools, info, runtime, profile);
    Require(!info.translation_failed, "Real GCN translation failed");
    const bool needs_lane = test.add_tid && (test.swizzle || test.stride != 0);
    Require(info.uses_lane_id == needs_lane, "Lane builtin admission differs from address dependence");
    unsigned stores{};
    for (const auto* block : program.blocks) {
        for (const auto& inst : *block) {
            if (inst.GetOpcode() != Shader::IR::Opcode::StoreBufferU32) continue;
            ++stores;
            for (u32 lane = 0; lane != 64; ++lane) {
                // AMD buffer equation: add wave thread_id[5:0] to index before swizzle.
                const u32 index = (test.idxen ? 3 : 0) + (test.add_tid ? lane & 63 : 0);
                const u32 bytes = test.swizzle
                    ? (index / 16 * test.stride) * 16 + (index % 16) * 4
                    : index * test.stride;
                Require(Evaluate(inst.Arg(1), lane) == bytes / 4,
                        "GCN buffer address differs from independent lane/swizzle oracle");
            }
        }
    }
    Require(stores == 1, "Real GCN buffer output was lost");
    Shader::Backend::Bindings bindings{};
    return Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

void Inspect(const std::vector<u32>& words, const Case& test) {
    bool lane{}, basic{};
    u32 lane_variable{};
    std::set<u32> flat_variables;
    for (std::size_t offset = 5; offset < words.size();) {
        const auto* w = words.data() + offset;
        const u32 count = w[0] >> 16;
        Require(count && count <= words.size() - offset, "Malformed production SPIR-V");
        if (spv::Op(w[0] & 0xffff) == spv::Op::OpDecorate && count == 4 &&
            w[2] == u32(spv::Decoration::BuiltIn) &&
            w[3] == u32(spv::BuiltIn::SubgroupLocalInvocationId)) {
            lane = true;
            lane_variable = w[1];
        }
        if (spv::Op(w[0] & 0xffff) == spv::Op::OpDecorate && count == 3 &&
            w[2] == u32(spv::Decoration::Flat)) flat_variables.insert(w[1]);
        if (spv::Op(w[0] & 0xffff) == spv::Op::OpCapability &&
            w[1] == u32(spv::Capability::GroupNonUniform)) basic = true;
        offset += count;
    }
    const bool needs_lane = test.add_tid && (test.swizzle || test.stride != 0);
    Require(lane == needs_lane && basic == needs_lane,
            "SPIR-V subgroup builtin/capability does not match address use");
    if (needs_lane) Require(flat_variables.contains(lane_variable) ==
                               (test.logical == Shader::LogicalStage::Fragment),
                           "Subgroup lane Flat decoration is only valid for fragment inputs");
}
void Validate(const std::filesystem::path& validator, const std::filesystem::path& module) {
    const auto child = fork();
    Require(child >= 0, "Cannot start spirv-val");
    if (child == 0) {
        execl(validator.c_str(), validator.c_str(), "--target-env", "vulkan1.3",
              module.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    int status{};
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    Require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "spirv-val rejected production module");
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
            else Require(false, "Unknown ADD_TID test option");
        }
        Require(validator.empty() || !output.empty(), "Validation requires output directory");
        if (!output.empty()) std::filesystem::create_directories(output);
        unsigned failures{};
        for (const auto& test : Cases) {
            std::fflush(nullptr);
            // Production assertions terminate the process. Isolate each CPU-only case;
            // rejected modules never reach EmitSPIRV or a GPU.
            const auto child = fork();
            Require(child >= 0, "Cannot isolate compiler case");
            if (child == 0) {
                try {
                    const auto words = Compile(test);
                    Inspect(words, test);
                    if (!output.empty()) {
                        const auto path = output / (std::string{test.name} + ".spv");
                        std::ofstream stream(path, std::ios::binary);
                        stream.write(reinterpret_cast<const char*>(words.data()), words.size() * 4);
                        stream.close();
                        Require(bool(stream), "Cannot write module");
                        if (!validator.empty()) Validate(validator, path);
                    }
                    _exit(0);
                } catch (const std::exception& error) {
                    std::fprintf(stderr, "%s: %s\n", test.name, error.what());
                    _exit(1);
                }
            }
            int status{};
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            const bool passed = test.reject
                ? WIFSIGNALED(status) && WTERMSIG(status) == SIGTRAP
                : WIFEXITED(status) && WEXITSTATUS(status) == 0;
            std::printf("ADD_TID %s %s actual-GCN=1 expected-rejection=%u status=%d\n",
                        test.name, passed ? "PASS" : "FAIL", test.reject, status);
            failures += !passed;
        }
        return failures ? 1 : 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "ADD_TID contract FAIL: %s\n", error.what());
        return 1;
    }
}
