// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"

namespace Shader::Backend::SPIRV {

Id SubgroupScope(EmitContext& ctx) {
    return ctx.ConstU32(static_cast<u32>(spv::Scope::Subgroup));
}

Id EmitWarpId(EmitContext& ctx) {
    UNREACHABLE();
}

Id EmitLaneId(EmitContext& ctx) {
    return ctx.OpLoad(ctx.U32[1], ctx.subgroup_local_invocation_id);
}

Id EmitQuadShuffle(EmitContext& ctx, Id value, const IR::Value& index) {
    const Id scope = SubgroupScope(ctx);
    if (index.IsImmediate()) {
        return ctx.OpGroupNonUniformQuadBroadcast(ctx.U32[1], scope, value, ctx.Def(index));
    }
    // DS_SWIZZLE quad permutations select a different source for each lane.
    // QuadBroadcast requires a quad-uniform index, even with SPIR-V 1.5+.
    // Keep quad operations (including their fragment-helper semantics), then
    // select locally from four constant-index broadcasts.
    const Id lane = ctx.Def(index);
    Id result = ctx.OpUndef(ctx.U32[1]);
    for (u32 source = 0; source < 4; ++source) {
        const Id source_id = ctx.ConstU32(source);
        const Id selected = ctx.OpGroupNonUniformQuadBroadcast(ctx.U32[1], scope, value, source_id);
        result = ctx.OpSelect(ctx.U32[1], ctx.OpIEqual(ctx.U1[1], lane, source_id), selected, result);
    }
    return result;
}

Id EmitReadFirstLane(EmitContext& ctx, Id value) {
    return ctx.OpGroupNonUniformBroadcastFirst(ctx.U32[1], SubgroupScope(ctx), value);
}

Id EmitReadLane(EmitContext& ctx, Id value, const IR::Value& lane) {
    const Id scope = SubgroupScope(ctx);
    const Id lane_id = ctx.Def(lane);
    if (lane.IsImmediate()) {
        return ctx.OpGroupNonUniformBroadcast(ctx.U32[1], scope, value, lane_id);
    }
    // ReadLane also represents DS_SWIZZLE, whose lane index can vary within
    // the subgroup. Broadcast is valid only for a subgroup-uniform index.
    if (ctx.profile.supports_group_shuffle) {
        ctx.AddCapability(spv::Capability::GroupNonUniformShuffle);
        return ctx.OpGroupNonUniformShuffle(ctx.U32[1], scope, value, lane_id);
    }
    // Preserve the existing ballot-supported path on stages without Shuffle.
    // Do not fabricate a value for an invalid/inactive source lane.
    Id result = ctx.OpUndef(ctx.U32[1]);
    for (u32 source = 0; source < ctx.profile.subgroup_size && source < 64; ++source) {
        const Id source_id = ctx.ConstU32(source);
        const Id selected = ctx.OpGroupNonUniformBroadcast(ctx.U32[1], scope, value, source_id);
        result = ctx.OpSelect(ctx.U32[1], ctx.OpIEqual(ctx.U1[1], lane_id, source_id), selected, result);
    }
    return result;
}

Id EmitWriteLane(EmitContext& ctx, Id value, Id write_value, u32 lane) {
    return ctx.u32_zero_value;
}

Id EmitBallot(EmitContext& ctx, Id bit) {
    return ctx.OpGroupNonUniformBallot(ctx.U32[4], SubgroupScope(ctx), bit);
}

Id EmitBallotFindLsb(EmitContext& ctx, Id mask) {
    return ctx.OpGroupNonUniformBallotFindLSB(ctx.U32[1], SubgroupScope(ctx), mask);
}

Id EmitGroupAny(EmitContext& ctx, Id bit) {
    return ctx.OpGroupNonUniformAny(ctx.U1[1], SubgroupScope(ctx), bit);
}

} // namespace Shader::Backend::SPIRV
