// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <atomic>
#include <cstdlib>
#include <optional>
#include <thread>
#include "common/recursive_lock.h"
#include "common/shared_first_mutex.h"

namespace {
void Require(bool condition) {
    if (!condition) std::abort();
}

bool WriterCanLock(Common::SharedFirstMutex& mutex) {
    bool acquired{};
    std::thread writer([&] {
        acquired = mutex.try_lock();
        if (acquired) mutex.unlock();
    });
    writer.join();
    return acquired;
}
} // namespace

int main() {
    using Mutex = Common::SharedFirstMutex;
    using Shared = Common::RecursiveSharedLock<Mutex>;
    std::array<Mutex, 12> mutexes;
    std::array<std::optional<Shared>, 12> held;
    for (unsigned i = 0; i < held.size(); ++i) held[i].emplace(mutexes[i]);

    // Reenter a pre-growth entry and erase an unrelated middle entry while
    // other records, including entries beyond the inline capacity, are live.
    {
        Shared nested{mutexes[0]};
        held[3].reset();
        Require(WriterCanLock(mutexes[3]));
        held[3].emplace(mutexes[3]);
        Require(!WriterCanLock(mutexes[0]));
        Require(!WriterCanLock(mutexes[11]));
    }
    Require(!WriterCanLock(mutexes[0]));
    for (auto& guard : held) guard.reset();
    for (auto& mutex : mutexes) Require(WriterCanLock(mutex));

    // A shared owner on another thread must acquire its own underlying lock
    // even when the same mutex is entered recursively on this thread.
    std::optional<Shared> first, second;
    first.emplace(mutexes[0]);
    second.emplace(mutexes[0]);
    std::atomic_bool reader_entered{}, release_reader{};
    std::thread reader([&] {
        Shared shared{mutexes[0]};
        reader_entered.store(true);
        reader_entered.notify_one();
        release_reader.wait(false);
    });
    reader_entered.wait(false);
    second.reset();
    first.reset();
    Require(!WriterCanLock(mutexes[0]));
    release_reader.store(true);
    release_reader.notify_one();
    reader.join();
    Require(WriterCanLock(mutexes[0]));

    {
        Common::RecursiveScopedLock outer{mutexes[0]};
        { Common::RecursiveScopedLock inner{mutexes[0]}; }
        Require(!WriterCanLock(mutexes[0]));
    }
    Require(WriterCanLock(mutexes[0]));
}
