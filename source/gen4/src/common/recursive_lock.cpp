// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <boost/container/small_vector.hpp>
#include "common/assert.h"
#include "common/recursive_lock.h"

namespace Common::Detail {

struct RecursiveLockState {
    void* mutex;
    RecursiveLockType type;
    unsigned count;
};

// Most callers hold one lock. Keep nested ownership on the thread even when the
// number of distinct locks exceeds the inline capacity.
thread_local boost::container::small_vector<RecursiveLockState, 4> g_recursive_locks;

bool IncrementRecursiveLock(void* mutex, RecursiveLockType type) {
    const auto it = std::ranges::find(g_recursive_locks, mutex, &RecursiveLockState::mutex);
    if (it == g_recursive_locks.end()) {
        g_recursive_locks.push_back({mutex, type, 1});
        return true;
    }
    ASSERT(it->type == type);
    ++it->count;
    return false;
}

bool DecrementRecursiveLock(void* mutex, RecursiveLockType type) {
    const auto it = std::ranges::find(g_recursive_locks, mutex, &RecursiveLockState::mutex);
    ASSERT_OR_EXECUTE(it != g_recursive_locks.end() && it->type == type && it->count, {
        return false;
    });
    if (--it->count) {
        return false;
    }
    *it = g_recursive_locks.back();
    g_recursive_locks.pop_back();
    return true;
}

} // namespace Common::Detail
