// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <stdexcept>
#include <vector>
#include <unistd.h>
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/fex/guest_memory_scope.h"
#include "core/memory.h"

namespace {
thread_local bool count_allocations{};
thread_local size_t allocations{};
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
}

// Count actual ordinary allocations only in the isolated split operations.
// Setup, validation, logging and teardown are outside the counted interval.
void* operator new(std::size_t size) {
    void* result = std::malloc(size ? size : 1);
    if (!result) throw std::bad_alloc{};
    if (count_allocations) ++allocations;
    return result;
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace Core {
// Reuse the existing narrow fixture friend. Every tested split/carve, backing
// publication and alias lookup below is the production implementation.
class MemoryBackingAliasTest final {
    using Map = std::map<VAddr, VirtualMemoryArea>;
    static constexpr u64 G = 16 * 1024;
    struct Span {
        VAddr address;
        PAddr physical;
        u64 size;
        s32 memory_type;
        PhysicalMemoryType dma_type;
        bool operator==(const Span&) const = default;
    };

    static std::vector<Span> Normalize(const Map& map) {
        std::vector<Span> result;
        for (const auto& [key, vma] : map) {
            Require(key == vma.base, "VMA key/base diverged");
            for (const auto& [offset, region] : vma.phys_areas) {
                Require(offset < vma.size && region.size <= vma.size - offset,
                        "Physical region exceeds split VMA");
                Span current{vma.base + offset, region.base, region.size,
                             region.memory_type, region.dma_type};
                if (!result.empty()) {
                    auto& previous = result.back();
                    if (previous.address + previous.size == current.address &&
                        previous.physical + previous.size == current.physical &&
                        previous.memory_type == current.memory_type &&
                        previous.dma_type == current.dma_type) {
                        previous.size += current.size;
                        continue;
                    }
                }
                result.push_back(current);
            }
        }
        return result;
    }

    static VirtualMemoryArea Fragmented(size_t count, VMAType type) {
        VirtualMemoryArea result{
            .base = 0x100000000ULL,
            .size = (count * 3 + 2) * G,
            .type = type,
            .prot = MemoryProt::CpuReadWrite | MemoryProt::GpuRead,
            .name = "split metadata must retain this non-inline name",
            .fd = 31,
            .disallow_merge = true,
        };
        for (size_t i = 0; i != count; ++i) {
            result.phys_areas.emplace((i * 3 + 1) * G,
                PhysicalMemoryArea{(i * 5 + 7) * G, (i % 2 + 1) * G,
                    static_cast<s32>(i % 8), i % 2 ? PhysicalMemoryType::Pooled
                                                 : PhysicalMemoryType::Mapped});
        }
        return result;
    }

    static void CheckMetadata(const Map& map, const VirtualMemoryArea& original) {
        VAddr next = original.base;
        for (const auto& [base, area] : map) {
            Require(base == next && area.size > 0, "Split introduced VMA gap or overlap");
            Require(area.type == original.type && area.prot == original.prot &&
                    area.name == original.name && area.fd == original.fd &&
                    area.disallow_merge == original.disallow_merge, "Split changed mapping policy");
            next += area.size;
        }
        Require(next == original.base + original.size, "Split changed mapping extent");
    }

    // Byte-for-byte algorithm shape from the previous production Split, kept
    // only as an independent comparison for semantics, time and allocations.
    [[gnu::noinline]] static bool OldHasBacking(VirtualMemoryArea vma) {
        return vma.type == VMAType::Direct || vma.type == VMAType::Flexible ||
               vma.type == VMAType::Pooled;
    }
    static Map::iterator OldSplit(Map& map, Map::iterator position, u64 cut) {
        auto& old = position->second;
        auto next = old;
        old.size = cut;
        next.base += cut;
        next.size -= cut;
        if (OldHasBacking(next)) {
            next.phys_areas.clear();
            std::map<uintptr_t, PhysicalMemoryArea> left;
            for (auto& [offset, region] : old.phys_areas) {
                if (offset + region.size <= cut) left[offset] = region;
                if (offset < cut && offset + region.size > cut) {
                    const auto size = cut - offset;
                    left[offset] = {region.base, size, region.memory_type, region.dma_type};
                    next.phys_areas[0] = {region.base + size, region.size - size,
                                         region.memory_type, region.dma_type};
                }
                if (offset >= cut) next.phys_areas[offset - cut] = region;
            }
            old.phys_areas = left;
        }
        return map.emplace_hint(std::next(position), next.base, next);
    }

    static void Synthetic(MemoryManager& memory) {
        auto saved = std::move(memory.vma_map);
        try {
            for (const auto type : {VMAType::Direct, VMAType::Flexible, VMAType::Pooled}) {
                const auto original = Fragmented(4096, type);
                const Map seed{{original.base, original}};
                const auto expected = Normalize(seed);
                const std::array cuts{G / 2, G, G + G / 2, 3 * G, 4 * G,
                    original.size - G / 2};
                for (const auto cut : cuts) {
                    memory.vma_map = seed;
                    std::set<const PhysicalMemoryArea*> old_nodes;
                    for (const auto& [_, region] : memory.vma_map.begin()->second.phys_areas)
                        old_nodes.insert(&region);
                    memory.Split(memory.vma_map.begin(), cut);
                    CheckMetadata(memory.vma_map, original);
                    Require(Normalize(memory.vma_map) == expected,
                            "Physical translation changed before/within/between/after backing");
                    size_t new_nodes{};
                    for (const auto& [_, area] : memory.vma_map)
                        for (const auto& [__, region] : area.phys_areas)
                            if (!old_nodes.erase(&region)) ++new_nodes;
                    Require(old_nodes.empty() && new_nodes <= 1,
                            "Split replaced existing physical nodes or allocated more than boundary");
                }
                memory.vma_map = seed;
                for (u64 i = 0; i != 24; ++i)
                    memory.CarveVMA(original.base + (i * 9 + 1) * G, 5 * G);
                CheckMetadata(memory.vma_map, original);
                Require(Normalize(memory.vma_map) == expected,
                        "Consecutive two-sided carves changed physical mappings");
            }
            for (const auto type : {VMAType::Free, VMAType::Reserved, VMAType::File,
                                    VMAType::PoolReserved, VMAType::Code, VMAType::Stack}) {
                auto original = Fragmented(0, type);
                memory.vma_map = Map{{original.base, original}};
                memory.Split(memory.vma_map.begin(), G);
                CheckMetadata(memory.vma_map, original);
                Require(Normalize(memory.vma_map).empty(), "Non-backed split gained backing");
            }
            const auto original = Fragmented(4096, VMAType::Pooled);
            const Map seed{{original.base, original}};
            allocations = 0;
            count_allocations = true;
            const bool backed = memory.HasPhysicalBacking(original);
            count_allocations = false;
            Require(backed && allocations == 0, "Backing predicate copied physical metadata");
            Map baseline = seed;
            allocations = 0;
            count_allocations = true;
            const auto old_start = std::chrono::steady_clock::now();
            auto old_right = baseline.begin();
            for (u64 i = 0; i != 32; ++i) old_right = OldSplit(baseline, old_right, 9 * G);
            const auto old_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - old_start).count();
            count_allocations = false;
            const auto old_allocations = allocations;
            memory.vma_map = seed;
            allocations = 0;
            count_allocations = true;
            const auto new_start = std::chrono::steady_clock::now();
            auto new_right = memory.vma_map.begin();
            for (u64 i = 0; i != 32; ++i) new_right = memory.Split(new_right, 9 * G);
            const auto new_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - new_start).count();
            count_allocations = false;
            Require(Normalize(memory.vma_map) == Normalize(baseline), "Old/new split oracle differs");
            Require(allocations <= 3 * 32 && old_allocations > allocations * 100,
                    "Fragmented splits still allocate with physical map size");
            std::printf("VMA_SPLIT_COST fragments=4096 splits=32 old_allocations=%zu "
                        "new_allocations=%zu old_wall_ns=%lld new_wall_ns=%lld timing_gate=0\n",
                        old_allocations, allocations, static_cast<long long>(old_ns),
                        static_cast<long long>(new_ns));
            memory.vma_map = std::move(saved);
        } catch (...) {
            count_allocations = false;
            memory.vma_map = std::move(saved);
            throw;
        }
        std::puts("VMA_SPLIT_FRAGMENTED PASS fragments=4096 types=3 boundary_cases=18 carves=72 nonbacked_types=6");
    }

    static VAddr MapAlias(MemoryManager& memory, PAddr physical, u64 size) {
        std::scoped_lock lock{memory.mutex, memory.unmap_mutex};
        const auto generation = memory.mapping_generation.BeginMutation();
        const auto address = memory.SearchFree(0, size, G);
        Require(address != static_cast<VAddr>(-1), "No room for alias fixture");
        auto area = memory.CreateArea(address, size, MemoryProt::CpuReadWrite,
            MemoryMapFlags::NoCoalesce, VMAType::Direct, "split alias", G);
        for (u64 offset = 0; offset < size; offset += G)
            area->second.phys_areas.emplace(offset,
                PhysicalMemoryArea{physical + offset, G, 3, PhysicalMemoryType::Mapped});
        Require(memory.impl.Map(address, size, physical) == reinterpret_cast<void*>(address),
                "Real shared alias mapping failed");
        return address;
    }

    static void Aliases(MemoryManager& memory) {
        constexpr u64 size = 6 * G;
        const auto physical = memory.Allocate(G, memory.GetTotalDirectSize(), size, G, 3);
        Require(physical != static_cast<PAddr>(-1), "Physical allocation failed");
        const auto first = MapAlias(memory, physical, size);
        const auto second = MapAlias(memory, physical, size);
        std::vector<u8> initial(size);
        for (size_t i = 0; i < initial.size(); ++i) initial[i] = static_cast<u8>(i * 13 + i / G);
        Require(memory.TryWriteBacking(reinterpret_cast<void*>(first), initial.data(), size),
                "Initial backing publication failed");
        {
            std::scoped_lock lock{memory.mutex};
            memory.CarveVMA(first + G, 2 * G);
            memory.CarveVMA(first + 4 * G, G);
            memory.CarveVMA(second + 2 * G, 2 * G);
        }
        Require(std::equal(initial.begin(), initial.end(), reinterpret_cast<const u8*>(first)) &&
                std::equal(initial.begin(), initial.end(), reinterpret_cast<const u8*>(second)),
                "Split changed shared mapped bytes");
        constexpr u64 write_offset = G - 7;
        std::vector<u8> payload(4 * G + 23, 0xbd);
        std::vector<std::pair<VAddr, u64>> aliases;
        Require(memory.TryWriteBacking(reinterpret_cast<void*>(first + write_offset),
                payload.data(), payload.size(), &aliases), "Cross-split backing write failed");
        std::array<u64, 2> published{};
        std::array<std::vector<std::pair<VAddr, u64>>, 2> ranges;
        for (const auto& [address, bytes] : aliases) {
            const u32 index = address >= second && address < second + size ? 1 : 0;
            const auto base = index ? second : first;
            Require(address >= base + write_offset &&
                    address <= base + write_offset + payload.size() &&
                    bytes <= base + write_offset + payload.size() - address,
                    "Alias publication range escaped write");
            published[index] += bytes;
            ranges[index].emplace_back(address, bytes);
        }
        Require(published[0] == payload.size() && published[1] == payload.size(),
                "Split lost or duplicated alias publication");
        for (u32 index = 0; index != ranges.size(); ++index) {
            std::ranges::sort(ranges[index]);
            VAddr cursor = (index ? second : first) + write_offset;
            for (const auto& [address, bytes] : ranges[index]) {
                Require(address == cursor && bytes != 0,
                        "Alias publication has a gap or overlapping range");
                cursor += bytes;
            }
            Require(cursor == (index ? second : first) + write_offset + payload.size(),
                    "Alias publication did not cover the complete write");
        }
        std::copy(payload.begin(), payload.end(), initial.begin() + write_offset);
        Require(std::equal(initial.begin(), initial.end(), reinterpret_cast<const u8*>(first)) &&
                std::equal(initial.begin(), initial.end(), reinterpret_cast<const u8*>(second)),
                "Cross-split publication changed payload or guard bytes");
        {
            std::scoped_lock lock{memory.mutex, memory.unmap_mutex};
            Require(memory.UnmapMemoryImpl(first, size) == 0 &&
                    memory.UnmapMemoryImpl(second, size) == 0, "Split alias unmap failed");
        }
        Require(memory.Free(physical, size, false) == 0, "Physical release failed");
        std::puts("VMA_SPLIT_ALIAS PASS real_shared_mappings=2 cross_fragment_write=1 guards=1");
    }

public:
    static void Run() {
        auto& metadata = Common::ElfInfo::Instance();
        metadata.sdk_ver = Common::ElfInfo::FW_900;
        metadata.initialized = true;
        MemoryManager memory;
        Synthetic(memory);
        Aliases(memory);
    }
};
}

int main() {
    try {
        const auto path = std::filesystem::temp_directory_path() /
                          ("lumen-vma-split-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Common::Log::Setup("vma-split.log");
        Core::MemoryBackingAliasTest::Run();
        Common::Log::Shutdown();
        std::filesystem::remove_all(path);
        std::puts("MEMORY_VMA_SPLIT_CONTRACT PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "MEMORY_VMA_SPLIT_CONTRACT FAIL: %s\n", error.what());
        return 1;
    }
}
