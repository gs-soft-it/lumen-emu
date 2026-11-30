// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/recompiler.h"

namespace {
using namespace Shader;
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

IR::Value Shuffle(IR::Block& block, const IR::Value& lhs, const IR::Value& rhs,
                  u32 width, bool floating, const std::array<u32, 4>& selectors) {
    // Use the declared IR operand shape directly. The public emitter's
    // two/three-result overloads currently accept four-component inputs.
    constexpr std::array uops{IR::Opcode::CompositeShuffleU32x2,
                             IR::Opcode::CompositeShuffleU32x3,
                             IR::Opcode::CompositeShuffleU32x4};
    constexpr std::array fops{IR::Opcode::CompositeShuffleF32x2,
                             IR::Opcode::CompositeShuffleF32x3,
                             IR::Opcode::CompositeShuffleF32x4};
    const auto op = (floating ? fops : uops)[width - 2];
    if (width == 2) block.AppendNewInst(op, {lhs, rhs, IR::Value{selectors[0]}, IR::Value{selectors[1]}});
    else if (width == 3) block.AppendNewInst(op, {lhs, rhs, IR::Value{selectors[0]}, IR::Value{selectors[1]}, IR::Value{selectors[2]}});
    else block.AppendNewInst(op, {lhs, rhs, IR::Value{selectors[0]}, IR::Value{selectors[1]}, IR::Value{selectors[2]}, IR::Value{selectors[3]}});
    return IR::Value{&block.back()};
}

void CheckIr(u32 width, bool floating, bool second_vector, bool nested) {
    Common::ObjectPool<IR::Inst> pool{64};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    Info info{};
    IR::Program program{info};
    program.blocks = program.post_order_blocks = {&block};
    constexpr std::array<u32, 4> Bits{0x80000000u, 0x7fc12345u, 0xffffffffu, 0x00000001u};
    std::array<IR::Value, 4> constants{}, inputs{};
    for (u32 i = 0; i < width; ++i) {
        constants[i] = floating ? IR::Value{std::bit_cast<float>(Bits[i])} : IR::Value{Bits[i]};
        inputs[i] = floating ? IR::Value{ir.GetAttribute(IR::Attribute::Param0, i)}
                             : IR::Value{ir.GetAttributeU32(IR::Attribute::Param0, i)};
    }
    auto constant_vector = ir.CompositeConstruct(std::span{constants}.first(width));
    const auto input_vector = ir.CompositeConstruct(std::span{inputs}.first(width));
    if (nested) {
        // Insert an unused live component, then extract through another shuffle.
        constant_vector = ir.CompositeInsert(constant_vector, inputs[width - 1], width - 1);
    }
    std::array<u32, 4> selectors{};
    for (u32 i = 0; i < width; ++i) selectors[i] = (second_vector ? width : 0) + i % (nested ? width - 1 : width);
    auto shuffled = Shuffle(block, second_vector ? input_vector : constant_vector,
                            second_vector ? constant_vector : input_vector, width, floating, selectors);
    if (nested) shuffled = Shuffle(block, shuffled, input_vector, width, floating, {0, 1, 0, 1});
    std::array<IR::Inst*, 4> sinks{};
    for (u32 i = 0; i < width; ++i) {
        ir.Reference(ir.CompositeExtract(shuffled, i));
        sinks[i] = &block.back();
    }
    // A disconnected effect is deliberately retained by the same DCE.
    ir.Barrier();
    Optimization::ConstantPropagationPass(program.post_order_blocks);
    Optimization::DeadCodeEliminationPass(program);
    Optimization::CollectShaderInfoPass(program, Profile{});
    for (u32 i = 0; i < width; ++i) {
        const auto result = sinks[i]->Arg(0).Resolve();
        const auto component = nested ? ((i % 2) % (width - 1)) : i;
        Require(result.IsImmediate(), "Extract(Shuffle) did not resolve to selected scalar");
        Require(result.Type() == (floating ? IR::Type::F32 : IR::Type::U32), "Scalar type changed");
        const auto bits = floating ? std::bit_cast<u32>(result.F32()) : result.U32();
        Require(bits == Bits[component], "Shuffle folding changed scalar bits");
    }
    Require(!info.loads.GetAny(IR::Attribute::Param0), "Dead input survived folding and DCE");
    unsigned barriers{};
    for (const auto& inst : block) barriers += inst.GetOpcode() == IR::Opcode::Barrier;
    Require(barriers == 1, "Folding/DCE removed a side effect");
}

void CheckMixed() {
    Common::ObjectPool<IR::Inst> pool{64};
    IR::Block block{pool}; IR::IREmitter ir{block}; Info info{}; IR::Program program{info};
    program.blocks = program.post_order_blocks = {&block};
    const auto zero = ir.Imm32(0.f);
    const auto constants = ir.CompositeConstruct(zero, ir.Imm32(1.f), zero, zero);
    const auto red = ir.GetAttribute(IR::Attribute::Param0, 0);
    const auto green = ir.GetAttribute(IR::Attribute::Param0, 1);
    const auto blue = ir.GetAttribute(IR::Attribute::Param0, 2);
    const auto alpha = ir.GetAttribute(IR::Attribute::Param0, 3);
    const auto inputs = ir.CompositeConstruct(red, green, blue, alpha);
    const auto mixed = ir.CompositeShuffle(constants, inputs, 6, 1, 2, 0);
    ir.Reference(ir.CompositeExtract(mixed, 0)); auto* sink = &block.back();
    Optimization::ConstantPropagationPass(program.post_order_blocks);
    Optimization::DeadCodeEliminationPass(program);
    Optimization::CollectShaderInfoPass(program, Profile{});
    Require(sink->Arg(0).Resolve() == blue, "Mixed swizzle lost its live Blue component");
    for (u32 i = 0; i < 4; ++i) Require(info.loads.Get(IR::Attribute::Param0, i) == (i == 2), "Mixed swizzle retained wrong component");
}

void CheckNarrowOutput(u32 width, bool floating) {
    Common::ObjectPool<IR::Inst> pool{64}; IR::Block block{pool}; IR::IREmitter ir{block};
    Info info{}; IR::Program program{info}; program.blocks = program.post_order_blocks = {&block};
    const auto scalar = [&](u32 bits) { return floating ? IR::Value{std::bit_cast<float>(bits)} : IR::Value{bits}; };
    const auto value = floating ? IR::Value{ir.GetAttribute(IR::Attribute::Param0, 0)}
                                : IR::Value{ir.GetAttributeU32(IR::Attribute::Param0, 0)};
    constexpr u32 Expected = 0x80000000u;
    const auto constants = ir.CompositeConstruct(scalar(Expected), scalar(Expected), scalar(Expected), scalar(Expected));
    const auto inputs = ir.CompositeConstruct(value, value, value, value);
    // Exercise the actual public API: four input components but two/three
    // output components. Index3 is left.w; index5 is right.y, not right.z.
    const auto shuffled = width == 2 ? ir.CompositeShuffle(constants, inputs, 3, 3)
                                    : ir.CompositeShuffle(inputs, constants, 5, 5, 5);
    ir.Reference(ir.CompositeExtract(shuffled, 0)); auto* sink = &block.back();
    Optimization::ConstantPropagationPass(program.post_order_blocks);
    Optimization::DeadCodeEliminationPass(program);
    Optimization::CollectShaderInfoPass(program, Profile{});
    const auto result = sink->Arg(0).Resolve();
    Require(result.IsImmediate(), "Narrow shuffle used output width to select source");
    Require((floating ? std::bit_cast<u32>(result.F32()) : result.U32()) == Expected, "Narrow shuffle changed bits");
    Require(!info.loads.GetAny(IR::Attribute::Param0), "Narrow shuffle kept the unused source");
}

void CheckEffectProducer() {
    Common::ObjectPool<IR::Inst> pool{64}; IR::Block block{pool}; IR::IREmitter ir{block};
    Info info{}; IR::Program program{info}; program.blocks = program.post_order_blocks = {&block};
    const auto zero = ir.Imm32(0u);
    const auto effect = ir.SharedAtomicIAdd(zero, IR::U32U64{ir.Imm32(1u)}, false);
    const auto constants = ir.CompositeConstruct(zero, zero, zero, zero);
    const auto values = ir.CompositeConstruct(IR::Value{effect}, zero, zero, zero);
    const auto shuffled = ir.CompositeShuffle(constants, values, 0, 0, 0, 0);
    ir.Reference(ir.CompositeExtract(shuffled, 0)); auto* sink = &block.back();
    Optimization::ConstantPropagationPass(program.post_order_blocks);
    Optimization::DeadCodeEliminationPass(program);
    Require(sink->Arg(0).Resolve().IsImmediate(), "Effect case failed to fold selected constant");
    unsigned atomics{}; for (const auto& inst : block) atomics += inst.GetOpcode() == IR::Opcode::SharedAtomicIAdd32;
    Require(atomics == 1, "Folding invalidated an unused producer with side effects");
}

std::vector<u32> CheckLateGcn(bool live) {
    // BUFFER_LOAD_FORMAT_XYZW followed by EXP POS0. The format lowering adds
    // its shuffle after the first constant propagation pass, so this checks
    // the real final optimization/collection order rather than a test copy.
    constexpr std::array<u32, 7> code{0xbeeb03ff, 0, 0xe00c0000, 0x80000400,
                                     0xf80000cf, 0x07060504, 0xbf810000};
    AmdGpu::Buffer buffer{};
    buffer.base_address = 0x1000; // Never dereferenced; no GPU submission.
    buffer.stride = 16; buffer.num_records = 16;
    buffer.data_format = u32(AmdGpu::DataFormat::Format32_32_32_32);
    buffer.num_format = u32(AmdGpu::NumberFormat::Float);
    buffer.dst_sel_x = live ? 6 : 0;
    std::array<u32, 16> user_data{};
    std::memcpy(user_data.data(), &buffer, sizeof(buffer));
    ShaderParams params{.user_data=user_data, .code=code, .hash=0x53485546464c45ULL};
    Info info{Stage::Vertex, LogicalStage::Vertex, params};
    RuntimeInfo runtime{}; runtime.Initialize(Stage::Vertex);
    runtime.num_allocated_vgprs = 8; runtime.num_user_data = 4;
    Profile profile{}; profile.supported_spirv = 0x00010500; profile.subgroup_size = 64;
    profile.max_ubo_size = 16384; profile.max_shared_memory_size = 32768;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    profile.support_float64 = true; profile.support_fp32_denorm_flush = true;
    Pools pools; auto program = TranslateProgram(code, pools, info, runtime, profile);
    Require(!info.translation_failed, "Late-fold GCN translation failed");
    unsigned loads{}, outputs{};
    for (const auto* block : program.blocks) for (const auto& inst : *block) {
        loads += IR::NameOf(inst.GetOpcode()).starts_with("LoadBuffer");
        outputs += inst.GetOpcode() == IR::Opcode::SetAttribute;
    }
    Require((loads != 0) == live, "Final pass order retained a dead formatted buffer load or removed a live one");
    Require(outputs == 4, "GCN position export was lost");
    Backend::Bindings bindings{};
    return Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}
} // namespace

int main(int argc, char** argv) {
    std::filesystem::path output;
    if (argc == 3 && std::string_view{argv[1]} == "--output-dir") output = argv[2];
    else if (argc != 1) return 2;
    unsigned failures{}, cases{};
    const auto run = [&](const std::string& name, auto fn) {
        ++cases;
        try { fn(); std::printf("COMPOSITE_SHUFFLE %s PASS\n", name.c_str()); }
        catch (const std::exception& error) { ++failures; std::fprintf(stderr, "COMPOSITE_SHUFFLE %s FAIL %s\n", name.c_str(), error.what()); }
    };
    for (u32 width = 2; width <= 4; ++width) for (bool floating : {false,true})
        for (bool second : {false,true}) for (bool nested : {false,true})
            run(std::string{floating ? "f32" : "u32"}+"x"+std::to_string(width)+(second?"-right":"-left")+(nested?"-nested":""), [&]{CheckIr(width,floating,second,nested);});
    run("mixed-blue-live", CheckMixed);
    for (u32 width : {2u,3u}) for (bool floating : {false,true})
        run(std::string{floating ? "f32" : "u32"}+"-four-to-"+std::to_string(width), [&]{CheckNarrowOutput(width,floating);});
    run("unselected-atomic-preserved", CheckEffectProducer);
    for (bool live : {false,true}) run(live ? "late-gcn-live" : "late-gcn-dead", [&] {
        const auto words=CheckLateGcn(live);
        if (!output.empty()) { std::filesystem::create_directories(output); std::ofstream file(output/(live?"late-gcn-live.spv":"late-gcn-dead.spv"),std::ios::binary); file.write(reinterpret_cast<const char*>(words.data()),words.size()*sizeof(u32)); Require(bool(file),"Cannot save SPIR-V"); }
    });
    std::printf("COMPOSITE_SHUFFLE total=%u failures=%u gpu_submissions=0\n", cases, failures);
    return failures ? 1 : 0;
}
