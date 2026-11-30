// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include "common/types.h"

namespace Vulkan {

constexpr u64 PreferredVmaLargeHeapBlockSize(bool integrated) {
    // UMA allocations compete with the rest of the process for physical memory.
    // Smaller suballocation blocks reduce unused committed memory; this is not
    // an allocation-size cap, and VMA can still allocate large dedicated blocks.
    return integrated ? 64_MB : 0;
}

constexpr u64 ApplyDeviceMemoryBudgetReserve(u64 reported_budget, bool integrated) {
    // VK_EXT_memory_budget describes the total process budget, including its
    // existing allocations. In particular, an UMA heap's physical size is not
    // a lower bound for that budget, and heapUsage must not be subtracted here.
    if (integrated) {
        return reported_budget;
    }
    // Preserve the existing headroom for discrete GPU allocations.
    return reported_budget - std::min<u64>(reported_budget / 8, 1_GB);
}

} // namespace Vulkan
