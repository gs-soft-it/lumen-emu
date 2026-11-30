// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/profile.h"

namespace Shader::Optimization {
IR::U32 CalculateBufferAddress(IR::IREmitter& ir, const IR::Inst& inst, const Info& info,
                               const AmdGpu::Buffer& buffer, u32 stride, const Profile& profile);
}

namespace {
u32 Evaluate(Shader::IR::Value value) {
    using enum Shader::IR::Opcode;
    value = value.Resolve();
    if (value.IsImmediate()) return value.U32();
    const auto* inst = value.Inst();
    const auto arg = [&](u32 index) { return Evaluate(inst->Arg(index)); };
    switch (inst->GetOpcode()) {
    case IAdd32: return arg(0) + arg(1);
    case IMul32: return arg(0) * arg(1);
    case UDiv32: return arg(0) / arg(1);
    case UMod32: return arg(0) % arg(1);
    case ShiftRightLogical32: return arg(0) >> arg(1);
    default: throw std::runtime_error("Unexpected opcode in production buffer address IR");
    }
}

struct Case {
    const char* name;
    Shader::IR::Opcode opcode;
    bool swizzle;
    u32 index;
    u32 instruction_offset;
    u32 vector_offset;
    u32 scalar_offset;
    u32 stride;
    u32 index_stride;
    u32 element_size;
    AmdGpu::DataFormat format;
    u32 expected;
    bool indexed{true};
    bool vector_enabled{true};
};

u32 Address(const Case& test) {
    Common::ObjectPool<Shader::IR::Inst> pool{128};
    Shader::IR::Block block{pool};
    Shader::IR::IREmitter ir{block};
    const auto components = ir.CompositeConstruct(ir.Imm32(test.index), ir.Imm32(test.vector_offset),
                                                  ir.Imm32(test.scalar_offset));
    block.AppendNewInst(test.opcode, {ir.Imm32(0), components});
    auto& load = block.back();
    Shader::IR::BufferInstInfo flags{};
    flags.index_enable.Assign(test.indexed);
    flags.voffset_enable.Assign(test.vector_enabled);
    flags.inst_offset.Assign(test.instruction_offset);
    flags.inst_data_fmt.Assign(test.format);
    load.SetFlags(flags);
    AmdGpu::Buffer buffer{};
    buffer.stride = test.stride;
    buffer.swizzle_enable = test.swizzle;
    buffer.index_stride = test.index_stride;
    buffer.element_size = test.element_size;
    buffer.data_format = u32(AmdGpu::DataFormat::Format32);
    Shader::Info info{};
    info.stage = Shader::Stage::Compute;
    info.l_stage = Shader::LogicalStage::Compute;
    Shader::Profile profile{};
    profile.subgroup_size = 64;
    profile.supports_subgroup_lane = true;
    Shader::IR::IREmitter patch{block, Shader::IR::Block::InstructionList::s_iterator_to(load)};
    const auto result = Shader::Optimization::CalculateBufferAddress(
        patch, load, info, buffer, test.stride, profile);
    return Evaluate(result);
}
}

int main(int argc, char** argv) {
    try {
        const bool linear_only = argc == 2 && std::string_view{argv[1]} == "--linear-only";
        if (argc != 1 && !linear_only) throw std::runtime_error("Unknown scalar-offset test option");
        using enum Shader::IR::Opcode;
        using enum AmdGpu::DataFormat;
        // Independent fixed numerical oracles from the GCN buffer equation:
        // Base + scalar_offset + Swizzle(index, instruction_offset + vector_offset).
        // The evaluator walks actual production IR; no Vulkan device or memory access exists.
        const std::array cases{
            Case{"linear-u8", LoadBufferU8, false, 3, 8, 16, 64, 32, 0, 1, FormatInvalid, 184},
            Case{"linear-u16", LoadBufferU16, false, 3, 8, 16, 64, 32, 0, 1, FormatInvalid, 92},
            Case{"linear-u32", LoadBufferU32, false, 3, 8, 16, 64, 32, 0, 1, FormatInvalid, 46},
            Case{"linear-u64", LoadBufferU64, false, 3, 8, 16, 64, 32, 0, 1, FormatInvalid, 23},
            Case{"swizzle-u8", LoadBufferU8, true, 2, 8, 0, 64, 16, 0, 1, FormatInvalid, 136},
            Case{"swizzle-u16", LoadBufferU16, true, 2, 8, 0, 64, 16, 0, 1, FormatInvalid, 68},
            Case{"swizzle-u32", LoadBufferU32, true, 2, 8, 0, 64, 16, 0, 1, FormatInvalid, 34},
            Case{"swizzle-u64", LoadBufferU64, true, 2, 8, 0, 64, 16, 0, 2, FormatInvalid, 18},
            Case{"swizzle-index-stride-boundary", LoadBufferU32, true, 9, 8, 4, 64, 16, 0, 1, FormatInvalid, 73},
            Case{"swizzle-element-remainder", LoadBufferU8, true, 18, 5, 6, 128, 32, 1, 2, FormatInvalid, 787},
            Case{"swizzle-zero-scalar", LoadBufferU32, true, 2, 8, 0, 0, 16, 0, 1, FormatInvalid, 18},
            Case{"swizzle-format8", LoadBufferFormatF32, true, 2, 8, 0, 64, 16, 0, 1, Format8, 136},
            Case{"swizzle-format16", LoadBufferFormatF32, true, 2, 8, 0, 64, 16, 0, 1, Format16, 68},
            Case{"swizzle-format32", LoadBufferFormatF32, true, 2, 8, 0, 64, 16, 0, 1, Format32, 34},
            Case{"swizzle-format16x4", LoadBufferFormatF32, true, 2, 8, 0, 64, 16, 0, 2, Format16_16_16_16, 36},
            Case{"swizzle-no-idxen-offen", LoadBufferU32, true, 7, 4, 16, 64, 16, 0, 1, FormatInvalid, 24, false, false},
            Case{"linear-fast-path", LoadBufferU32, false, 3, 8, 0, 64, 32, 0, 1, FormatInvalid, 42, true, false},
            Case{"linear-u32-wrap", LoadBufferU32, false, 0, 32, 0, 0xfffffff0u, 16, 0, 1, FormatInvalid, 4, false, false},
        };
        u32 checked{}, failed{};
        for (const auto& test : cases) {
            if (linear_only && test.swizzle) continue;
            const u32 actual = Address(test);
            ++checked;
            if (actual != test.expected) ++failed;
            std::printf("BUFFER_SOFFSET %s %s expected=%u actual=%u GPU_SUBMISSIONS=0\n",
                        test.name, actual == test.expected ? "PASS" : "FAIL", test.expected, actual);
        }
        std::printf("BUFFER_SOFFSET_SUMMARY checked=%u passed=%u failed=%u production_IR=1 GPU_SUBMISSIONS=0\n",
                    checked, checked - failed, failed);
        return failed ? 1 : 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Scalar buffer-offset contract FAIL: %s\n", error.what());
        return 1;
    }
}
