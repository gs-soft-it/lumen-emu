// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <unistd.h>
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/fex/guest_memory_scope.h"
#include "core/memory.h"

namespace {
void Require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
void CheckBytes(const u8* data, u64 size, u8 expected) {
    Require(std::all_of(data, data + size, [expected](u8 byte) { return byte == expected; }),
            "Backing content mismatch");
}
} // namespace

namespace Core {
class MemoryBackingAliasTest final {
    static constexpr u64 Granule = 16 * 1024;

    // Construct a real shared mapping without the public MapMemory GPU hooks.
    // This fixture has no rasterizer; the production unmap/zeroing below is
    // exercised independently of renderer setup and GPU retirement.
    static VAddr Map(MemoryManager& memory, VMAType type, u64 size,
                     VAddr hint = 0, PAddr physical = -1) {
        Fex::MemoryMutationScope publication;
        Require(publication.Valid(), "Cannot enter mapping mutation");
        std::scoped_lock lock{memory.mutex, memory.unmap_mutex};
        const auto generation = memory.mapping_generation.BeginMutation();
        const auto address = memory.SearchFree(hint, size, Granule);
        Require(address != static_cast<VAddr>(-1), "No virtual room for fixture");
        auto& physical_map = type == VMAType::Flexible ? memory.fmem_map : memory.dmem_map;
        if (physical == static_cast<PAddr>(-1)) {
            const auto free = std::find_if(physical_map.begin(), physical_map.end(),
                [size](const auto& entry) {
                    return entry.second.dma_type == PhysicalMemoryType::Free &&
                           entry.second.size >= size;
                });
            Require(free != physical_map.end(), "No physical room for fixture");
            physical = free->first;
        }
        auto physical_area = memory.CarvePhysArea(physical_map, physical, size);
        physical_area->second.dma_type = type == VMAType::Flexible
            ? PhysicalMemoryType::Flexible : PhysicalMemoryType::Mapped;
        auto area = memory.CreateArea(address, size, MemoryProt::CpuReadWrite,
            MemoryMapFlags::NoCoalesce, type, "flexible decommit contract", Granule);
        area->second.phys_areas.emplace(0, physical_area->second);
        Require(memory.impl.Map(address, size, physical) == reinterpret_cast<void*>(address),
                "Real backing mapping failed");
        if (type == VMAType::Flexible) memory.flexible_usage += size;
        publication.Publish(address, size, true);
        return address;
    }

    static void Unmap(MemoryManager& memory, VAddr address, u64 size) {
        Fex::MemoryMutationScope publication;
        Require(publication.Valid(), "Cannot enter unmapping mutation");
        std::scoped_lock lock{memory.mutex, memory.unmap_mutex};
        const auto generation = memory.mapping_generation.BeginMutation();
        Require(memory.UnmapMemoryImpl(address, size) == 0, "Production unmap failed");
    }

public:
    static void Run() {
        auto& metadata = Common::ElfInfo::Instance();
        metadata.sdk_ver = Common::ElfInfo::FW_900;
        metadata.initialized = true;
        MemoryManager memory;
        const auto available = memory.GetAvailableFlexibleSize();
        const auto address = Map(memory, VMAType::Flexible, 3 * Granule);
        const auto physical = memory.FindVMA(address)->second.phys_areas.begin()->second.base;
        auto* backing = memory.impl.BackingBase() + physical;
        std::fill_n(reinterpret_cast<u8*>(address), 3 * Granule, 0xA7);
        Unmap(memory, address + Granule, Granule);
        Require(memory.GetAvailableFlexibleSize() == available - 2 * Granule,
                "Flexible usage after partial unmap is wrong");
        CheckBytes(backing, Granule, 0xA7);
        CheckBytes(backing + Granule, Granule, 0);
        CheckBytes(backing + 2 * Granule, Granule, 0xA7);
        const auto replacement = Map(memory, VMAType::Flexible, Granule, address + Granule);
        Require(replacement == address + Granule &&
                    memory.FindVMA(address + Granule)->second.phys_areas.begin()->second.base ==
                        physical + Granule, "Flexible reuse chose a different range");
        CheckBytes(reinterpret_cast<const u8*>(replacement), Granule, 0);
        std::fill_n(reinterpret_cast<u8*>(replacement), Granule, 0x16);
        CheckBytes(backing + Granule, Granule, 0x16);
        Unmap(memory, address, 3 * Granule);
        Require(memory.GetAvailableFlexibleSize() == available, "Flexible usage not restored");
        CheckBytes(backing, 3 * Granule, 0);

        // A direct unmap retains the physical allocation and its bytes. The new
        // decommit operation must never be applied to this ownership transition.
        const auto direct = memory.Allocate(Granule, memory.GetTotalDirectSize(),
                                             2 * Granule, Granule, 3);
        Require(direct != static_cast<PAddr>(-1), "Direct allocation failed");
        const auto mapping = Map(memory, VMAType::Direct, 2 * Granule, 0, direct);
        std::fill_n(reinterpret_cast<u8*>(mapping), 2 * Granule, 0x6D);
        Unmap(memory, mapping, 2 * Granule);
        CheckBytes(memory.impl.BackingBase() + direct, 2 * Granule, 0x6D);
        Require(memory.Free(direct, 2 * Granule, true) == 0, "Direct cleanup failed");
    }
};
} // namespace Core

int main() {
    try {
        const auto path = std::filesystem::temp_directory_path() /
                          ("lumen-flexible-decommit-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Common::Log::Setup("flexible-decommit.log");
        Core::MemoryBackingAliasTest::Run();
        Common::Log::Shutdown();
        std::filesystem::remove_all(path);
        std::puts("MEMORY_FLEXIBLE_DECOMMIT_CONTRACT PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "MEMORY_FLEXIBLE_DECOMMIT_CONTRACT FAIL: %s\n", error.what());
        return 1;
    }
}
