// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <new>
#include <stdexcept>
#include <string_view>
#include <vector>
#include <boost/container/small_vector.hpp>
#include "video_core/multi_level_page_table.h"

namespace {
thread_local bool record_allocations{};
thread_local std::size_t largest_allocation{}, allocated_bytes{}, allocation_count{};
void Require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
void Record(std::size_t size) {
    if (record_allocations) {
        largest_allocation = std::max(largest_allocation, size);
        allocated_bytes += size;
        ++allocation_count;
    }
}
struct Meter {
    Meter() {
        largest_allocation = allocated_bytes = allocation_count = 0;
        record_allocations = true;
    }
    ~Meter() { record_allocations = false; }
};
} // namespace

void* operator new(std::size_t size) {
    auto* result = std::malloc(size ? size : 1);
    if (!result) throw std::bad_alloc{};
    Record(size);
    return result;
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* value) noexcept { std::free(value); }
void operator delete[](void* value) noexcept { std::free(value); }
void operator delete(void* value, std::size_t) noexcept { std::free(value); }
void operator delete[](void* value, std::size_t) noexcept { std::free(value); }

namespace {
// Exercise the scalar buffer table and inline-vector texture table shapes.
// The entry ids are ordinary uint32_t so the oracle is independent of cache
// allocation/lifecycle. Both instantiate the production page-table/pool code.
struct ScalarTraits {
    using Entry = std::uint32_t;
    static constexpr std::size_t AddressSpaceBits = 40, FirstLevelBits = 16, PageBits = 14;
};
struct VectorTraits {
    using Entry = boost::container::small_vector<std::uint32_t, 16>;
    static constexpr std::size_t AddressSpaceBits = 40, FirstLevelBits = 10, PageBits = 20;
};

void CheckScalarTable() {
    Meter meter;
    VideoCore::MultiLevelPageTable<ScalarTraits> table;
    const auto initial = allocated_bytes;
    Require(largest_allocation <= 1024 * 1024 + 64, "Scalar table reserves oversized eager pool");
    record_allocations = false;
    std::map<std::size_t, std::uint32_t> expected;
    std::vector<std::pair<std::size_t, std::uint32_t*>> addresses;
    constexpr std::size_t count = 779;
    addresses.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t page = ((i * 701) % 65536) * 1024 + (i * 29) % 1024;
        const auto value = static_cast<std::uint32_t>(0x12345 + i * 97);
        Require(table.find(page) == nullptr, "find allocated an absent scalar page");
        record_allocations = true;
        auto& slot = table[page];
        record_allocations = false;
        Require(slot == 0, "New scalar page not value-initialized");
        slot = value;
        addresses.emplace_back(page, &slot);
        expected.emplace(page, value);
    }
    for (const auto& [page, address] : addresses) {
        Require(table.find(page) == address && *address == expected.at(page),
                "Scalar pointer/content changed across pool growth");
        const auto prior_count = allocation_count;
        record_allocations = true;
        table[page] ^= 0xFE;
        record_allocations = false;
        Require(allocation_count == prior_count, "Reusing scalar page allocated another chunk");
        Require(*address == (expected.at(page) ^ 0xFE), "Scalar reuse changed wrong entry");
    }
    Require(largest_allocation <= 1024 * 1024 + 64 && allocated_bytes < 8 * 1024 * 1024,
            "Sparse scalar table exceeds working-set allocation bound");
    std::printf("scalar_table initial_bytes=%zu tracked_allocated_bytes=%zu allocations=%zu "
                "largest_allocation=%zu live_pages=%zu\n", initial, allocated_bytes,
                allocation_count, largest_allocation, count);
}

void CheckVectorTable() {
    Meter meter;
    VideoCore::MultiLevelPageTable<VectorTraits> table;
    const auto initial = allocated_bytes;
    Require(largest_allocation <= 1024 * 1024, "Texture-shaped table reserves oversized eager pool");
    record_allocations = false;
    std::map<std::size_t, std::vector<std::uint32_t>> expected;
    std::vector<std::pair<std::size_t, VectorTraits::Entry*>> addresses;
    constexpr std::size_t count = 97;
    addresses.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t page = ((i * 37) % 1024) * 1024 + (i * 73) % 1024;
        Require(table.find(page) == nullptr, "find allocated an absent vector page");
        record_allocations = true;
        auto& slot = table[page];
        record_allocations = false;
        Require(slot.empty(), "New vector page not value-initialized");
        auto& oracle = expected[page];
        for (std::uint32_t j = 0; j < i % 29 + 1; ++j) {
            const auto value = static_cast<std::uint32_t>(i * 257 + j);
            slot.push_back(value);
            oracle.push_back(value);
        }
        addresses.emplace_back(page, &slot);
    }
    for (const auto& [page, address] : addresses) {
        const auto& oracle = expected.at(page);
        Require(table.find(page) == address &&
                std::equal(address->begin(), address->end(), oracle.begin(), oracle.end()),
                "Vector pointer/content changed across pool growth");
        const auto prior_count = allocation_count;
        record_allocations = true;
        table[page].clear();
        record_allocations = false;
        Require(allocation_count == prior_count && address->empty(),
                "Clearing existing vector page allocated or changed identity");
    }
    Require(largest_allocation <= 1024 * 1024 && allocated_bytes < 12 * 1024 * 1024,
            "Sparse texture-shaped table exceeds working-set allocation bound");
    std::printf("vector_table entry_bytes=%zu page_bytes=%zu initial_bytes=%zu "
                "tracked_allocated_bytes=%zu allocations=%zu largest_allocation=%zu live_pages=%zu\n",
                sizeof(VectorTraits::Entry), 1024 * sizeof(VectorTraits::Entry), initial,
                allocated_bytes, allocation_count, largest_allocation, count);
}

struct LifetimeEntry {
    static inline std::size_t live{}, created{}, destroyed{};
    std::uint64_t value{};
    LifetimeEntry() { ++live; ++created; }
    ~LifetimeEntry() { --live; ++destroyed; }
};
struct LargePageTraits {
    using Entry = LifetimeEntry;
    // Only two possible L1 pages, each individually larger than the byte budget.
    static constexpr std::size_t AddressSpaceBits = 20, FirstLevelBits = 1, PageBits = 1;
};
struct TinyTableTraits {
    using Entry = LifetimeEntry;
    static constexpr std::size_t AddressSpaceBits = 4, FirstLevelBits = 1, PageBits = 2;
};

void CheckLargePageAndLifetime() {
    constexpr std::size_t entries_per_page = 1ULL << 18;
    Meter meter;
    {
        VideoCore::MultiLevelPageTable<LargePageTraits> table;
        Require(LifetimeEntry::live == 0, "Pool eagerly constructed unused entries");
        Require(largest_allocation <= entries_per_page * sizeof(LifetimeEntry) + 64,
                "Large page allocated more than one page per chunk");
        auto* first = &table[17];
        first->value = 0xABCDEF;
        Require(LifetimeEntry::live == entries_per_page, "Wrong constructed first-page extent");
        table[entries_per_page + 31].value = 0x123456;
        Require(table.find(17) == first && first->value == 0xABCDEF &&
                LifetimeEntry::live == entries_per_page * 2, "Large-page growth changed objects");
    }
    Require(LifetimeEntry::live == 0 && LifetimeEntry::created == LifetimeEntry::destroyed,
            "Constructed page entries not destroyed exactly once");
    {
        Meter tiny_meter;
        VideoCore::MultiLevelPageTable<TinyTableTraits> table;
        Require(largest_allocation < 1024, "Small table pool exceeds the full address space");
        table[0].value = 1;
        table[3].value = 2;
    }
    Require(LifetimeEntry::live == 0 && LifetimeEntry::created == LifetimeEntry::destroyed,
            "Tiny table entry lifetime mismatch");
}

struct HeapLeaf {
    static inline std::size_t live{};
    std::uint32_t value;
    explicit HeapLeaf(std::uint32_t value_) : value{value_} { ++live; }
    ~HeapLeaf() { --live; }
};
struct HeapPayload {
    static inline std::size_t live{}, created{}, destroyed{};
    boost::container::small_vector<std::unique_ptr<HeapLeaf>, 2> leaves;
    explicit HeapPayload(std::uint32_t seed, bool fail = false) {
        for (std::uint32_t i = 0; i < 9; ++i) {
            leaves.push_back(std::make_unique<HeapLeaf>(seed + i));
        }
        if (fail) throw std::runtime_error("requested constructor failure");
        ++live;
        ++created;
    }
    ~HeapPayload() { --live; ++destroyed; }
};

void CheckPoolOwnedHeapLifetime() {
    {
        Common::ObjectPool<HeapPayload> pool{3};
        std::array<HeapPayload*, 8> stable{};
        for (std::uint32_t i = 0; i < stable.size(); ++i) stable[i] = pool.Create(i * 100);
        Require(HeapPayload::live == 8 && HeapLeaf::live == 72,
                "Pool growth lost constructed heap payloads");
        for (std::uint32_t i = 0; i < stable.size(); ++i) {
            Require(stable[i]->leaves[8]->value == i * 100 + 8,
                    "Chunk moves relocated or damaged live objects");
        }
        pool.ReleaseContents(); // Full root: merge the three old chunks.
        Require(HeapPayload::live == 0 && HeapLeaf::live == 0,
                "ReleaseContents leaked full-root heap payloads");
        (void)pool.Create(30);
        (void)pool.Create(40);
        pool.ReleaseContents(); // Partial root: preserve its allocation and reset it.
        Require(HeapPayload::live == 0 && HeapLeaf::live == 0,
                "ReleaseContents leaked partial-root heap payloads");
        bool caught{};
        try { (void)pool.Create(50, true); }
        catch (const std::runtime_error&) { caught = true; }
        Require(caught && HeapPayload::live == 0 && HeapLeaf::live == 0,
                "Throwing construction left an active object");
        auto* replacement = pool.Create(60);
        Require(replacement->leaves[8]->value == 68, "Failed slot cannot be reused");
        for (std::uint32_t i = 0; i < 12; ++i) (void)pool.Create(i);
    }
    Require(HeapPayload::live == 0 && HeapLeaf::live == 0 &&
                HeapPayload::created == HeapPayload::destroyed,
            "Destructor leaked or double-destroyed reconstructed heap payloads");
    std::printf("pool_heap_lifetime created=%zu destroyed=%zu live_leaves=%zu\n",
                HeapPayload::created, HeapPayload::destroyed, HeapLeaf::live);
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc > 1 && std::string_view{argv[1]} == "--allocation-only") {
            {
                Meter meter;
                VideoCore::MultiLevelPageTable<ScalarTraits> table;
                std::printf("scalar_initial bytes=%zu largest=%zu allocations=%zu\n",
                            allocated_bytes, largest_allocation, allocation_count);
            }
            {
                Meter meter;
                VideoCore::MultiLevelPageTable<VectorTraits> table;
                std::printf("vector_initial bytes=%zu largest=%zu allocations=%zu\n",
                            allocated_bytes, largest_allocation, allocation_count);
            }
            return EXIT_SUCCESS;
        }
        if (argc == 1 || std::string_view{argv[1]} != "--lifetime-only") {
            CheckScalarTable();
            CheckVectorTable();
            CheckLargePageAndLifetime();
        }
        CheckPoolOwnedHeapLifetime();
        std::puts("PAGE_TABLE_POOL_CONTRACT PASS allocations/find/growth/stable-addresses/reuse/lifetime");
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        record_allocations = false;
        std::fprintf(stderr, "PAGE_TABLE_POOL_CONTRACT FAIL: %s\n", error.what());
        return EXIT_FAILURE;
    }
}
