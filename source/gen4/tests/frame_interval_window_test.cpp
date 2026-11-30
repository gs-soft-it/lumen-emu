// SPDX-License-Identifier: GPL-2.0-or-later

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "video_core/frame_interval_window.h"

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "FAIL line=%d: %s\n", __LINE__, #condition); \
    std::abort(); \
} } while (false)

int main() {
    VideoCore::FrameIntervalWindow window;
    constexpr std::uint64_t base = 7'000'000'000'000;
    CHECK(!window.Record(base, true));
    // 49 regular intervals followed by a long stall. The stall must not be
    // truncated at the reporting boundary or disappear from the mean/max.
    for (std::uint64_t i = 1; i <= 49; ++i) {
        CHECK(!window.Record(base + i * 20'000'000, i != 25));
    }
    const auto stalled = window.Record(base + 10'020'000'000, true);
    CHECK(stalled);
    CHECK(stalled->start_ns == base && stalled->end_ns == base + 10'020'000'000);
    CHECK(stalled->interval_count == 50 && stalled->cumulative_flips == 51);
    CHECK(stalled->accepted_presentations == 49 && stalled->failed_presentations == 1);
    CHECK(std::abs(stalled->AverageIntervalMs() - 200.4) < 0.000001);
    CHECK(stalled->min_interval_ns == 20'000'000);
    CHECK(stalled->p95_interval_ns == 20'000'000);
    CHECK(stalled->max_interval_ns == 9'040'000'000);
    CHECK(stalled->over_30fps_budget == 1);

    // A new window starts exactly at the prior completion. Preserve that
    // interval and reset acceptance/percentiles without adding a zero sample.
    const auto next_base = stalled->end_ns;
    for (std::uint64_t i = 1; i < 100; ++i) {
        CHECK(!window.Record(next_base + i * 100'000'000, false));
    }
    const auto failed = window.Record(next_base + 10'000'000'000, false);
    CHECK(failed);
    CHECK(failed->start_ns == next_base && failed->interval_count == 100);
    CHECK(failed->cumulative_flips == 151);
    CHECK(failed->accepted_presentations == 0 && failed->failed_presentations == 100);
    CHECK(failed->AverageIntervalMs() == 100.0);
    CHECK(failed->min_interval_ns == 100'000'000 &&
          failed->p95_interval_ns == 100'000'000 && failed->max_interval_ns == 100'000'000);
    CHECK(failed->over_30fps_budget == 100);

    // Nearest-rank p95 is rank 19 of 20, distinct from the mean and maximum.
    VideoCore::FrameIntervalWindow percentile;
    CHECK(!percentile.Record(base, true));
    std::uint64_t now = base;
    std::optional<VideoCore::FrameIntervalWindow::Report> varied;
    for (std::uint64_t i = 1; i <= 20; ++i) {
        now += i * 50'000'000;
        varied = percentile.Record(now, true);
        if (i < 20) CHECK(!varied);
    }
    CHECK(varied && varied->interval_count == 20);
    CHECK(varied->p95_interval_ns == 950'000'000);
    CHECK(varied->min_interval_ns == 50'000'000 && varied->max_interval_ns == 1'000'000'000);
    CHECK(varied->AverageIntervalMs() == 525.0);
    std::puts("PASS frame interval telemetry: stalls, boundaries, failed presents, nearest-rank p95");
}
