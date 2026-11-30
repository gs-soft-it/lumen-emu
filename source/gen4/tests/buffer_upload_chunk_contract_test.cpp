// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <unistd.h>
#include <vk_mem_alloc.h>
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
        info.title = "Lumen buffer upload chunk contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
} // namespace Core

namespace {
constexpr u32 RingBytes = 64_MB;
constexpr u32 Granule = 16_KB;
constexpr u32 BufferBytes = 2 * RingBytes + 8 * Granule;
constexpr u32 ReadbackBytes = 4_MB;
constexpr u32 Canary = 0x5a6b7c8d;
constexpr u32 GuestSeed = 0xb731a50d;
constexpr u32 WriterSeed = 0x2c973e41;
constexpr u32 DirtySeed = 0x681fa3b7;
constexpr u32 GpuHolePattern = 0x193d7ab5;
constexpr std::array<vk::BufferCopy, 3> SparseCopies{{
    {0, Granule, RingBytes + Granule},
    {RingBytes + Granule, RingBytes + 3 * Granule, RingBytes - 2 * Granule},
    {2 * RingBytes - Granule, 2 * RingBytes + 2 * Granule, 3 * Granule},
}};

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

constexpr u32 Pattern(u64 byte_offset, u32 seed) {
    const u32 word = static_cast<u32>(byte_offset / sizeof(u32));
    return seed ^ (word * 0x9e3779b9u) ^ ((word >> 14) * 0x45d9f3bu);
}

void FillPattern(void* destination, u64 source_offset, u64 bytes, u32 seed) {
    auto* words = static_cast<u32*>(destination);
    for (u64 offset = 0; offset < bytes; offset += sizeof(u32)) {
        words[offset / sizeof(u32)] = Pattern(source_offset + offset, seed);
    }
}

struct Mapping {
    Core::MemoryManager& memory;
    void* data{};
    explicit Mapping(Core::MemoryManager& memory_) : memory{memory_} {
        Require(memory.MapMemory(&data, 0, BufferBytes,
                    Core::MemoryProt::CpuReadWrite | Core::MemoryProt::GpuReadWrite,
                    Core::MemoryMapFlags::NoFlags, Core::VMAType::Flexible,
                    "Buffer upload chunk contract") == 0, "Guest mapping failed");
        FillPattern(data, 0, BufferBytes, GuestSeed);
    }
    ~Mapping() { memory.UnmapMemory(Address(), BufferBytes); }
    VAddr Address() const { return reinterpret_cast<VAddr>(data); }
    u8* At(u64 offset) const { return static_cast<u8*>(data) + offset; }
};

struct AllocationSnapshot {
    u32 count;
    u64 bytes;
    bool operator==(const AllocationSnapshot&) const = default;
};

AllocationSnapshot Allocations(const Vulkan::Instance& instance) {
    VmaTotalStatistics statistics{};
    vmaCalculateStatistics(instance.GetAllocator(), &statistics);
    return {statistics.total.statistics.allocationCount,
            statistics.total.statistics.allocationBytes};
}

// Keep temporary VMA allocations pending long enough to detect them even when
// a ring wrap waits for the preceding submission. The production helper's own
// callback exclusion is tested separately, without this outer guard.
struct ExcludeCallbacks {
    Vulkan::Scheduler& scheduler;
    explicit ExcludeCallbacks(Vulkan::Scheduler& scheduler_) : scheduler{scheduler_} {
        scheduler.BeginReadback();
    }
    ~ExcludeCallbacks() { scheduler.EndReadback(); }
};

struct Drain {
    Vulkan::Scheduler& scheduler;
    ~Drain() { scheduler.Finish(); }
};

void Barrier(Vulkan::Scheduler& scheduler, VideoCore::Buffer& buffer, u64 offset, u64 size,
             vk::AccessFlags2 source_access, vk::PipelineStageFlags2 source_stage,
             vk::AccessFlags2 destination_access, vk::PipelineStageFlags2 destination_stage) {
    const vk::BufferMemoryBarrier2 dependency{
        .srcStageMask = source_stage, .srcAccessMask = source_access,
        .dstStageMask = destination_stage, .dstAccessMask = destination_access,
        .buffer = buffer.Handle(), .offset = offset, .size = size};
    scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
        .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &dependency});
}

template <typename Expected>
void VerifyGpu(Vulkan::Scheduler& scheduler, VideoCore::Buffer& buffer,
               VideoCore::Buffer& readback, Expected&& expected) {
    // Reuse a small download buffer; a full-size host mirror would conceal the
    // upload peak this fixture is intended to prevent.
    for (u64 offset = 0; offset < BufferBytes;) {
        const u64 bytes = std::min<u64>(ReadbackBytes, BufferBytes - offset);
        Barrier(scheduler, buffer, offset, bytes, vk::AccessFlagBits2::eMemoryWrite,
                vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eTransferRead,
                vk::PipelineStageFlagBits2::eTransfer);
        Barrier(scheduler, readback, 0, bytes, vk::AccessFlagBits2::eHostRead,
                vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eTransfer);
        scheduler.CommandBuffer().copyBuffer(buffer.Handle(), readback.Handle(),
                                             vk::BufferCopy{offset, 0, bytes});
        Barrier(scheduler, readback, 0, bytes, vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eHostRead,
                vk::PipelineStageFlagBits2::eHost);
        scheduler.Finish();
        const auto* words = reinterpret_cast<const u32*>(readback.MapReadback());
        Require(words != nullptr, "Upload contract readback is not host visible");
        readback.InvalidateReadback();
        for (u64 local = 0; local < bytes; local += sizeof(u32)) {
            const u32 wanted = expected(offset + local);
            if (words[local / sizeof(u32)] != wanted) {
                std::fprintf(stderr, "UPLOAD_MISMATCH offset=%#llx actual=%#x expected=%#x\n",
                    static_cast<unsigned long long>(offset + local),
                    words[local / sizeof(u32)], wanted);
                throw std::runtime_error("Chunked upload corrupted a payload or untouched byte");
            }
        }
        offset += bytes;
    }
}

u32 SparseExpected(u64 offset, u32 seed, bool use_source_offset) {
    for (const auto& copy : SparseCopies) {
        if (offset >= copy.dstOffset && offset - copy.dstOffset < copy.size) {
            const auto source = use_source_offset ? copy.srcOffset + offset - copy.dstOffset : offset;
            return Pattern(source, seed);
        }
    }
    return Canary;
}
} // namespace

namespace VideoCore {
class BufferUploadChunkContractTest final {
public:
    static void Check(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                      Vulkan::Rasterizer& rasterizer) {
        auto& cache = rasterizer.GetBufferCache();
        scheduler.Finish();
        if (cache.staging_buffer.SizeBytes() != RingBytes) {
            // UniqueBuffer's move assignment does not retire a live allocation.
            // Empty its slot first, then destroy the old ring after all uses have
            // finished. The fixture uses the Android ring size on every host.
            auto old_ring = std::move(cache.staging_buffer);
            cache.staging_buffer = StreamBuffer{instance, scheduler, MemoryUsage::Upload, RingBytes};
        }
        Require(cache.staging_buffer.SizeBytes() == RingBytes, "Fixture staging ring is not 64 MiB");
        Mapping mapping{*Core::Memory::Instance()};
        const auto buffer_id = cache.FindBuffer(mapping.Address(), BufferBytes);
        auto& buffer = cache.GetBuffer(buffer_id);
        Require(buffer.CpuAddr() == mapping.Address() && buffer.SizeBytes() == BufferBytes,
                "Fixture cache buffer unexpectedly overlaps another allocation");
        Buffer readback{instance, scheduler, MemoryUsage::Download, 0, AllFlags, ReadbackBytes};
        bool helper_callback_ran{};
        bool tracker_callback_ran{};
        // Declared after the callback state and all local GPU resources so it
        // also drains queued callbacks before those locals unwind on failure.
        Drain drain{scheduler};
        buffer.Fill(0, BufferBytes, Canary);
        scheduler.Finish();

        const auto empty_tick = scheduler.CurrentTick();
        const auto empty_allocations = Allocations(instance);
        u32 empty_writer_calls{};
        const auto empty_writer = [&](u8*, const vk::BufferCopy&) { ++empty_writer_calls; };
        cache.UploadBufferData(buffer, std::span<const vk::BufferCopy>{}, empty_writer);
        const std::array<vk::BufferCopy, 2> zero_copies{{{0, 0, 0}, {Granule, Granule, 0}}};
        cache.UploadBufferData(buffer, zero_copies, empty_writer);
        Require(empty_writer_calls == 0 && scheduler.CurrentTick() == empty_tick &&
                    Allocations(instance) == empty_allocations,
                "Empty upload performed a write, submission or allocation");

        // Original guest offsets must survive splitting and packing. The first
        // copy is larger than the ring; all three together exceed two rings.
        const auto before_copies = Allocations(instance);
        {
            ExcludeCallbacks exclude{scheduler};
            cache.UploadCopies(buffer, SparseCopies);
            Require(Allocations(instance) == before_copies,
                    "UploadCopies allocated a temporary full-size VMA upload buffer");
        }
        VerifyGpu(scheduler, buffer, readback,
                  [](u64 offset) { return SparseExpected(offset, GuestSeed, false); });
        std::puts("BUFFER_UPLOAD sparse_guest PASS ring=67108864 single_copy_gt_ring=1 "
                  "total_gt_two_rings=1 holes_preserved=1 temporary_allocations=0");

        // Observe allocations inside every production writer callback, while
        // verifying that splitting preserves both logical source and destination
        // positions. A pending callback must not execute during ring waits.
        buffer.Fill(0, BufferBytes, Canary);
        scheduler.Finish();
        const auto before_writer = Allocations(instance);
        std::array<u64, SparseCopies.size()> written{};
        u32 writer_calls{};
        scheduler.DeferOperation([&] { helper_callback_ran = true; });
        cache.UploadBufferData(buffer, SparseCopies, [&](u8* destination, const vk::BufferCopy& part) {
            Require(!helper_callback_ran, "Ring wrap executed a pending operation inside upload");
            Require(Allocations(instance) == before_writer,
                    "Upload writer observed an extra VMA allocation");
            Require(part.size != 0 && part.size <= RingBytes && part.size % sizeof(u32) == 0,
                    "Upload writer received an invalid chunk size");
            size_t index{};
            for (; index < SparseCopies.size(); ++index) {
                const auto& copy = SparseCopies[index];
                if (part.dstOffset >= copy.dstOffset && part.dstOffset - copy.dstOffset < copy.size) {
                    const auto progress = part.dstOffset - copy.dstOffset;
                    Require(progress == written[index] && part.size <= copy.size - progress &&
                                part.srcOffset == copy.srcOffset + progress,
                            "Upload split lost source/destination progress");
                    written[index] += part.size;
                    break;
                }
            }
            Require(index != SparseCopies.size(), "Upload writer escaped all requested ranges");
            FillPattern(destination, part.srcOffset, part.size, WriterSeed);
            ++writer_calls;
        });
        Require(!helper_callback_ran, "Upload helper prematurely released a pending operation");
        Require(writer_calls >= 4, "Oversized sparse copies were not split into bounded chunks");
        for (size_t index = 0; index < written.size(); ++index) {
            Require(written[index] == SparseCopies[index].size, "Upload omitted a source suffix");
        }
        Require(Allocations(instance) == before_writer, "Upload helper retained a temporary allocation");
        VerifyGpu(scheduler, buffer, readback,
                  [](u64 offset) { return SparseExpected(offset, WriterSeed, true); });
        Require(helper_callback_ran, "Deferred callback did not resume after the upload finished");
        std::printf("BUFFER_UPLOAD writer_peak PASS calls=%u allocation_count_delta=0 "
                    "allocation_bytes_delta=0 callbacks_excluded=1\n", writer_calls);

        // A host payload has a different origin from its destination. This
        // catches accidentally restarting value/srcOffset after the first wrap.
        constexpr u32 HostSourceOffset = 2 * Granule;
        constexpr u32 HostDestinationOffset = Granule;
        constexpr u32 HostBytes = RingBytes + 3 * Granule;
        buffer.Fill(0, BufferBytes, Canary);
        scheduler.Finish();
        const auto before_host = Allocations(instance);
        {
            ExcludeCallbacks exclude{scheduler};
            cache.WriteDataBuffer(buffer, mapping.Address() + HostDestinationOffset,
                                  mapping.At(HostSourceOffset), HostBytes);
            Require(Allocations(instance) == before_host,
                    "WriteDataBuffer allocated a temporary full-size VMA upload buffer");
        }
        VerifyGpu(scheduler, buffer, readback, [](u64 offset) {
            return offset >= HostDestinationOffset && offset - HostDestinationOffset < HostBytes
                ? Pattern(HostSourceOffset + offset - HostDestinationOffset, GuestSeed) : Canary;
        });
        std::puts("BUFFER_UPLOAD host_data PASS bytes_gt_ring=1 offsets_preserved=1 "
                  "holes_preserved=1 temporary_allocations=0");

        // Use ordinary tracker ownership for the lock-sensitive integration
        // case. CPU dirty spans exceed two rings but exclude a GPU-written hole
        // and clean neighbours, which must survive the subsequent GPU binding.
        (void)cache.ObtainBuffer(mapping.Address(), BufferBytes, false);
        scheduler.Finish();
        constexpr u32 HoleBegin = RingBytes;
        constexpr u32 HoleBytes = 2 * Granule;
        constexpr u32 CpuFirstBegin = Granule;
        constexpr u32 CpuFirstBytes = RingBytes - Granule;
        constexpr u32 CpuSecondBegin = RingBytes + 3 * Granule;
        constexpr u32 CpuSecondBytes = RingBytes + 4 * Granule;
        static_assert(CpuFirstBytes + CpuSecondBytes > 2 * RingBytes);
        const auto [gpu_writer, gpu_offset] = cache.ObtainBuffer(
            mapping.Address() + HoleBegin, HoleBytes, true);
        gpu_writer->Fill(gpu_offset, HoleBytes, GpuHolePattern);
        Require(cache.IsRegionGpuModifiedExact(mapping.Address() + HoleBegin, HoleBytes),
                "GPU hole was not marked as GPU owned");
        rasterizer.InvalidateMemory(mapping.Address() + CpuFirstBegin, CpuFirstBytes);
        FillPattern(mapping.At(CpuFirstBegin), CpuFirstBegin, CpuFirstBytes, DirtySeed);
        rasterizer.InvalidateMemory(mapping.Address() + CpuSecondBegin, CpuSecondBytes);
        FillPattern(mapping.At(CpuSecondBegin), CpuSecondBegin, CpuSecondBytes, DirtySeed);
        Require(cache.IsRegionGpuModifiedExact(mapping.Address() + HoleBegin, HoleBytes),
                "Disjoint CPU writes cleared ownership of the GPU hole");
        scheduler.Finish();
        const auto before_tracker = Allocations(instance);
        scheduler.DeferOperation([&] { tracker_callback_ran = true; });
        const auto [rebound, rebound_offset] = cache.ObtainBuffer(mapping.Address(), BufferBytes, true);
        Require(rebound == &buffer && rebound_offset == 0, "Dirty upload unexpectedly replaced the buffer");
        Require(!tracker_callback_ran, "Ring wait ran a callback while tracker upload locks were held");
        Require(Allocations(instance) == before_tracker,
                "Tracked dirty upload allocated a temporary full-size VMA buffer");
        VerifyGpu(scheduler, buffer, readback, [](u64 offset) {
            if (offset >= HoleBegin && offset - HoleBegin < HoleBytes) return GpuHolePattern;
            const bool cpu_dirty =
                (offset >= CpuFirstBegin && offset - CpuFirstBegin < CpuFirstBytes) ||
                (offset >= CpuSecondBegin && offset - CpuSecondBegin < CpuSecondBytes);
            return Pattern(offset, cpu_dirty ? DirtySeed : GuestSeed);
        });
        Require(tracker_callback_ran, "Tracker callback did not resume after upload locks were released");
        std::puts("BUFFER_UPLOAD tracked_dirty PASS is_written=1 dirty_gt_two_rings=1 "
                  "gpu_hole_preserved=1 clean_neighbours_preserved=1 callbacks_excluded=1");
        scheduler.Finish();
    }
};
} // namespace VideoCore

int main() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("lumen-buffer-upload-contract-" + std::to_string(getpid()));
    try {
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("buffer-upload-contract.log");
        UserSettings.Load();
        EmulatorSettings.SetReadbacksMode(GpuReadbacksMode::Disabled);
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::info);
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers,
                "Lumen buffer upload contract", "buffer-upload-contract");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            AmdGpu::Liverpool liverpool;
            Vulkan::Rasterizer rasterizer(instance, scheduler, &liverpool);
            std::exception_ptr failure;
            liverpool.SendCommand<true>([&] {
                try {
                    VideoCore::BufferUploadChunkContractTest::Check(instance, scheduler, rasterizer);
                } catch (...) {
                    failure = std::current_exception();
                    scheduler.Finish();
                }
            });
            if (failure) std::rethrow_exception(failure);
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        std::puts("BUFFER_UPLOAD_CHUNK_CONTRACT PASS");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "BUFFER_UPLOAD_CHUNK_CONTRACT FAIL: %s\n", error.what());
        return 1;
    }
}
