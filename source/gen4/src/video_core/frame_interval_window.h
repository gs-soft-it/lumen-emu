// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

namespace VideoCore {

// Only used by opt-in telemetry. The caller supplies steady-clock nanoseconds,
// making window boundaries and percentile semantics independent of the host clock.
class FrameIntervalWindow {
public:
    static constexpr std::uint64_t DurationNs = 10'000'000'000;

    struct Report {
        std::uint64_t start_ns;
        std::uint64_t end_ns;
        std::uint64_t interval_count;
        std::uint64_t accepted_presentations;
        std::uint64_t failed_presentations;
        std::uint64_t cumulative_flips;
        std::uint64_t min_interval_ns;
        std::uint64_t p95_interval_ns;
        std::uint64_t max_interval_ns;
        std::uint64_t over_30fps_budget;

        double AverageIntervalMs() const {
            return static_cast<double>(end_ns - start_ns) / 1'000'000.0 / interval_count;
        }
    };

    std::optional<Report> Record(std::uint64_t now_ns, bool presented) {
        ++cumulative_flips;
        if (!started) {
            started = true;
            start_ns = previous_ns = now_ns;
            return std::nullopt;
        }
        const auto interval_ns = now_ns - previous_ns;
        previous_ns = now_ns;
        intervals.push_back(interval_ns);
        accepted_presentations += presented;
        failed_presentations += !presented;
        over_30fps_budget += interval_ns > 33'333'333;
        if (now_ns - start_ns < DurationNs) return std::nullopt;

        const auto [minimum, maximum] = std::minmax_element(intervals.begin(), intervals.end());
        const auto min_ns = *minimum;
        const auto max_ns = *maximum;
        // Nearest-rank p95, including the interval crossing the 10 s boundary.
        const auto p95_index = (intervals.size() * 95 + 99) / 100 - 1;
        std::nth_element(intervals.begin(), intervals.begin() + p95_index, intervals.end());
        const Report report{start_ns, now_ns, intervals.size(), accepted_presentations,
                            failed_presentations, cumulative_flips, min_ns,
                            intervals[p95_index], max_ns, over_30fps_budget};
        start_ns = now_ns;
        accepted_presentations = failed_presentations = over_30fps_budget = 0;
        intervals.clear();
        return report;
    }

private:
    bool started{};
    std::uint64_t start_ns{};
    std::uint64_t previous_ns{};
    std::uint64_t cumulative_flips{};
    std::uint64_t accepted_presentations{};
    std::uint64_t failed_presentations{};
    std::uint64_t over_30fps_budget{};
    std::vector<std::uint64_t> intervals;
};

} // namespace VideoCore
