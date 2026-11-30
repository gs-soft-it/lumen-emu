// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <stdexcept>

#include "core/libraries/videoout/buffer.h"

namespace Libraries::VideoOut {

// The guest ABI exposes contiguous 64-bit labels. The command processor and
// presentation thread change a label and its ownership under the same lock.
class FlipLabelTracker {
public:
    struct Lock {
        u64 generation{};
        u64 value{};
    };

    u64* Data() { return labels.data(); }

    bool Contains(const void* pointer) const {
        const auto offset = reinterpret_cast<uintptr_t>(pointer) -
                            reinterpret_cast<uintptr_t>(labels.data());
        return offset < sizeof(labels);
    }

    bool TryWrite(void* address, const void* data, size_t bytes) {
        if (!Contains(address)) return false;
        const size_t offset = reinterpret_cast<uintptr_t>(address) -
                              reinterpret_cast<uintptr_t>(labels.data());
        if (bytes > sizeof(labels) - offset) {
            throw std::out_of_range("PM4 write exceeds VideoOut label storage");
        }
        {
            std::scoped_lock lock{mutex};
            std::memcpy(address, data, bytes);
            // GNM writes the low DWORD of a label to acquire the scanout.
            // A bulk write can cover more than one label.
            const size_t first = (offset + sizeof(u64) - 1) / sizeof(u64);
            for (size_t i = first; i * sizeof(u64) + sizeof(u32) <= offset + bytes; ++i) {
                if (labels[i] == 1) {
                    if (++next_generation == 0) ++next_generation;
                    generations[i] = next_generation;
                }
            }
        }
        changed.notify_all();
        return true;
    }

    Lock Inspect(s32 index) const {
        std::scoped_lock lock{mutex};
        if (index < 0 || static_cast<size_t>(index) >= labels.size()) return {};
        return {generations[index], labels[index]};
    }

    bool Test(auto&& predicate) const {
        std::scoped_lock lock{mutex};
        return predicate();
    }

    void Wait(auto&& predicate) {
        std::unique_lock lock{mutex};
        changed.wait(lock, predicate);
    }

    void ResetBuffer(s32 index, bool clear_label) {
        {
            std::scoped_lock lock{mutex};
            if (presented.index == index) presented = {};
            generations[index] = 0;
            if (clear_label) labels[index] = 0;
        }
        if (clear_label) changed.notify_all();
    }

    void ResetAll() {
        {
            std::scoped_lock lock{mutex};
            labels.fill(0);
            generations.fill(0);
            presented = {};
        }
        changed.notify_all();
    }

    void Present(s32 index, u64 generation, bool eop, u64 vblank) {
        std::scoped_lock lock{mutex};
        ReleasePresented();
        if (index >= 0) {
            presented = {index, generation, eop && generation ? std::optional{vblank + 1}
                                                              : std::nullopt};
        }
    }

    void RetireAtVblank(u64 vblank) {
        std::scoped_lock lock{mutex};
        if (presented.due && vblank >= *presented.due) ReleasePresented();
    }

private:
    void ReleasePresented() {
        if (presented.index < 0) return;
        if (generations[presented.index] == presented.generation) {
            labels[presented.index] = 0;
            changed.notify_all();
        }
        presented = {};
    }

    struct Scanout {
        s32 index{-1};
        u64 generation{};
        std::optional<u64> due;
    };

    std::array<u64, MaxDisplayBuffers> labels{};
    std::array<u64, MaxDisplayBuffers> generations{};
    u64 next_generation{};
    Scanout presented;
    mutable std::mutex mutex;
    std::condition_variable changed;
};

} // namespace Libraries::VideoOut
