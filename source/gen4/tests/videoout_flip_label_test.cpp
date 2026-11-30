// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "core/libraries/videoout/flip_label_tracker.h"

using Libraries::VideoOut::FlipLabelTracker;

static void Require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}

static u64 LockBuffer(FlipLabelTracker& labels, s32 index) {
    const u32 one = 1; // The exact WRITE_DATA payload from PatchFlipRequest.
    Require(labels.TryWrite(labels.Data() + index, &one, sizeof(one)), "missed GPU lock");
    const auto lock = labels.Inspect(index);
    Require(lock.generation && lock.value == 1, "incomplete GPU lock");
    return lock.generation;
}

int main() {
    FlipLabelTracker labels;
    const auto first = LockBuffer(labels, 0);
    labels.Present(0, first, true, 10);
    labels.RetireAtVblank(10);
    Require(labels.Inspect(0).value == 1, "retired before vblank");
    labels.RetireAtVblank(11);
    Require(labels.Inspect(0).value == 0, "EOP label did not retire");
    const auto second = LockBuffer(labels, 0);
    labels.Present(1, LockBuffer(labels, 1), true, 11);
    Require(labels.Inspect(0).value == 1, "replacement erased newer lock on retired scanout 0");
    labels.Present(0, second, true, 11);
    Require(labels.Inspect(1).value == 0, "replacement did not release matching generation");
    const auto third = LockBuffer(labels, 0);
    labels.RetireAtVblank(12);
    Require(labels.Inspect(0).value == 1, "stale vblank released newer lock");
    labels.Present(0, third, false, 12);
    labels.RetireAtVblank(99);
    Require(labels.Inspect(0).value == 1, "non-EOP scanout retired without replacement");
    labels.Present(-1, 0, false, 99);
    Require(labels.Inspect(0).value == 0, "blank flip did not retire replaced non-EOP scanout");

    const auto before_reset = LockBuffer(labels, 0);
    labels.ResetBuffer(0, false);
    Require(labels.Inspect(0).value == 1, "unregister changed guest-visible label");
    labels.ResetBuffer(0, true);
    Require(labels.Inspect(0).value == 0, "register did not clear label");
    const auto after_reset = LockBuffer(labels, 0);
    Require(before_reset != after_reset, "slot reuse revived old generation");
    labels.Present(0, before_reset, true, 20);
    labels.RetireAtVblank(21);
    Require(labels.Inspect(0).value == 1, "late flip released re-registered slot");

    const std::array<u64, 2> bulk{1, 1};
    Require(labels.TryWrite(labels.Data() + 4, bulk.data(), sizeof(bulk)), "bulk write failed");
    Require(labels.Inspect(4).generation && labels.Inspect(5).generation,
            "bulk write did not lock both labels");

    labels.Present(5, labels.Inspect(5).generation, true, 21);
    std::atomic_bool waiting{};
    std::thread waiter([&] {
        labels.Wait([&] {
            waiting.store(true, std::memory_order_release);
            return labels.Data()[5] == 0;
        });
    });
    while (!waiting.load(std::memory_order_acquire)) std::this_thread::yield();
    labels.RetireAtVblank(22);
    waiter.join();
    Require(labels.Inspect(4).value == 1, "retirement changed adjacent label");
    Require(!labels.TryWrite(&waiting, bulk.data(), sizeof(u32)), "intercepted non-label memory");
    labels.ResetAll();
    Require(labels.Inspect(4).value == 0, "closed port retained label");
    std::puts("PASS: flip label acquisition, vblank, replacement, slot reuse, PM4 bulk and waiter");
}
