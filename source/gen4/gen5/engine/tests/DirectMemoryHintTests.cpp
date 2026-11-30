// SPDX-License-Identifier: GPL-2.0-only
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "common/virtualMemory.h"
#include "graphics/host_gpu/regionDefinitions.h"
#include "kernel/memory.h"
#include "libs/errno.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <mach/mach.h>

namespace {
namespace Memory = Libs::LibKernel::Memory;
constexpr uint64_t Hint = MACH_VM_MIN_GPU_CARVEOUT_ADDRESS;
constexpr uint64_t IdentityBegin = MACH_VM_MAX_GPU_CARVEOUT_ADDRESS;
constexpr uint64_t IdentityEnd = uint64_t {1} << 39;
constexpr uint64_t Alignment = 0x10000;
constexpr int ReadWriteCpuGpu = 0x33;
constexpr int Fixed = 0x10;
constexpr int NoOverwrite = 0x80;

void Check(bool value, const char* message) {
    std::fprintf(stderr, "DIRECT_MEMORY_HINT %s %s\n", value ? "PASS" : "FAIL", message);
    if (!value) std::abort();
}
} // namespace

int main() {
    Common::VirtualMemory::Init();
    Common::InitializeThreads();
    Common::Subsystems subsystems;
    subsystems.Initialize<Config::Lifecycle>();
    Config::ConfigOptions options;
    options.printf_direction = Config::LogDirection::Silent;
    Config::Load(options);
    subsystems.Initialize<Log::Lifecycle>();
    subsystems.Initialize<Memory::Lifecycle>();

    void* occupied = reinterpret_cast<void*>(IdentityBegin);
    Check(Memory::KernelReserveVirtualRange(&occupied, Alignment, 0, Alignment) == 0 &&
          reinterpret_cast<uint64_t>(occupied) < IdentityEnd,
          "reserve the first part of the identity window");

    constexpr std::array<uint64_t, 2> sizes {0xca000000, 0x120000000};
    std::array<int64_t, 2> physical {};
    std::array<uint64_t, 2> addresses {};
    for (size_t i = 0; i < sizes.size(); ++i) {
        Check(Memory::KernelAllocateDirectMemory(0, Memory::KernelGetDirectMemorySize(), sizes[i],
                                                Alignment, 12, &physical[i]) == 0,
              "allocate direct physical memory");
        void* mapped = reinterpret_cast<void*>(Hint);
        Check(Memory::KernelMapNamedDirectMemory(&mapped, sizes[i], ReadWriteCpuGpu, 0, physical[i],
                                                 Alignment, "HintFixture") == 0,
              "map each allocation using the same hint");
        addresses[i] = reinterpret_cast<uint64_t>(mapped);
        const auto address = addresses[i];
        uint64_t host = 0;
        Check(address >= reinterpret_cast<uint64_t>(occupied) + Alignment && address + sizes[i] <= IdentityEnd &&
              address % Alignment == 0 && Memory::TranslateGuestMemory(address, sizes[i], &host) &&
              host == address && Libs::Graphics::GuestRange {address, sizes[i]}.Valid(),
              "identity placement honors reservations, guest alignment and GPU address bounds");
        Memory::VirtualQueryInfo info {};
        Check(Memory::KernelVirtualQuery(mapped, 0, &info, sizeof(info)) == 0 &&
              info.is_direct && info.is_committed && info.offset == static_cast<uint64_t>(physical[i]) &&
              info.protection == ReadWriteCpuGpu && info.memory_type == 12,
              "physical offset, memory type and guest CPU/GPU rights are published");
    }
    Check(addresses[0] + sizes[0] <= addresses[1], "the two hinted mappings occupy distinct spans");

    auto reserved = reinterpret_cast<void*>(Hint + Alignment);
    Check(Memory::KernelReserveVirtualRange(&reserved, Alignment, Fixed, Alignment) == 0 &&
          Memory::KernelMapDirectMemory(&reserved, Alignment, ReadWriteCpuGpu, 0, physical[0], Alignment) == 0 &&
          reinterpret_cast<uint64_t>(reserved) == Hint + Alignment,
          "an exact guest reservation takes precedence over automatic placement");
    constexpr uint64_t pattern = 0xfedcba9876543210ull;
    *reinterpret_cast<uint64_t*>(addresses[0]) = pattern;
    uint64_t observed = 0;
    Check(Memory::ReadGuestMemory(nullptr, Hint + Alignment, &observed, sizeof(observed)) && observed == pattern,
          "the translated alias observes the same physical bytes as the identity mapping");
    Check(Memory::KernelMapDirectMemory(&reserved, Alignment, ReadWriteCpuGpu, Fixed | NoOverwrite,
                                        physical[0], Alignment) == Libs::LibKernel::KERNEL_ERROR_ENOMEM,
          "fixed no-overwrite refuses an occupied address");
    auto fixed = reinterpret_cast<void*>(Hint + 2 * Alignment);
    Check(Memory::KernelMapDirectMemory(&fixed, Alignment, ReadWriteCpuGpu, Fixed, physical[0], Alignment) == 0 &&
          reinterpret_cast<uint64_t>(fixed) == Hint + 2 * Alignment,
          "fixed placement retains the requested translated address");
    auto compat = reinterpret_cast<void*>(Hint + 3 * Alignment);
    Check(Memory::KernelMapDirectMemory(&compat, Alignment, ReadWriteCpuGpu, 0x400, physical[0], Alignment) == 0 &&
          reinterpret_cast<uint64_t>(compat) == Hint + 3 * Alignment,
          "additional ABI flags retain their original placement");

    // There is no multiple of 128 GiB in the half-open preferred window.
    constexpr uint64_t large_alignment = uint64_t {1} << 37;
    auto fallback = reinterpret_cast<void*>(large_alignment);
    Check(Memory::KernelMapDirectMemory(&fallback, Alignment, ReadWriteCpuGpu, 0, physical[0],
                                        large_alignment) == 0 &&
          reinterpret_cast<uint64_t>(fallback) == large_alignment,
          "the ordinary hint remains usable when no identity span satisfies alignment");
}
