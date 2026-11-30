// SPDX-License-Identifier: MIT
#pragma once

// Forced into the upstream allocator-wrapper translation unit only. Bionic
// exposes posix_memalign, but does not declare the legacy valloc interface.
#if !defined(__ANDROID__)
#error "The FEX allocator compatibility header is Android-only"
#endif

#include <cerrno>
#include <cstdlib>
#include <unistd.h>

static inline void* valloc(size_t size) {
    const int saved_errno = errno;
    errno = 0;
    const long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
        if (errno == 0) errno = EINVAL;
        return nullptr;
    }
    void* result = nullptr;
    const int error = posix_memalign(&result, static_cast<size_t>(page_size), size);
    if (error != 0) {
        errno = error;
        return nullptr;
    }
    errno = saved_errno;
    return result;
}
