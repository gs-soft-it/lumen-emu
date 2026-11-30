// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include "common/types.h"

namespace Core::FileSys {

// Kernel reads stage in ordinary host storage: writing directly to protected
// guest pages cannot run the CPU fault handler that an explicit memcpy can.
// Bound that storage even when a worker reads a large asset in one call.
class FileReadBuffer {
public:
    static constexpr u64 MaxCapacity = 256 * 1024;

    u64 Capacity() const { return capacity; }

    template <typename Read>
    s64 ReadTo(void* destination, u64 requested, Read&& read) {
        if (requested == 0) return 0;
        if (requested > static_cast<u64>(std::numeric_limits<s64>::max())) return -1;
        const auto needed = std::min(requested, MaxCapacity);
        if (capacity < needed) {
            storage = std::make_unique_for_overwrite<u8[]>(needed);
            capacity = needed;
        }
        u64 total{};
        while (total < requested) {
            const u64 chunk = std::min(requested - total, capacity);
            const s64 count = read(storage.get(), chunk);
            if (count < 0) return total != 0 ? static_cast<s64>(total) : count;
            if (static_cast<u64>(count) > chunk) return total != 0 ? static_cast<s64>(total) : -1;
            if (count == 0) break;
            std::memcpy(static_cast<u8*>(destination) + total, storage.get(), count);
            total += count;
            // A short backend read is observable: never retry it into a full
            // read or copy untouched staging bytes into the guest tail.
            if (static_cast<u64>(count) != chunk) break;
        }
        return static_cast<s64>(total);
    }

private:
    std::unique_ptr<u8[]> storage;
    u64 capacity{};
};

inline u64 FileReadInvalidationSize(u64 file_size, s64 position, u64 requested) {
    if (position < 0 || static_cast<u64>(position) >= file_size) return 0;
    return std::min(requested, file_size - static_cast<u64>(position));
}

} // namespace Core::FileSys
