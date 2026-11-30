// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

#if defined(__linux__)
#include <fcntl.h>
#include <linux/falloc.h>
#include <unistd.h>
#endif

namespace Core {

// The caller owns the backing and excludes accesses while its contents change.
// Keep the shared object and all aliases intact. Only ranges whose contents
// already have to become zero may use this operation, never a plain unmap of
// direct memory that still belongs to the guest.
inline bool ZeroSharedBackingMemory(std::uint8_t* base, std::size_t capacity,
                                    std::size_t offset, std::size_t size, int fd) {
    if (offset > capacity || size > capacity - offset || (!base && size)) {
        return false;
    }
    if (!size) {
        return true;
    }
#if defined(__linux__)
    static const long host_page_size = sysconf(_SC_PAGESIZE);
    if (fd >= 0 && host_page_size > 0) {
        const auto page = static_cast<std::size_t>(host_page_size);
        const auto prefix = std::min(size, (page - offset % page) % page);
        const auto begin = offset + prefix;
        const auto bytes = (size - prefix) / page * page;
        if (bytes && begin <= static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) &&
            bytes <= static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) - begin &&
            fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                      static_cast<off_t>(begin), static_cast<off_t>(bytes)) == 0) {
            // Partial host pages can belong to adjacent allocations. Preserve
            // their other bytes and avoid faulting the discarded interior back in.
            std::memset(base + offset, 0, prefix);
            std::memset(base + begin + bytes, 0, size - prefix - bytes);
            return true;
        }
    }
#else
    (void)fd;
#endif
    // Unsupported backing/host and failed decommit retain the existing zeroing
    // semantics. A failed punch never authorizes skipping publication of zeros.
    std::memset(base + offset, 0, size);
    return true;
}

} // namespace Core
