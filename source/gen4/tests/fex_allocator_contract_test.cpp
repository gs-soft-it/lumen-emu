// SPDX-FileCopyrightText: Copyright 2026 Lumen Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include <FEXCore/Utils/AllocatorHooks.h>

#include <algorithm>
#include <array>
#include <barrier>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <thread>
#include <unistd.h>

#define CHECK(expression) do { if (!(expression)) { \
    std::fprintf(stderr, "FAIL line=%d: %s\n", __LINE__, #expression); std::abort(); \
} } while (0)

namespace {
namespace Alloc = FEXCore::Allocator;

std::uint8_t Byte(std::uint8_t seed, std::size_t index) {
    return static_cast<std::uint8_t>(seed + 17 * index + (index >> 7));
}

void Fill(void* pointer, std::size_t size, std::uint8_t seed) {
    auto* bytes = static_cast<std::uint8_t*>(pointer);
    for (std::size_t index = 0; index < size; ++index) bytes[index] = Byte(seed, index);
}

void Verify(const void* pointer, std::size_t size, std::uint8_t seed) {
    const auto* bytes = static_cast<const std::uint8_t*>(pointer);
    for (std::size_t index = 0; index < size; ++index) CHECK(bytes[index] == Byte(seed, index));
}

void CheckAligned(const void* pointer, std::size_t alignment) {
    CHECK(pointer != nullptr);
    CHECK(reinterpret_cast<std::uintptr_t>(pointer) % alignment == 0);
}

void CheckScalarAllocations() {
    void* pointer = Alloc::malloc(3688);
    CheckAligned(pointer, alignof(std::max_align_t));
    CHECK(Alloc::malloc_usable_size(pointer) >= 3688);
    Fill(pointer, 3688, 31);
    void* grown = Alloc::realloc(pointer, 16384);
    CHECK(grown != nullptr);
    Verify(grown, 3688, 31);
    Fill(grown, 16384, 79);
    void* shrunk = Alloc::realloc(grown, 513);
    CHECK(shrunk != nullptr);
    Verify(shrunk, 513, 79);
    Alloc::free(shrunk);

    pointer = Alloc::realloc(nullptr, 257);
    CheckAligned(pointer, alignof(std::max_align_t));
    Fill(pointer, 257, 7);
    Verify(pointer, 257, 7);
    Alloc::free(pointer);

    constexpr std::size_t Count = 37, Element = 113;
    pointer = Alloc::calloc(Count, Element);
    CHECK(pointer != nullptr);
    for (std::size_t index = 0; index < Count * Element; ++index)
        CHECK(static_cast<std::uint8_t*>(pointer)[index] == 0);
    Fill(pointer, Count * Element, 53);
    Verify(pointer, Count * Element, 53);
    Alloc::free(pointer);
    Alloc::free(nullptr);
    Alloc::aligned_free(nullptr);
}

void CheckAlignedAllocations(std::size_t page) {
    for (const auto alignment : std::array<std::size_t, 5>{8, alignof(std::max_align_t), 64, 256, page}) {
        const auto size = alignment + 37;
        void* pointer = Alloc::memalign(alignment, size);
        CheckAligned(pointer, alignment);
        Fill(pointer, size, 11);
        Verify(pointer, size, 11);
        Alloc::free(pointer);

        pointer = nullptr;
        CHECK(Alloc::posix_memalign(&pointer, alignment, size) == 0);
        CheckAligned(pointer, alignment);
        Fill(pointer, size, 23);
        Verify(pointer, size, 23);
        Alloc::free(pointer);

        const auto aligned_size = alignment * 2;
        pointer = Alloc::aligned_alloc(alignment, aligned_size);
        CheckAligned(pointer, alignment);
        Fill(pointer, aligned_size, 43);
        Verify(pointer, aligned_size, 43);
        Alloc::aligned_free(pointer);
    }
    // This is the actual small, valid aligned request on the failed compiler path.
    void* pointer = Alloc::aligned_alloc(8, 3688);
    CheckAligned(pointer, 8);
    Fill(pointer, 3688, 89);
    Verify(pointer, 3688, 89);
    Alloc::aligned_free(pointer);

    errno = EDOM;
    pointer = Alloc::valloc(page + 37);
#ifdef __ANDROID__
    CHECK(errno == EDOM);
#endif
    CheckAligned(pointer, page);
    Fill(pointer, page + 37, 101);
    Verify(pointer, page + 37, 101);
    Alloc::free(pointer);
}

void CheckErrors() {
    std::array<std::uint8_t, 16> sentinel{};
    for (const auto alignment : {std::size_t{3}, sizeof(void*) / 2}) {
        void* output = sentinel.data();
        errno = EDOM;
        CHECK(Alloc::posix_memalign(&output, alignment, 64) == EINVAL);
        CHECK(output == sentinel.data());
        CHECK(errno == EDOM);
    }
    // The product overflows size_t, so this must fail without requesting huge RAM.
    const auto count = std::numeric_limits<std::size_t>::max() / 16 + 1;
    errno = 0;
    CHECK(Alloc::calloc(count, 16) == nullptr);
    CHECK(errno == ENOMEM);
}

struct Block {
    void* pointer{};
    std::size_t size{};
    std::uint8_t seed{};
    bool aligned{};
};

Block Allocate(unsigned kind, std::size_t worker, std::size_t round, std::size_t page) {
    Block block{nullptr, 4096 + (worker * 193 + round * 257) % 8192,
                static_cast<std::uint8_t>(worker * 13 + round * 7), false};
    const auto alignment = std::array<std::size_t, 4>{16, 64, 256, page}[(worker + round) % 4];
    switch (kind) {
    case 0: block.pointer = Alloc::malloc(block.size); break;
    case 1:
        block.pointer = Alloc::calloc(block.size, 1);
        CHECK(block.pointer != nullptr);
        for (std::size_t i = 0; i < block.size; ++i)
            CHECK(static_cast<std::uint8_t*>(block.pointer)[i] == 0);
        break;
    case 2: {
        const auto initial = block.size / 2;
        void* before = Alloc::malloc(initial);
        CHECK(before != nullptr);
        Fill(before, initial, block.seed);
        block.pointer = Alloc::realloc(before, block.size);
        CHECK(block.pointer != nullptr);
        Verify(block.pointer, initial, block.seed);
        break;
    }
    case 3:
        block.pointer = Alloc::memalign(alignment, block.size);
        CheckAligned(block.pointer, alignment);
        break;
    case 4:
        CHECK(Alloc::posix_memalign(&block.pointer, alignment, block.size) == 0);
        CheckAligned(block.pointer, alignment);
        break;
    case 5:
        block.size = (block.size + alignment - 1) / alignment * alignment;
        block.pointer = Alloc::aligned_alloc(alignment, block.size);
        block.aligned = true;
        CheckAligned(block.pointer, alignment);
        break;
    case 6:
        block.pointer = Alloc::valloc(block.size);
        CheckAligned(block.pointer, page);
        break;
    default: CHECK(false);
    }
    CHECK(block.pointer != nullptr);
    Fill(block.pointer, block.size, block.seed);
    return block;
}

void CheckConcurrentOwnership(std::size_t page) {
    constexpr std::size_t Workers = 16, Rounds = 24;
    std::array<Block, Workers> blocks{};
    std::array<std::thread, Workers> workers;
    std::barrier phase(static_cast<std::ptrdiff_t>(Workers));
    for (std::size_t worker = 0; worker < Workers; ++worker) {
        workers[worker] = std::thread([&, worker] {
            Alloc::InitializeThread();
            for (std::size_t round = 0; round < Rounds; ++round) {
                blocks[worker] = Allocate((worker + round) % 7, worker, round, page);
                phase.arrive_and_wait();
                const auto begin = reinterpret_cast<std::uintptr_t>(blocks[worker].pointer);
                const auto end = begin + blocks[worker].size;
                for (std::size_t other = 0; other < Workers; ++other) {
                    if (other == worker) continue;
                    const auto other_begin = reinterpret_cast<std::uintptr_t>(blocks[other].pointer);
                    CHECK(end <= other_begin || other_begin + blocks[other].size <= begin);
                }
                const auto& incoming = blocks[(worker + 1) % Workers];
                Verify(incoming.pointer, incoming.size, incoming.seed);
                phase.arrive_and_wait();
                // A different thread releases each allocation after every reader finishes.
                if (incoming.aligned) Alloc::aligned_free(incoming.pointer);
                else Alloc::free(incoming.pointer);
                phase.arrive_and_wait();
            }
        });
    }
    for (auto& worker : workers) worker.join();
}
} // namespace

int main() {
    const auto queried_page = sysconf(_SC_PAGESIZE);
    CHECK(queried_page > 0 && queried_page <= 65536);
    const auto page = static_cast<std::size_t>(queried_page);
    CHECK((page & (page - 1)) == 0 && page >= sizeof(void*));
    Alloc::InitializeThread();
    CheckScalarAllocations();
    CheckAlignedAllocations(page);
    CheckErrors();
    CheckConcurrentOwnership(page);
    std::printf("FEX allocator contracts PASS: scalar/aligned/page allocations, realloc preservation, "
                "calloc zero/overflow, POSIX errors and 16-thread cross-owner release (page=%zu)\n", page);
}
