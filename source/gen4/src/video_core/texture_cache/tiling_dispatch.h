// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include "common/types.h"

namespace VideoCore {

// Zero constraints retain the production/device limit. Nonzero values may only reduce it.
struct TilingLimits {
    std::array<u32, 3> max_workgroup_count{};
    u64 max_storage_buffer_range{};
    u64 max_detile_scratch_bytes = 64_MB;
};

inline constexpr u32 TilingWorkgroupSize = 64;

// The shader guards padded groups before multiplying their index by 64. Keep
// the group-grid product representable as u32 as well as every dimension legal.
constexpr std::optional<std::array<u32, 3>> PlanTilingDispatch(
    u32 texel_count, std::array<u32, 3> limits) {
    if (!limits[0] || !limits[1] || !limits[2]) return std::nullopt;
    if (!texel_count) return std::array<u32, 3>{0, 1, 1};
    const u64 groups = (u64{texel_count} + TilingWorkgroupSize - 1) / TilingWorkgroupSize;
    const u64 x = std::min<u64>(groups, limits[0]);
    const u64 rows = (groups + x - 1) / x;
    const u64 y = std::min<u64>(rows, limits[1]);
    const u64 z = (rows + y - 1) / y;
    if (z > limits[2] || x * y * z > std::numeric_limits<u32>::max()) return std::nullopt;
    return std::array<u32, 3>{u32(x), u32(y), u32(z)};
}

} // namespace VideoCore
