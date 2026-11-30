// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <optional>
#include <vector>
#include "shader_recompiler/frontend/copy_shader.h"
#include "shader_recompiler/ir/program.h"

namespace Shader {

// The geometry ring pass requires statically known offsets. Check its input
// contract before running the translator on an otherwise unsupported stage.
inline bool IsTriangleForwardingCode(std::span<const u32> code, const GeometryRuntimeInfo& gs) {
    const auto copy = gs.vs_copy;
    constexpr u32 shader_header = 0xbeeb03ff; // s_mov_b32 vcc_hi, literal
    constexpr u32 end_program = 0xbf810000;
    const auto is_program = [&](std::span<const u32> words) {
        return words.size() >= 3 && words.front() == shader_header && words.back() == end_program;
    };
    if (!is_program(code) || !is_program(copy)) {
        return false;
    }
    // Sources of the fixed-function GS rings use immediate scalar descriptor
    // loads. No other scalar memory operations or arbitrary address arithmetic
    // are accepted here.
    const auto descriptor_dwords = [](u32 word) -> u32 {
        switch (word & 0xffc00100) {
        case 0xc0800100: return 4; // s_load_dwordx4, immediate offset
        case 0xc0c00100: return 8; // s_load_dwordx8, immediate offset
        default: return 0;
        }
    };
    const auto waitcnt = [](u32 w) { return (w >> 16) == 0xbf8c; };
    const auto shift_index = [](u32 w) { return (w & 0xfe0001ff) == 0x34000082; };
    const auto zero_vector = [](u32 w) { return (w & 0xfe01ffff) == 0x7e000280; };
    const auto vector_dest = [](u32 w) { return (w >> 17) & 255; };
    constexpr u32 const_zero = u32(Gcn::OperandField::ConstZero);
    constexpr u32 triangle_stride = 3 * sizeof(u32);
    constexpr u32 wave_stride = triangle_stride * 16;

    for (size_t i = 2; i + 1 < copy.size(); ++i) {
        const u32 word = copy[i];
        if ((word & 0xfffff000) == 0xe0305000) { // buffer_load_dword, offen + glc
            if (++i >= copy.size() - 1 || copy[i] >> 24 != const_zero ||
                ((copy[i] >> 8) & 255) >= 64 || !(copy[i] & (1u << 22))) {
                return false;
            }
        } else if ((word & 0xffff0000) == 0xf8000000) { // exp
            const auto attr = IR::Attribute((word >> 4) & 63);
            if (++i >= copy.size() - 1 || (!IR::IsPosition(attr) && !IR::IsParam(attr)) ||
                (word & (1u << 10))) { // compressed exports use two packed registers
                return false;
            }
            for (u32 comp = 0; comp < 4; ++comp) {
                if (!(word & (1u << comp))) {
                    continue;
                }
                if (((copy[i] >> (8 * comp)) & 255) >= 64) {
                    return false;
                }
                if (IR::IsPosition(attr) && attr != IR::Attribute::Position0) {
                    const auto index = u32(attr) - u32(IR::Attribute::Position1);
                    if (gs.outputs[index][comp] != Output::RenderTargetIndex) {
                        return false;
                    }
                }
            }
        } else if (!descriptor_dwords(word) && !shift_index(word) && !zero_vector(word) &&
                   !waitcnt(word)) {
            return false;
        }
    }
    const auto layout = ParseCopyShader(copy);
    if (layout.num_comps < 4 || layout.output_vertices != 3) {
        return false;
    }

    // Prologue for triangle GS: v0, v1 and v3 identify the input vertices.
    std::array<int, 256> vector_constants;
    std::array<int, 128> scalar_constants;
    vector_constants.fill(-1);
    scalar_constants.fill(-1);
    vector_constants[0] = 0;
    vector_constants[1] = 1;
    vector_constants[3] = 2;
    u32 emits = 0;
    for (size_t i = 2; i + 1 < code.size(); ++i) {
        const u32 word = code[i];
        if ((word & 0xfffff000) == 0xe0305000) { // coherent ring load
            if ((word & 4095) || ++i >= code.size() - 1 || !(code[i] & (1u << 22))) {
                return false;
            }
            const u32 reg = code[i] >> 24;
            const int scalar = reg == const_zero ? 0 : reg < scalar_constants.size() ?
                                                       scalar_constants[reg] : -1;
            const int vertex_offset = vector_constants[code[i] & 255];
            if (scalar < 0 || scalar % 256 || u32(scalar / 256) >= gs.in_vertex_data_size ||
                vertex_offset < 0 || vertex_offset > 8 || vertex_offset % 4) {
                return false;
            }
            vector_constants[(code[i] >> 8) & 255] = -1;
        } else if ((word & 0xfffff000) == 0xe0704000) { // coherent ring store
            const u32 offset = word & 4095;
            const u32 component = offset / triangle_stride;
            if (++i >= code.size() - 1 || !(code[i] & (1u << 22)) ||
                component >= std::max(gs.out_vertex_data_size, layout.num_comps) ||
                offset % triangle_stride != emits * sizeof(u32) ||
                !layout.attr_map.contains(component * wave_stride)) {
                return false;
            }
        } else if ((word & 0xff800000) == 0xb0000000) { // s_movk_i32
            const u32 reg = (word >> 16) & 127;
            if (reg > u32(Gcn::OperandField::VccHi) ||
                (reg > Gcn::ScalarGPRMax && reg < u32(Gcn::OperandField::VccLo))) {
                return false;
            }
            scalar_constants[reg] = s16(word);
        } else if (shift_index(word)) {
            const int source = vector_constants[(word >> 9) & 255];
            vector_constants[vector_dest(word)] = source >= 0 && source <= 2 ? source * 4 : -1;
        } else if (zero_vector(word)) {
            vector_constants[vector_dest(word)] = 0;
        } else if (const u32 count = descriptor_dwords(word)) {
            const u32 first = (word >> 15) & 127;
            if (first + count > Gcn::ScalarGPRMax + 1) {
                return false;
            }
            std::fill_n(scalar_constants.begin() + first, count, -1);
        } else if (word == 0xbf900022) { // s_sendmsg GS_EMIT, stream zero
            if (++emits > 3) {
                return false;
            }
        } else if (word != 0xbf900003 && !waitcnt(word) &&
                   ((word & 0xffffff00) != 0xbefc0300 || (word & 255) > Gcn::ScalarGPRMax)) {
            return false;
        }
    }
    return emits == 3;
}

// Each geometry output copies one component from the same incoming vertex.
struct GeometryComponentCopy {
    IR::Attribute source;
    u32 source_component;
    IR::Attribute target;
    u32 target_component;

    bool operator==(const GeometryComponentCopy&) const = default;
};
using GeometryPassthrough = std::vector<GeometryComponentCopy>;

inline std::optional<GeometryPassthrough> FindTrianglePassthrough(const IR::Program& program) {
    using IR::Opcode;
    for (const auto& node : program.syntax_list) {
        using Type = IR::AbstractSyntaxNode::Type;
        if (node.type != Type::Block && node.type != Type::Return) return {};
    }
    GeometryPassthrough first, current;
    u32 emitted = 0;
    for (auto* block : program.blocks) {
        for (const auto& op : block->Instructions()) {
            switch (op.GetOpcode()) {
            case Opcode::Void:
            case Opcode::Prologue:
            case Opcode::Epilogue:
            case Opcode::GetAttribute:
                break;
            case Opcode::SetAttribute: {
                const auto* source = op.Arg(1).TryInstRecursive();
                if (!source || source->GetOpcode() != Opcode::GetAttribute ||
                    !source->Arg(2).IsImmediate() || source->Arg(2).U32() != emitted ||
                    !op.Arg(2).IsImmediate() || !source->Arg(1).IsImmediate()) return {};
                const auto target = op.Arg(0).Attribute();
                if (target != IR::Attribute::Position0 && target != IR::Attribute::RenderTargetIndex &&
                    !IR::IsParam(target)) return {};
                current.push_back({source->Arg(0).Attribute(), source->Arg(1).U32(),
                                   target, op.Arg(2).U32()});
                break;
            }
            case Opcode::EmitVertex:
                if (current.empty() || (emitted > 0 && current != first)) return {};
                if (emitted++ == 0) first = current;
                current.clear();
                break;
            default:
                // In particular, reject arithmetic, memory effects and primitive restart.
                return {};
            }
        }
    }
    if (emitted != 3 || !current.empty()) return {};
    std::array<bool, 4> position{};
    for (const auto& copy : first) {
        if (copy.target_component > 3 || copy.source_component > 3) return {};
        if (copy.target == IR::Attribute::Position0) position[copy.target_component] = true;
        if (std::count_if(first.begin(), first.end(), [&](const auto& other) {
                return copy.target == other.target && copy.target_component == other.target_component;
            }) != 1) return {};
    }
    if (!std::ranges::all_of(position, [](bool present) { return present; })) return {};
    return first;
}

inline void FuseTrianglePassthrough(IR::Program& vertex, const GeometryPassthrough& copies) {
    vertex.info.stores = {};
    for (auto* block : vertex.blocks) {
        for (auto it = block->begin(); it != block->end(); ++it) {
            if (it->GetOpcode() != IR::Opcode::SetAttribute) continue;
            const auto attribute = it->Arg(0).Attribute();
            const u32 component = it->Arg(2).U32();
            for (const auto& copy : copies) {
                if (copy.source != attribute || copy.source_component != component) continue;
                block->PrependNewInst(it, IR::Opcode::SetAttribute,
                                      {IR::Value{copy.target}, it->Arg(1), IR::Value{copy.target_component}});
                vertex.info.stores.Set(copy.target, copy.target_component);
            }
            it->Invalidate();
        }
    }
}
} // namespace Shader
