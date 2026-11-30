// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>
#include <csignal>
#include <sys/mman.h>
#include <unistd.h>
#include "core/file_sys/bounded_file_read.h"

namespace {
using Core::FileSys::FileReadBuffer;
constexpr u64 Limit = FileReadBuffer::MaxCapacity;
constexpr u64 Guard = 64;
void Require(bool value, const char* text) {
    if (!value) throw std::runtime_error(text);
}

u8 Pattern(u64 index) { return static_cast<u8>((index * 73) ^ (index >> 8) ^ (index >> 17)); }

void CheckContents(const std::vector<u8>& destination, u64 bytes, u64 source_offset = 0) {
    for (u64 i = 0; i < destination.size(); ++i) {
        const auto expected = i >= Guard && i - Guard < bytes ? Pattern(source_offset + i - Guard) : 0xa5;
        Require(destination[i] == expected, "Read changed a payload byte or untouched guard/tail");
    }
}

void CheckFileReads() {
    const u64 length = 4 * Limit + 137;
    std::vector<u8> source(length);
    for (u64 i = 0; i < length; ++i) source[i] = Pattern(i);
    const auto closer = [](FILE* file) { std::fclose(file); };
    std::unique_ptr<FILE, decltype(closer)> file{std::tmpfile(), closer};
    Require(file != nullptr, "tmpfile failed");
    Require(std::fwrite(source.data(), 1, source.size(), file.get()) == source.size(), "write failed");
    std::rewind(file.get());
    FileReadBuffer scratch;
    Require(scratch.Capacity() == 0, "Unused thread has eager staging storage");
    std::vector<u8> destination(length + 2 * Guard, 0xa5);
    u64 calls{};
    const auto read = [&](void* staging, u64 size) -> s64 {
        Require(size <= Limit && staging != destination.data() + Guard,
                "Backend received an oversized chunk or a guest pointer");
        ++calls;
        return std::fread(staging, 1, size, file.get());
    };
    Require(scratch.ReadTo(destination.data() + Guard, length, read) == static_cast<s64>(length),
            "Large regular-file read returned wrong count");
    Require(calls == 5 && scratch.Capacity() <= Limit && std::ftell(file.get()) == static_cast<s64>(length),
            "Large read lost offset, staging bound or chunk progress");
    CheckContents(destination, length);

    // A short final read preserves all bytes after EOF and advances by actual bytes.
    std::fill(destination.begin(), destination.end(), 0xa5);
    Require(std::fseek(file.get(), length - 31, SEEK_SET) == 0, "seek failed");
    Require(scratch.ReadTo(destination.data() + Guard, Limit + 1, read) == 31, "EOF count wrong");
    CheckContents(destination, 31, length - 31);
    Require(std::ftell(file.get()) == static_cast<s64>(length), "EOF offset wrong");
    Require(std::fseek(file.get(), length + 100, SEEK_SET) == 0, "seek beyond EOF failed");
    Require(scratch.ReadTo(destination.data() + Guard, 128, read) == 0, "Beyond EOF read nonzero");
    Require(std::ftell(file.get()) == static_cast<s64>(length + 100), "Beyond EOF moved position");

    // Positional-read callers still save/seek/read/restore around this helper.
    Require(std::fseek(file.get(), 19, SEEK_SET) == 0, "seek failed");
    const auto original = std::ftell(file.get());
    Require(std::fseek(file.get(), 117, SEEK_SET) == 0, "pread seek failed");
    std::fill(destination.begin(), destination.end(), 0xa5);
    Require(scratch.ReadTo(destination.data() + Guard, Limit + 3, read) == Limit + 3,
            "Positional multi-chunk read count wrong");
    Require(std::fseek(file.get(), original, SEEK_SET) == 0 && std::ftell(file.get()) == original,
            "Positional caller could not restore offset");
    CheckContents(destination, Limit + 3, 117);

    FileReadBuffer lazy;
    Require(lazy.ReadTo(nullptr, 0, [&](void*, u64) -> s64 {
        throw std::runtime_error("zero-size read reached backend");
    }) == 0 && lazy.Capacity() == 0, "Zero read allocated staging");
    const auto bound = scratch.Capacity();
    std::array<u8, 1> tiny{};
    Require(scratch.ReadTo(tiny.data(), 1, [](void* out, u64) -> s64 {
        *static_cast<u8*>(out) = 7; return 1;
    }) == 1 && tiny[0] == 7 && scratch.Capacity() == bound,
            "Small reuse grew or lost staging");
    std::printf("BOUNDED_READ regular PASS bytes=%llu max_retained=%llu chunks=5 "
                "eof=1 positional_restore=1 guards=1 lazy_zero=1\n",
                static_cast<unsigned long long>(length), static_cast<unsigned long long>(bound));
}

void CheckShortAndErrors() {
    FileReadBuffer scratch;
    std::vector<u8> destination(2 * Limit + 2 * Guard, 0xa5);
    u64 calls{};
    const auto result = scratch.ReadTo(destination.data() + Guard, 2 * Limit,
        [&](void* out, u64 bytes) -> s64 {
            if (++calls == 2) return -17;
            for (u64 i = 0; i < bytes; ++i) static_cast<u8*>(out)[i] = Pattern(i);
            return bytes;
        });
    Require(result == Limit && calls == 2, "Later error discarded successful partial bytes");
    CheckContents(destination, Limit);
    std::fill(destination.begin(), destination.end(), 0xa5);
    Require(scratch.ReadTo(destination.data() + Guard, 2 * Limit,
                          [](void*, u64) -> s64 { return -23; }) == -23,
            "Initial backend error was not preserved");
    CheckContents(destination, 0);
    calls = 0;
    Require(scratch.ReadTo(destination.data() + Guard, 2 * Limit,
        [&](void* out, u64) -> s64 {
            ++calls;
            for (u64 i = 0; i < 13; ++i) static_cast<u8*>(out)[i] = Pattern(i);
            return 13;
        }) == 13 && calls == 1, "Short read was retried or padded");
    CheckContents(destination, 13);
    using Core::FileSys::FileReadInvalidationSize;
    Require(FileReadInvalidationSize(100, 200, 300) == 0 &&
                FileReadInvalidationSize(100, -1, 300) == 0 &&
                FileReadInvalidationSize(100, 100, 300) == 0 &&
                FileReadInvalidationSize(100, 90, 300) == 10 &&
                FileReadInvalidationSize(100, 90, 3) == 3,
            "Invalidation range underflow or clamping regression");
    std::puts("BOUNDED_READ short_error PASS initial_error=1 partial_error=1 short_not_retried=1 eof_no_underflow=1");
}

void* protected_page{};
size_t page_size{};
volatile sig_atomic_t faults{};
void WriteFault(int signal, siginfo_t* info, void*) {
    const auto address = reinterpret_cast<std::uintptr_t>(info->si_addr);
    const auto page = reinterpret_cast<std::uintptr_t>(protected_page);
    if (address < page || address >= page + page_size ||
        ::mprotect(protected_page, page_size, PROT_READ | PROT_WRITE) != 0) {
        _exit(128 + signal);
    }
    faults = faults + 1;
}

void CheckProtectedGuestCopy() {
    page_size = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    protected_page = ::mmap(nullptr, page_size, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Require(protected_page != MAP_FAILED, "Guest page mmap failed");
    std::memset(protected_page, 0xa5, page_size);
    struct sigaction action{}, old_segv{}, old_bus{};
    action.sa_sigaction = WriteFault;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    Require(::sigaction(SIGSEGV, &action, &old_segv) == 0 &&
                ::sigaction(SIGBUS, &action, &old_bus) == 0, "Guest write handler setup failed");
    Require(::mprotect(protected_page, page_size, PROT_READ) == 0, "Guest protect failed");
    FileReadBuffer scratch;
    const auto got = scratch.ReadTo(static_cast<u8*>(protected_page) + Guard, 113,
        [&](void* staging, u64 bytes) -> s64 {
            Require(staging != static_cast<u8*>(protected_page) + Guard,
                    "Backend writes directly into protected guest memory");
            for (u64 i = 0; i < bytes; ++i) static_cast<u8*>(staging)[i] = Pattern(i);
            return bytes;
        });
    Require(::sigaction(SIGSEGV, &old_segv, nullptr) == 0 &&
                ::sigaction(SIGBUS, &old_bus, nullptr) == 0, "Handler restoration failed");
    Require(got == 113 && faults == 1, "CPU publication did not fault exactly once");
    for (u64 i = 0; i < page_size; ++i) {
        const auto expected = i >= Guard && i - Guard < 113 ? Pattern(i - Guard) : 0xa5;
        Require(static_cast<u8*>(protected_page)[i] == expected, "Protected copy damaged guards");
    }
    Require(::munmap(protected_page, page_size) == 0, "Guest unmap failed");
    std::puts("BOUNDED_READ protected_guest PASS cpu_memcpy_fault=1 untouched_bytes=1");
}
} // namespace

int main() {
    try {
        CheckFileReads();
        CheckShortAndErrors();
        CheckProtectedGuestCopy();
        std::puts("BOUNDED_FILE_READ_CONTRACT PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "BOUNDED_FILE_READ_CONTRACT FAIL: %s\n", error.what());
        return 1;
    }
}
