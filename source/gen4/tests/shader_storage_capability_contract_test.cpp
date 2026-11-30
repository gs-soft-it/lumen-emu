// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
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
#include "common/object_pool.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/program.h"

namespace {
namespace IR = Shader::IR;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<u32> Compile(std::span<const u32> widths) {
    Common::ObjectPool<IR::Inst> pool{32};
    IR::Block block{pool};
    Shader::Info info{};
    info.stage = Shader::Stage::Compute;
    info.l_stage = Shader::LogicalStage::Compute;
    info.flattened_ud_buf.resize(16);
    IR::Type used_types{};
    for (const u32 width : widths)
        used_types |= width == 8 ? IR::Type::U8 : width == 16 ? IR::Type::U16 : IR::Type::U32;
    info.buffers.push_back(Shader::BufferResource{.used_types = used_types});
    info.buffers.push_back(Shader::BufferResource{.used_types = used_types, .is_written = true});
    for (const u32 width : widths) {
        const auto load = width == 8 ? IR::Opcode::LoadBufferU8
                          : width == 16 ? IR::Opcode::LoadBufferU16 : IR::Opcode::LoadBufferU32;
        const auto store = width == 8 ? IR::Opcode::StoreBufferU8
                           : width == 16 ? IR::Opcode::StoreBufferU16 : IR::Opcode::StoreBufferU32;
        block.AppendNewInst(load, {IR::Value{0u}, IR::Value{3u}});
        const IR::Value value{&block.back()};
        block.AppendNewInst(store, {IR::Value{1u}, IR::Value{7u}, value});
    }
    Shader::IR::Program program{info};
    program.blocks.push_back(&block);
    program.post_order_blocks.push_back(&block);
    program.syntax_list.push_back({.data = {.block = &block},
                                   .type = IR::AbstractSyntaxNode::Type::Block});
    program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010500;
    profile.max_ubo_size = 16384;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(Shader::Stage::Compute);
    runtime.cs_info.workgroup_size = {1, 1, 1};
    Shader::Backend::Bindings bindings{};
    // The full entry point includes SetupCapabilities, which direct
    // EmitContext fixtures do not execute.
    return Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

void Inspect(const std::vector<u32>& words, std::span<const u32> widths) {
    struct Pointer { spv::StorageClass storage; u32 element; };
    struct Variable { u32 type; spv::StorageClass storage; };
    std::set<spv::Capability> capabilities;
    std::map<u32, u32> integers, arrays, value_types, roots, bindings;
    std::map<u32, std::vector<u32>> structures;
    std::map<u32, Pointer> pointers;
    std::map<u32, Variable> variables;
    std::set<u32> nonwritable, loaded, stored;
    for (std::size_t cursor = 5; cursor < words.size();) {
        const u32 count = words[cursor] >> 16;
        Require(count != 0 && cursor + count <= words.size(), "Malformed production SPIR-V");
        const auto op = static_cast<spv::Op>(words[cursor] & 0xffff);
        const auto* w = words.data() + cursor;
        switch (op) {
        case spv::Op::OpCapability:
            capabilities.insert(static_cast<spv::Capability>(w[1]));
            break;
        case spv::Op::OpTypeInt:
            integers[w[1]] = w[2];
            break;
        case spv::Op::OpTypeRuntimeArray:
            arrays[w[1]] = w[2];
            break;
        case spv::Op::OpTypeStruct:
            structures[w[1]] = std::vector<u32>(w + 2, w + count);
            break;
        case spv::Op::OpTypePointer:
            pointers[w[1]] = {static_cast<spv::StorageClass>(w[2]), w[3]};
            break;
        case spv::Op::OpDecorate:
            if (static_cast<spv::Decoration>(w[2]) == spv::Decoration::Binding) bindings[w[1]] = w[3];
            if (static_cast<spv::Decoration>(w[2]) == spv::Decoration::NonWritable) nonwritable.insert(w[1]);
            break;
        case spv::Op::OpVariable:
            variables[w[2]] = {w[1], static_cast<spv::StorageClass>(w[3])};
            value_types[w[2]] = w[1];
            roots[w[2]] = w[2];
            break;
        case spv::Op::OpAccessChain:
            value_types[w[2]] = w[1];
            roots[w[2]] = roots.at(w[3]);
            break;
        case spv::Op::OpLoad: {
            value_types[w[2]] = w[1];
            const auto pointer = pointers.at(value_types.at(w[3]));
            if (pointer.storage == spv::StorageClass::StorageBuffer) {
                Require(pointer.element == w[1] && bindings.at(roots.at(w[3])) == 0,
                        "Buffer load changed its pointee type or source binding");
                loaded.insert(integers.at(w[1]));
            }
            break;
        }
        case spv::Op::OpStore: {
            const auto pointer = pointers.at(value_types.at(w[1]));
            if (pointer.storage == spv::StorageClass::StorageBuffer) {
                Require(pointer.element == value_types.at(w[2]) && bindings.at(roots.at(w[1])) == 1,
                        "Buffer store changed its value type or destination binding");
                stored.insert(integers.at(pointer.element));
            }
            break;
        }
        default:
            break;
        }
        cursor += count;
    }
    const std::set<u32> expected(widths.begin(), widths.end());
    Require(loaded == expected && stored == expected, "Narrow buffer accesses were lost or widened");
    std::array<std::set<u32>, 2> buffer_widths;
    for (const auto& [id, binding] : bindings) {
        Require(binding < buffer_widths.size(), "Unexpected buffer binding");
        const auto variable = variables.at(id);
        const auto pointer = pointers.at(variable.type);
        Require(variable.storage == spv::StorageClass::StorageBuffer &&
                    pointer.storage == spv::StorageClass::StorageBuffer,
                "Narrow buffer alias requires unsupported uniform storage");
        const auto& members = structures.at(pointer.element);
        Require(members.size() == 1, "Unexpected buffer block structure");
        buffer_widths[binding].insert(integers.at(arrays.at(members[0])));
        Require(nonwritable.contains(id) == (binding == 0), "Read-only buffer alias decoration changed");
    }
    Require(buffer_widths[0] == expected && buffer_widths[1] == expected,
            "Source/destination aliases do not retain the requested integer widths");
    Require(!capabilities.contains(spv::Capability::UniformAndStorageBuffer8BitAccess) &&
                !capabilities.contains(spv::Capability::UniformAndStorageBuffer16BitAccess),
            "Storage-only shader unnecessarily requires narrow uniform-buffer features");
    Require(capabilities.contains(spv::Capability::StorageBuffer8BitAccess) == expected.contains(8) &&
                capabilities.contains(spv::Capability::StorageBuffer16BitAccess) == expected.contains(16),
            "Storage capabilities do not match actual narrow buffer declarations");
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
            "spirv-val rejected a production shader module");
}
} // namespace

int main(int argc, char** argv) {
    try {
        std::filesystem::path validator, output;
        for (int index = 1; index < argc; ++index) {
            const std::string_view argument{argv[index]};
            Require(index + 1 < argc, "Expected an option value");
            if (argument == "--spirv-val") validator = argv[++index];
            else if (argument == "--output-dir") output = argv[++index];
            else Require(false, "Unknown shader capability test option");
        }
        const bool temporary_output = output.empty() && !validator.empty();
        if (temporary_output) output = std::filesystem::temp_directory_path() /
            ("lumen-shader-storage-capability-" + std::to_string(getpid()));
        if (!output.empty()) std::filesystem::create_directories(output);
        const std::array<std::vector<u32>, 4> cases{{{32}, {8}, {16}, {8, 16, 32}}};
        for (std::size_t index = 0; index < cases.size(); ++index) {
            const auto module = Compile(cases[index]);
            Inspect(module, cases[index]);
            if (!output.empty()) {
                const auto path = output / ("storage-width-case-" + std::to_string(index) + ".spv");
                std::ofstream stream(path, std::ios::binary);
                stream.write(reinterpret_cast<const char*>(module.data()), module.size() * sizeof(u32));
                stream.close();
                Require(bool(stream), "Cannot write production shader module");
                if (!validator.empty()) Validate(validator, path);
            }
        }
        if (temporary_output) std::filesystem::remove_all(output);
        std::printf("Shader storage capability contract PASS: full-emitter cases=4 "
                    "byte/halfword/word loads+stores=preserved storage-class=StorageBuffer "
                    "read-only-aliases=preserved narrow-uniform-features=unnecessary spirv-val=%s\n",
                    validator.empty() ? "NOT_RUN" : "PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Shader storage capability contract FAIL: %s\n", error.what());
        return 1;
    }
}
