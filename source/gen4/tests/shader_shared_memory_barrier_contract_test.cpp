// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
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

namespace {
// Actual GCN: initialize address/data, store LDS, synchronize, load it,
// store the loaded value at another LDS address, then synchronize again.
// The second write keeps the read live through the production optimizer.
constexpr std::array<u32, 13> Code{
    0xbeeb03ff, 0,                 // s_mov_b32 vcc_hi, 0
    0x7e000280,                    // v_mov_b32 v0, 0
    0x7e020281,                    // v_mov_b32 v1, 1
    0xd8340000, 0x00000100,       // ds_write_b32 v0, v1
    0xbf8a0000,                    // s_barrier
    0xd8d80000, 0x02000000,       // ds_read_b32 v2, v0
    0xd8340004, 0x00000200,       // ds_write_b32 v0, v2 offset:4
    0xbf8a0000,                    // s_barrier
    0xbf810000};                   // s_endpgm
constexpr std::array<u32, 16> UserData{};

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<u32> Compile(bool spill) {
    Shader::ShaderParams params{.user_data = UserData, .code = Code, .hash = 0x4c445342415252ULL};
    Shader::Info info{Shader::Stage::Compute, Shader::LogicalStage::Compute, params};
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(Shader::Stage::Compute);
    runtime.num_allocated_vgprs = 4;
    runtime.cs_info.workgroup_size = {1, 1, 1};
    runtime.cs_info.shared_memory_size = 512;
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010500;
    profile.max_ubo_size = 16384;
    profile.max_shared_memory_size = spill ? 256 : 32768;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    profile.support_float64 = true;
    profile.support_fp32_denorm_flush = true;
    Shader::Pools pools;
    auto program = Shader::TranslateProgram(Code, pools, info, runtime, profile);
    Require(!info.translation_failed, "GCN translation failed");
    const bool has_spill = std::ranges::any_of(info.buffers, [](const auto& buffer) {
        return buffer.buffer_type == Shader::BufferType::SharedMemory;
    });
    Require(has_spill == spill, "Production shared-memory lowering selected the wrong storage");
    Shader::Backend::Bindings bindings{};
    return Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

void Inspect(std::span<const u32> words, bool spill) {
    std::map<u32, u32> constants;
    std::map<u32, spv::StorageClass> pointer_storage, value_storage;
    u32 barriers{}, loads{}, stores{};
    const auto storage = spill ? spv::StorageClass::StorageBuffer : spv::StorageClass::Workgroup;
    for (std::size_t cursor = 5; cursor < words.size();) {
        const auto count = words[cursor] >> 16;
        Require(count != 0 && cursor + count <= words.size(), "Malformed production SPIR-V");
        const auto* w = words.data() + cursor;
        switch (static_cast<spv::Op>(w[0] & 0xffff)) {
        case spv::Op::OpConstant:
            if (count == 4) constants[w[2]] = w[3];
            break;
        case spv::Op::OpTypePointer:
            pointer_storage[w[1]] = static_cast<spv::StorageClass>(w[2]);
            break;
        case spv::Op::OpVariable:
            value_storage[w[2]] = pointer_storage.at(w[1]);
            break;
        case spv::Op::OpAccessChain:
            value_storage[w[2]] = pointer_storage.at(w[1]);
            break;
        case spv::Op::OpLoad:
            loads += value_storage.at(w[3]) == storage;
            break;
        case spv::Op::OpStore:
            stores += value_storage.at(w[1]) == storage;
            break;
        case spv::Op::OpControlBarrier: {
            ++barriers;
            Require(constants.at(w[1]) == u32(spv::Scope::Workgroup) &&
                        constants.at(w[2]) == u32(spv::Scope::Workgroup),
                    "LDS barrier changed execution or memory scope");
            const auto semantics = constants.at(w[3]);
            Require((semantics & u32(spv::MemorySemanticsMask::AcquireRelease)) != 0,
                    "LDS barrier lost acquire/release ordering");
            const auto required = spill ? spv::MemorySemanticsMask::UniformMemory
                                        : spv::MemorySemanticsMask::WorkgroupMemory;
            Require((semantics & u32(required)) != 0,
                    "LDS barrier does not order the storage class used by its loads/stores");
            Require(spill || !(semantics & u32(spv::MemorySemanticsMask::UniformMemory)),
                    "Native LDS barrier unnecessarily orders storage buffers");
            break;
        }
        default:
            break;
        }
        cursor += count;
    }
    Require(barriers == 2 && loads >= 1 && stores == 2,
            "GCN shared-memory load/store/barrier sequence was not preserved");
}

void Validate(const std::filesystem::path& executable, const std::filesystem::path& module) {
    const auto child = fork();
    Require(child >= 0, "Cannot start spirv-val");
    if (child == 0) {
        execl(executable.c_str(), executable.c_str(), "--target-env", "vulkan1.3",
              module.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    int status{};
    pid_t result;
    do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
    Require(result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "spirv-val rejected the production shader");
}
} // namespace

int main(int argc, char** argv) {
    try {
        std::filesystem::path validator, output;
        for (int i = 1; i < argc; ++i) {
            const std::string_view option{argv[i]};
            Require(i + 1 < argc, "Expected an option value");
            if (option == "--spirv-val") validator = argv[++i];
            else if (option == "--output-dir") output = argv[++i];
            else Require(false, "Unknown shared-memory barrier test option");
        }
        Require(validator.empty() || !output.empty(), "Validation requires an output directory");
        if (!output.empty()) std::filesystem::create_directories(output);
        for (const bool spill : {false, true}) {
            const auto words = Compile(spill);
            const auto name = spill ? "spilled-lds" : "native-lds";
            if (!output.empty()) {
                const auto path = output / (std::string{name} + ".spv");
                std::ofstream file(path, std::ios::binary);
                file.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(u32));
                file.close();
                Require(bool(file), "Cannot write production SPIR-V");
                if (!validator.empty()) Validate(validator, path);
            }
            Inspect(words, spill);
            std::printf("Shared-memory barrier %s PASS actual-GCN=1 live-load=1 stores=2 barriers=2\n", name);
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Shared-memory barrier contract FAIL: %s\n", error.what());
        return 1;
    }
}
