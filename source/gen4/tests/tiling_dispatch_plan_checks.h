// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <vector>
#include "common/types.h"
#include "video_core/texture_cache/tiling_dispatch.h"

namespace TilingDispatchContract {

inline void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

inline void CheckAccepted(u32 jobs, const std::array<u32, 3>& limits,
                           const std::array<u32, 3>& groups, bool enumerate) {
    if (jobs == 0) {
        Require(groups == std::array<u32, 3>{0, 1, 1},
                "Empty tiling work must produce an empty canonical dispatch");
        return;
    }
    u64 product = 1;
    for (u32 axis = 0; axis < 3; ++axis) {
        Require(groups[axis] != 0 && groups[axis] <= limits[axis],
                "Tiling dispatch exceeded a device workgroup dimension");
        Require(product <= std::numeric_limits<u64>::max() / groups[axis],
                "Tiling dispatch group product overflowed");
        product *= groups[axis];
    }
    const u64 required = (u64{jobs} + 63) / 64;
    Require(product >= required, "Tiling dispatch leaves valid invocations uncovered");
    // The shader rejects padded groups before multiplying by local_size=64.
    // Group linearization itself must still fit its u32 arithmetic.
    Require(product <= std::numeric_limits<u32>::max(),
            "Padded tiling groups overflow the shader's 32-bit group index");
    if (!enumerate) return;

    std::vector<u8> visits(jobs);
    for (u32 z = 0; z < groups[2]; ++z) {
        for (u32 y = 0; y < groups[1]; ++y) {
            for (u32 x = 0; x < groups[0]; ++x) {
                // This is the shader's coordinate linearization, independent
                // of how the planner chooses the dispatch dimensions.
                const u64 group = (u64{z} * groups[1] + y) * groups[0] + x;
                for (u32 lane = 0; lane < 64; ++lane) {
                    const u64 index = group * 64 + lane;
                    if (index < jobs) {
                        Require(visits[index] == 0,
                                "Tiling dispatch visits a valid invocation more than once");
                        ++visits[index];
                    }
                }
            }
        }
    }
    for (const auto count : visits)
        Require(count == 1, "Tiling dispatch skipped a valid invocation");
}

inline void CheckCase(u32 jobs, const std::array<u32, 3>& limits,
                       bool expected, bool enumerate = false) {
    const auto plan = VideoCore::PlanTilingDispatch(jobs, limits);
    Require(plan.has_value() == expected,
            "Tiling dispatch feasibility differs from independent capacity bound");
    if (plan) CheckAccepted(jobs, limits, *plan, enumerate);
}

} // namespace TilingDispatchContract

inline void CheckTilingDispatchPlans() {
    using namespace TilingDispatchContract;
    u32 exhaustive_cases{};
    for (u32 jobs = 0; jobs <= 257; ++jobs) {
        for (u32 x = 1; x <= 4; ++x) {
            for (u32 y = 1; y <= 4; ++y) {
                for (u32 z = 1; z <= 4; ++z) {
                    // With these small capacities, no index-overflow bound is
                    // relevant: feasibility is exactly the number of available
                    // groups compared with the independently rounded job count.
                    const u64 required = (u64{jobs} + 63) / 64;
                    const bool expected = required <= u64{x} * y * z;
                    CheckCase(jobs, {x, y, z}, expected, true);
                    ++exhaustive_cases;
                }
            }
        }
    }
    for (u32 axis = 0; axis < 3; ++axis) {
        std::array<u32, 3> limits{4, 4, 4};
        limits[axis] = 0;
        CheckCase(1, limits, false);
    }
    CheckCase(1, {0, 0, 0}, false);
    CheckCase(30 * 64, {2, 3, 5}, true, true);
    CheckCase(30 * 64 - 1, {2, 3, 5}, true, true);
    CheckCase(30 * 64 + 1, {2, 3, 5}, false);

    constexpr u32 Boundary = 65535 * 64;
    CheckCase(Boundary - 1, {65535, 1, 1}, true);
    CheckCase(Boundary, {65535, 1, 1}, true);
    CheckCase(Boundary + 1, {65535, 1, 1}, false);
    CheckCase(Boundary + 1, {65535, 2, 1}, true);
    CheckCase(4'194'304, {65535, 2, 1}, true);
    CheckCase(4'194'305, {65535, 2, 1}, true);
    CheckCase(4'194'304, {255, 255, 1}, false);
    CheckCase(4'194'304, {255, 255, 2}, true);

    constexpr u32 Maximum = std::numeric_limits<u32>::max();
    // These dimensions exactly cover all 2^32 possible invocation indices.
    // The final invocation is a padded tail, not a reason to truncate the count.
    CheckCase(Maximum, {32768, 2048, 1}, true);
    CheckCase(Maximum - 63, {32768, 2048, 1}, true);
    CheckCase(Maximum, {32768, 2047, 1}, false);
    // This necessarily pads the rectangular dispatch beyond the required
    // groups. Guarding groups before local-size multiplication keeps even
    // this UINT32_MAX job count safe; rejecting it would lose valid coverage.
    CheckCase(Maximum, {65535, 1025, 1}, true);
    CheckCase(Maximum, {65535, 65535, 65535}, true);
    // Huge reported limits must not wrap a host-side u32/u64 capacity product.
    CheckCase(1, {Maximum, Maximum, Maximum}, true);
    CheckCase(Maximum, {Maximum, Maximum, Maximum}, true);
    CheckCase(Maximum, {65535, 1, 1}, false);
    std::fprintf(stderr,
        "TILING_DISPATCH_PLAN_CHECKS PASS exhaustive_cases=%u coverage=exact_once "
        "local_size=64 zero_axes=reject boundary_65535=1 xyz=1 uint32_tail=1\n",
        exhaustive_cases);
}
