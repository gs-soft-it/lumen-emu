// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdio>
#include "video_core/renderer_vulkan/vk_memory_budget.h"

int main() {
    struct Case {
        const char* name;
        u64 budget;
        bool integrated;
        u64 expected;
    };
    // Fixed numerical oracles: the reported budget is already the total that
    // this process may use, even when a shared heap is much larger. Discrete
    // devices retain their pre-existing one-eighth / one-GiB reserve.
    constexpr std::array cases{
        Case{"uma-small", 256_MB, true, 256_MB},
        Case{"uma-low-budget", 2_GB, true, 2_GB},
        Case{"uma-eight-gib-boundary", 8_GB, true, 8_GB},
        Case{"uma-large", 24_GB, true, 24_GB},
        Case{"discrete-small", 256_MB, false, 224_MB},
        Case{"discrete-eight-gib", 8_GB, false, 7_GB},
        Case{"discrete-large", 24_GB, false, 23_GB},
        Case{"empty-budget", 0, false, 0},
    };
    size_t failures = 0;
    for (const auto& test : cases) {
        const u64 actual = Vulkan::ApplyDeviceMemoryBudgetReserve(test.budget, test.integrated);
        const bool pass = actual == test.expected && actual <= test.budget;
        failures += !pass;
        std::printf("MEMORY_BUDGET %s %s expected=%llu actual=%llu\n", test.name,
                    pass ? "PASS" : "FAIL", static_cast<unsigned long long>(test.expected),
                    static_cast<unsigned long long>(actual));
    }
    // A changing UMA budget must remain a cap: memory pressure must never
    // inflate it to heap size or wrap subtraction to a near-UINT64_MAX value.
    for (const u64 budget : {u64{0}, u64{1}, u64{512_MB}, u64{3_GB}, ~u64{0}}) {
        for (const bool integrated : {false, true}) {
            failures += Vulkan::ApplyDeviceMemoryBudgetReserve(budget, integrated) > budget;
        }
    }
    return failures ? 1 : 0;
}
