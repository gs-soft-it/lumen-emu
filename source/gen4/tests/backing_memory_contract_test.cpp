// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <vector>
#include "core/backing_memory.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
void Require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

void CheckBytes(const std::uint8_t* data, std::size_t capacity,
                std::size_t offset, std::size_t size, std::uint8_t sentinel) {
    for (std::size_t i = 0; i != capacity; ++i) {
        Require(data[i] == (i >= offset && i - offset < size ? 0 : sentinel),
                "Zero range or adjacent sentinel mismatch");
    }
}

void CheckPortableFallback() {
    std::vector<std::uint8_t> bytes(65536, 0x73);
    const auto size = bytes.size();
    Require(Core::ZeroSharedBackingMemory(bytes.data(), size, 113, 15017, -1),
            "Fallback rejected valid range");
    CheckBytes(bytes.data(), size, 113, 15017, 0x73);
    const auto previous = bytes;
    Require(!Core::ZeroSharedBackingMemory(bytes.data(), size, size - 4, 5, -1),
            "Out-of-bounds range accepted");
    Require(!Core::ZeroSharedBackingMemory(bytes.data(), size,
                std::numeric_limits<std::size_t>::max() - 2, 8, -1),
            "Overflowing range accepted");
    Require(Core::ZeroSharedBackingMemory(bytes.data(), size, size, 0, -1),
            "Empty range rejected");
    Require(bytes == previous, "Invalid or empty range changed bytes");
}

#if !defined(_WIN32)
struct Backing {
    static constexpr std::size_t Size = 64 * 1024 * 1024;
    int fd{-1};
    std::uint8_t* base{};
    std::uint8_t* alias{};
    Backing() {
#if defined(__linux__)
        fd = memfd_create("lumen-zero-backing-test", 0);
#else
        char name[96];
        std::snprintf(name, sizeof(name), "/lumen-zero-backing-%ld", static_cast<long>(getpid()));
        fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd >= 0) shm_unlink(name);
#endif
        Require(fd >= 0 && ftruncate(fd, Size) == 0, "Backing creation failed");
        base = Map();
        alias = Map();
    }
    ~Backing() {
        if (base) munmap(base, Size);
        if (alias) munmap(alias, Size);
        if (fd >= 0) close(fd);
    }
    std::uint8_t* Map() const {
        auto* mapping = mmap(nullptr, Size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        Require(mapping != MAP_FAILED, "Backing alias creation failed");
        return static_cast<std::uint8_t*>(mapping);
    }
    std::uint64_t AllocatedBytes() const {
        struct stat value{};
        Require(fstat(fd, &value) == 0 && value.st_size == Size,
                "Backing length changed or stat failed");
        return static_cast<std::uint64_t>(value.st_blocks) * 512;
    }
};

void CheckSharedBacking() {
    Backing backing;
    const auto page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    Require(page > 0 && page < Backing::Size / 16, "Invalid host page size");
    Require(Core::ZeroSharedBackingMemory(backing.base, Backing::Size, 0,
                                         Backing::Size, backing.fd), "Empty backing zero failed");
#if defined(__linux__)
    Require(backing.AllocatedBytes() == 0, "Zeroing fresh backing committed pages");
#endif
    std::memset(backing.base, 0xA7, Backing::Size);
    const auto before = backing.AllocatedBytes();
    const std::size_t offset = 4 * page, size = Backing::Size / 2;
    Require(Core::ZeroSharedBackingMemory(backing.base, Backing::Size, offset, size, backing.fd),
            "Aligned backing zero failed");
    const auto after = backing.AllocatedBytes();
#if defined(__linux__)
    Require(before >= size && after <= before - size,
            "Aligned zero retained released memfd pages");
#endif
    CheckBytes(backing.alias, Backing::Size, offset, size, 0xA7);
    munmap(backing.alias, Backing::Size);
    backing.alias = backing.Map();
    CheckBytes(backing.alias, Backing::Size, offset, size, 0xA7);
    backing.alias[offset + page] = 0x16;
    Require(backing.base[offset + page] == 0x16, "Alias lost shared identity after decommit");
    Require(Core::ZeroSharedBackingMemory(backing.base, Backing::Size, offset, size, backing.fd),
            "Reused backing zero failed");
    CheckBytes(backing.alias, Backing::Size, offset, size, 0xA7);

    const std::size_t small_capacity = 16 * page;
    std::memset(backing.base, 0x4B, small_capacity);
    Require(Core::ZeroSharedBackingMemory(backing.base, Backing::Size,
                                         page + 17, 4 * page + 11, backing.fd),
            "Unaligned backing zero failed");
    CheckBytes(backing.alias, small_capacity, page + 17, 4 * page + 11, 0x4B);
    std::memset(backing.base, 0x2C, small_capacity);
    Require(Core::ZeroSharedBackingMemory(backing.base, Backing::Size,
                                         page + 23, 17, backing.fd),
            "Partial-page backing zero failed");
    CheckBytes(backing.alias, small_capacity, page + 23, 17, 0x2C);

    // A valid mapping with a non-punchable descriptor must keep the same byte
    // semantics, without treating the failed syscall as successful decommit.
    const int non_backing_fd = open("/dev/null", O_RDWR);
    Require(non_backing_fd >= 0, "Cannot open non-punchable descriptor");
    std::memset(backing.base, 0x35, small_capacity);
    Require(Core::ZeroSharedBackingMemory(backing.base, Backing::Size,
                                         page, 3 * page, non_backing_fd),
            "Failed-decommit fallback rejected range");
    close(non_backing_fd);
    CheckBytes(backing.alias, small_capacity, page, 3 * page, 0x35);
    std::printf("shared backing: page=%zu bytes_before=%llu bytes_after=%llu released=%llu\n",
                page, static_cast<unsigned long long>(before),
                static_cast<unsigned long long>(after),
                static_cast<unsigned long long>(before >= after ? before - after : 0));
}
#endif
} // namespace

int main() {
    try {
        CheckPortableFallback();
#if !defined(_WIN32)
        CheckSharedBacking();
#endif
        std::puts("PASS: backing zeroing, aliases, reuse, boundaries and fallback");
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return EXIT_FAILURE;
    }
}
