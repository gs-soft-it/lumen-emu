// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <unistd.h>
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/memory.h"
#include "core/user_settings.h"
#include "input/controller.h"
#include "sdl_window.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen CPU/GPU ownership contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
}

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
struct Mapping {
    Core::MemoryManager& memory;
    void* data{};
    PAddr physical = static_cast<PAddr>(-1);
    static constexpr u32 Bytes = 16_KB;
    explicit Mapping(Core::MemoryManager& memory_, bool direct = false) : memory{memory_} {
        if (direct) {
            physical = memory.Allocate(0, memory.GetTotalDirectSize(), Bytes, Bytes, 3);
            Require(physical != static_cast<PAddr>(-1), "Direct allocation failed");
        }
        Require(memory.MapMemory(&data, 0, Bytes,
                    Core::MemoryProt::CpuReadWrite | Core::MemoryProt::GpuReadWrite,
                    Core::MemoryMapFlags::NoFlags,
                    direct ? Core::VMAType::Direct : Core::VMAType::Flexible,
                    "CPU/GPU ownership contract", direct, physical) == 0, "Guest mapping failed");
        std::memset(data, 0, Bytes);
    }
    ~Mapping() {
        memory.UnmapMemory(Address(), Bytes);
        if (physical != static_cast<PAddr>(-1)) memory.Free(physical, Bytes, true);
    }
    VAddr Address() const { return reinterpret_cast<VAddr>(data); }
};
constexpr u32 Pattern = 0x37373737;

void FillGpu(VideoCore::BufferCache& cache, VAddr address) {
    const auto [buffer, offset] = cache.ObtainBuffer(address, 4096, true);
    buffer->Fill(offset, 4096, Pattern);
    Require(cache.IsRegionGpuModifiedExact(address, 4096), "GPU producer missing dirty range");
}
void CheckPattern(const Mapping& mapping, u32 begin, u32 length, u8 value) {
    const auto* bytes = static_cast<const u8*>(mapping.data);
    for (u32 index = 0; index != 4096; ++index) {
        const u8 expected = index >= begin && index - begin < length ? value : 0x37;
        Require(bytes[index] == expected, "CPU overwrite or GPU complementary bytes were lost");
    }
    Require(std::all_of(bytes + 4096, bytes + Mapping::Bytes,
                        [](u8 byte) { return byte == 0; }), "Neighboring page overwritten");
}
void Check(Vulkan::Rasterizer& rasterizer, Vulkan::Scheduler& scheduler) {
    auto& cache = rasterizer.GetBufferCache();
    Mapping mapping{*Core::Memory::Instance()};
    FillGpu(cache, mapping.Address());
    // HLE file reads invalidate before copying their actual bytes. This must
    // preserve the GPU-owned remainder even with automatic readbacks disabled.
    rasterizer.InvalidateMemory(mapping.Address() + 101, 3);
    std::memset(static_cast<u8*>(mapping.data) + 101, 0xa5, 3);
    CheckPattern(mapping, 101, 3, 0xa5);
    Require(cache.ReadMemoryDirect(mapping.Address(), 4096), "Explicit readback failed");
    CheckPattern(mapping, 101, 3, 0xa5);
    std::puts("BUFFER_AUTHORITY prewrite_partial PASS bytes=3 gpu_complement=4093");

    FillGpu(cache, mapping.Address());
    // A real native store takes the existing CPU write-protection fault. No
    // synthetic Notify call may conceal stale GPU ownership in this case.
    *static_cast<volatile u8*>(mapping.data) = 0x6c;
    CheckPattern(mapping, 0, 1, 0x6c);
    Require(cache.ReadMemoryDirect(mapping.Address(), 4096), "Fault readback failed");
    CheckPattern(mapping, 0, 1, 0x6c);
    std::puts("BUFFER_AUTHORITY write_fault PASS bytes=1 gpu_complement=4095");

    FillGpu(cache, mapping.Address());
    // A native producer owns a span with untouched padding, like video planes.
    rasterizer.PublishMemory(mapping.Address(), 4096, [&] {
        std::memset(static_cast<u8*>(mapping.data) + 57, 0xd2, 7);
    });
    CheckPattern(mapping, 57, 7, 0xd2);
    Require(cache.ReadMemoryDirect(mapping.Address(), 4096), "Published readback failed");
    CheckPattern(mapping, 57, 7, 0xd2);
    std::puts("BUFFER_AUTHORITY native_publication_padding PASS bytes=7 padding=4089");

    FillGpu(cache, mapping.Address());
    const std::array<u8, 3> cpu_bytes{0xe1, 0xe1, 0xe1};
    Require(Core::Memory::Instance()->TryWriteBacking(
                static_cast<u8*>(mapping.data) + 119, cpu_bytes.data(), cpu_bytes.size()),
            "Backing CPU publication failed");
    Require(cache.NotifyCpuWrite(mapping.Address() + 119, cpu_bytes.size()),
            "Post-write notification failed");
    CheckPattern(mapping, 119, 3, 0xe1);
    (void)cache.ObtainBuffer(mapping.Address(), 4096, true);
    Require(cache.ReadMemoryDirect(mapping.Address(), 4096), "Reupload readback failed");
    CheckPattern(mapping, 119, 3, 0xe1);
    std::puts("BUFFER_AUTHORITY postwrite_and_reupload PASS bytes=3 gpu_complement=4093");

    Mapping direct{*Core::Memory::Instance(), true};
    FillGpu(cache, direct.Address());
    const VAddr old_address = direct.Address();
    Require(direct.memory.UnmapMemory(old_address, Mapping::Bytes) == 0, "Direct unmap failed");
    Require(direct.memory.MapMemory(&direct.data, old_address, Mapping::Bytes,
                Core::MemoryProt::CpuReadWrite | Core::MemoryProt::GpuReadWrite,
                Core::MemoryMapFlags::Fixed, Core::VMAType::Direct,
                "CPU/GPU ownership remap", true, direct.physical) == 0, "Direct remap failed");
    CheckPattern(direct, 0, 0, 0);
    Require(!cache.IsRegionGpuModifiedExact(direct.Address(), Mapping::Bytes),
            "Remap inherited stale GPU ownership");
    std::puts("BUFFER_AUTHORITY direct_unmap_remap PASS physical_backing_preserved=1");
    scheduler.Finish();
}
}

int main() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("lumen-buffer-authority-contract-" + std::to_string(getpid()));
    try {
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("buffer-authority-contract.log");
        UserSettings.Load();
        EmulatorSettings.SetReadbacksMode(GpuReadbacksMode::Disabled);
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::info);
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen buffer authority contract", "buffer-authority-contract");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            AmdGpu::Liverpool liverpool;
            Vulkan::Rasterizer rasterizer(instance, scheduler, &liverpool);
            std::exception_ptr failure;
            liverpool.SendCommand<true>([&] {
                try {
                    for (const auto mode : {GpuReadbacksMode::Disabled, GpuReadbacksMode::Precise}) {
                        EmulatorSettings.SetReadbacksMode(mode);
                        Check(rasterizer, scheduler);
                        std::printf("BUFFER_AUTHORITY mode=%u PASS\n", u32(mode));
                    }
                }
                catch (...) { failure = std::current_exception(); scheduler.Finish(); }
            });
            if (failure) std::rethrow_exception(failure);
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        std::puts("BUFFER_CPU_GPU_OWNERSHIP_CONTRACT PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "BUFFER_CPU_GPU_OWNERSHIP_CONTRACT FAIL: %s\n", error.what());
        return 1;
    }
}
