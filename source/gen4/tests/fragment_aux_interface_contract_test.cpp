// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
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
#include <unistd.h>
#include <sys/wait.h>
#include "common/object_pool.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/emit_spirv_quad_rect.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/program.h"
#include "fragment_aux_interface_gpu.h"

namespace {
namespace IR = Shader::IR;
namespace SPV = Shader::Backend::SPIRV;
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

Shader::RuntimeInfo Runtime() {
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(Shader::Stage::Fragment);
    auto& fs = runtime.fs_info;
    fs.num_inputs = 6;
    fs.inputs[0] = {.param_index = 7};
    fs.inputs[1] = {.param_index = 5}; // Stale unused Location5 from the failure.
    fs.inputs[2] = {.param_index = 2, .is_default = true, .default_value = 3};
    // Flat interpolation defeats the hardware default flag and remains a real input.
    fs.inputs[3] = {.param_index = 12, .is_default = true, .is_flat = true};
    fs.inputs[4] = {.param_index = 3};
    fs.inputs[5] = {.param_index = 1};
    fs.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;
    return runtime;
}

std::set<u32> Locations(const Shader::RuntimeInfo& runtime, u32 mask) {
    std::set<u32> expected;
    for (u32 slot = 0; slot < runtime.fs_info.num_inputs; ++slot)
        if ((mask & (1u << slot)) && !runtime.fs_info.inputs[slot].IsDefault())
            expected.insert(runtime.fs_info.inputs[slot].param_index);
    return expected;
}

std::vector<u32> FragmentImpl(const Shader::RuntimeInfo& runtime, u32 mask, bool amd) {
    Common::ObjectPool<IR::Inst> pool{32};
    IR::Block block{pool};
    Shader::Info info{};
    info.stage = Shader::Stage::Fragment;
    info.l_stage = Shader::LogicalStage::Fragment;
    info.mrt_mask = 1;
    block.AppendNewInst(IR::Opcode::Prologue, {});
    u32 component{};
    for (u32 slot = 0; slot < runtime.fs_info.num_inputs; ++slot) {
        info.fs_interpolation[slot].primary = runtime.fs_info.inputs[slot].is_flat
            ? Shader::Qualifier::Flat : Shader::Qualifier::Smooth;
        if (amd && (slot == 0 || slot == 1))
            info.fs_interpolation[slot].primary = Shader::Qualifier::PerVertex;
        if (!(mask & (1u << slot))) continue;
        const auto attr = IR::Attribute::Param0 + slot;
        const u32 lane = slot % 4;
        info.loads.Set(attr, lane);
        block.AppendNewInst(IR::Opcode::GetAttribute,
            {IR::Value{attr}, IR::Value{lane}, IR::Value{0u}});
        const IR::Value value{&block.back()};
        info.stores.Set(IR::Attribute::RenderTarget0, component);
        block.AppendNewInst(IR::Opcode::SetAttribute,
            {IR::Value{IR::Attribute::RenderTarget0}, value, IR::Value{component++}});
    }
    for (; component < 4; ++component) {
        info.stores.Set(IR::Attribute::RenderTarget0, component);
        block.AppendNewInst(IR::Opcode::SetAttribute,
            {IR::Value{IR::Attribute::RenderTarget0}, IR::Value{component == 3 ? 1.0f : 0.0f},
             IR::Value{component}});
    }
    IR::Program program{info};
    program.blocks.push_back(&block);
    program.post_order_blocks.push_back(&block);
    program.syntax_list.push_back({{.block = &block}, IR::AbstractSyntaxNode::Type::Block});
    program.syntax_list.push_back({{}, IR::AbstractSyntaxNode::Type::Return});
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010500;
    profile.supports_amd_shader_explicit_vertex_parameter = amd;
    Shader::Backend::Bindings bindings{};
    Require(info.FragmentInputMask() == mask,
            "Derived fragment metadata lost the actually loaded IR slot mask");
    return SPV::EmitSPIRV(profile, runtime, program, bindings);
}

std::vector<u32> Fragment(const Shader::RuntimeInfo& runtime, u32 mask) {
    return FragmentImpl(runtime, mask, false);
}

std::vector<u32> Auxiliary(SPV::AuxShaderType type, const Shader::RuntimeInfo& runtime, u32 mask) {
    return SPV::EmitAuxilaryTessShader(type, runtime.fs_info, mask);
}

struct Interface { std::set<u32> inputs, outputs, loaded; };
Interface Inspect(std::span<const u32> words) {
    std::map<u32, u32> locations, roots;
    std::map<u32, spv::StorageClass> variables;
    std::set<u32> reads;
    for (std::size_t cursor = 5; cursor < words.size();) {
        const auto* w = words.data() + cursor;
        const u32 count = w[0] >> 16;
        Require(count && cursor + count <= words.size(), "Malformed production SPIR-V");
        switch (static_cast<spv::Op>(w[0] & 0xffff)) {
        case spv::Op::OpDecorate:
            if (static_cast<spv::Decoration>(w[2]) == spv::Decoration::Location)
                locations[w[1]] = w[3];
            break;
        case spv::Op::OpVariable:
            variables[w[2]] = static_cast<spv::StorageClass>(w[3]);
            roots[w[2]] = w[2];
            break;
        case spv::Op::OpAccessChain:
            roots[w[2]] = roots.at(w[3]);
            break;
        case spv::Op::OpLoad:
            if (roots.contains(w[3])) reads.insert(roots.at(w[3]));
            break;
        case spv::Op::OpExtInst:
            Require(w[1] && w[2] && w[3], "AMD interpolation emitted an undefined type/input ID");
            if (count >= 6 && roots.contains(w[5])) reads.insert(roots.at(w[5]));
            break;
        default: break;
        }
        cursor += count;
    }
    Interface result;
    for (const auto& [id, location] : locations) {
        if (variables.at(id) == spv::StorageClass::Input) {
            result.inputs.insert(location);
            if (reads.contains(id)) result.loaded.insert(location);
        } else if (variables.at(id) == spv::StorageClass::Output)
            result.outputs.insert(location);
    }
    return result;
}

void Save(const std::filesystem::path& directory, const std::string& name,
          const std::vector<u32>& module, const std::filesystem::path& validator) {
    if (directory.empty()) return;
    const auto path = directory / (name + ".spv");
    std::ofstream stream(path, std::ios::binary);
    stream.write(reinterpret_cast<const char*>(module.data()), module.size() * sizeof(u32));
    stream.close(); Require(bool(stream), "Cannot write interface shader module");
    if (validator.empty()) return;
    const auto child = fork(); Require(child >= 0, "Cannot start spirv-val");
    if (child == 0) {
        execl(validator.c_str(), validator.c_str(), "--target-env", "vulkan1.3", path.c_str(),
              static_cast<char*>(nullptr));
        _exit(127);
    }
    int status{};
    Require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "spirv-val rejected a production interface shader");
}
} // namespace

int main(int argc, char** argv) {
    try {
        bool aux_only = false, fs_only = false, gpu = false, amd_only = false;
        std::filesystem::path output, validator;
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg{argv[i]};
            if (arg == "--aux-only") aux_only = true;
            else if (arg == "--fs-only") fs_only = true;
            else if (arg == "--gpu") gpu = true;
            else if (arg == "--amd-only") amd_only = true;
            else if (arg == "--output-dir" || arg == "--spirv-val") {
                Require(i + 1 < argc, "Expected interface test option value");
                (arg == "--output-dir" ? output : validator) = argv[++i];
            } else Require(false, "Unknown interface contract option");
        }
        if (!validator.empty() && output.empty())
            output = std::filesystem::temp_directory_path() /
                ("lumen-fragment-aux-interface-" + std::to_string(getpid()));
        if (!output.empty()) std::filesystem::create_directories(output);
        auto runtime = Runtime();
        constexpr std::array masks{(1u << 0) | (1u << 3) | (1u << 4), 1u << 4, 0u};
        if (!amd_only) for (u32 index = 0; index < masks.size(); ++index) {
            const u32 mask = masks[index];
            const auto expected = Locations(runtime, mask);
            const auto fs = Fragment(runtime, mask);
            Save(output, "case-" + std::to_string(index) + "-fs", fs, validator);
            for (const bool quad : {false, true}) {
                const auto producer = FragmentAuxGpu::Producer(runtime, mask, quad);
                Save(output, "case-" + std::to_string(index) +
                     (quad ? "-quad-vs" : "-rect-vs"), producer, validator);
                Require(Inspect(producer).outputs == expected,
                        "Valid vertex producer declares anything beyond consumed hardware locations");
            }
            if (!aux_only) {
                const auto interface = Inspect(fs);
                Require(interface.inputs == expected,
                        "Full fragment emitter declares an unused or incorrectly remapped input");
                Require(interface.loaded == expected,
                        "Full fragment emitter lost a genuinely read partial input");
            }
            if (fs_only) continue;
            for (const auto type : {SPV::AuxShaderType::RectListTCS,
                                   SPV::AuxShaderType::QuadListTCS,
                                   SPV::AuxShaderType::PassthroughTES}) {
                const auto module = Auxiliary(type, runtime, mask);
                Save(output, "case-" + std::to_string(index) + "-aux-" +
                     std::to_string(static_cast<u32>(type)), module, validator);
                const auto interface = Inspect(module);
                Require(interface.inputs == expected && interface.outputs == expected &&
                            interface.loaded == expected,
                        "Auxiliary tessellation shader consumes an unused/default/incorrect IR slot");
            }
        }
        if (!aux_only) for (u32 index = 0; index < masks.size(); ++index) {
            const auto fs = FragmentImpl(runtime, masks[index], true);
            Save(output, "case-" + std::to_string(index) + "-amd-fs", fs, validator);
            const auto interface = Inspect(fs);
            Require(interface.inputs == Locations(runtime, masks[index]) &&
                        interface.loaded == Locations(runtime, masks[index]),
                    "AMD prologue interpolation lost actual inputs or hoisted an unused input");
        }
        if (gpu) FragmentAuxGpu::Run(runtime, masks, Fragment, Auxiliary);
        std::puts("Full fragment and auxiliary tessellation interface contract PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Fragment/aux interface contract FAIL: %s\n", error.what());
        return 1;
    }
}
