// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <mach/mach.h>
#if !TARGET_OS_IPHONE
#include <mach/mach_vm.h>
#endif
#elif defined(__linux__)
#include <fcntl.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace Common {

// Use the kernel to copy from a mapping which can have restricted host access.
// Failures and short reads must never be treated as a complete snapshot.
inline std::ptrdiff_t ReadSelfMemory(std::uintptr_t address, void* destination,
                                     std::size_t size, int& error) noexcept {
    if (address == 0 || size > INT64_MAX || address > INT64_MAX - size) {
        error = EINVAL;
        return -1;
    }
#if defined(__APPLE__)
#if TARGET_OS_IPHONE
    vm_size_t copied = 0;
    const kern_return_t result = vm_read_overwrite(
        mach_task_self(), address, size, reinterpret_cast<vm_address_t>(destination), &copied);
#else
    mach_vm_size_t copied = 0;
    const kern_return_t result = mach_vm_read_overwrite(
        mach_task_self(), address, size, reinterpret_cast<mach_vm_address_t>(destination), &copied);
#endif
    error = result;
    return result == KERN_SUCCESS ? static_cast<std::ptrdiff_t>(copied) : -1;
#elif defined(__linux__)
    const int memory_fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    if (memory_fd < 0) {
        error = errno;
        return -1;
    }
    const ssize_t bytes = pread(memory_fd, destination, size, static_cast<off_t>(address));
    error = bytes < 0 ? errno : 0;
    close(memory_fd);
    return bytes;
#elif defined(_WIN32)
    SIZE_T copied{};
    if (!::ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
                             destination, size, &copied)) {
        error = static_cast<int>(GetLastError());
        return -1;
    }
    error = 0;
    return static_cast<std::ptrdiff_t>(copied);
#else
    error = ENOTSUP;
    return -1;
#endif
}

} // namespace Common
