// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/serdes.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/libraries/gnmdriver/gnmdriver.h"
#include "core/user_settings.h"
#include "input/controller.h"
#include "sdl_window.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Core {
class PthreadWaitContractTest final {
public:
    static void InitializeBootMetadata() {
        auto& info = Common::ElfInfo::Instance();
        info.game_serial = "CUSA00000";
        info.title = "Lumen resource permutation contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
}

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
// Valid GCN, identical for every query: write/read LDS offsets0 and4, with
// barriers. No external buffer backing or descriptor is involved. This test
// creates validated modules and matching pipelines; it never submits or dispatches.
constexpr std::array<u32, 13> Code{
    0xbeeb03ff, 0, 0x7e000280, 0x7e020281,
    0xd8340000, 0x00000100, 0xbf8a0000,
    0xd8d80000, 0x02000000, 0xd8340004, 0x00000200,
    0xbf8a0000, 0xbf810000};
constexpr std::array<u32, 16> UserData{};
constexpr u64 CodeHash = 0x5245535641524c44ULL;

struct ModuleObserver {
    PFN_vkCreateShaderModule create = VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateShaderModule;
    std::filesystem::path validator, output;
    struct Record { VkShaderModule module; u32 storage_buffers; };
    std::vector<Record> records;
    bool rejected{};
    static inline ModuleObserver* active{};
    ModuleObserver(std::filesystem::path validator_, std::filesystem::path output_)
        : validator{std::move(validator_)}, output{std::move(output_)} {
        active = this;
        VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateShaderModule = Create;
    }
    ~ModuleObserver() {
        VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateShaderModule = create;
        active = nullptr;
    }
    u32 Inspect(std::span<const u32> words) {
        Require(words.size() >= 5 && words[0] == 0x07230203, "Missing SPIR-V header");
        u32 count{};
        for (size_t i = 5; i < words.size();) {
            const u32 size = words[i] >> 16;
            Require(size && i + size <= words.size(), "Malformed emitted SPIR-V");
            if (spv::Op(words[i] & 0xffff) == spv::Op::OpVariable && size >= 4 &&
                spv::StorageClass(words[i + 3]) == spv::StorageClass::StorageBuffer) ++count;
            i += size;
        }
        return count;
    }
    void Validate(std::span<const u32> words) {
        const auto path = output / ("module-" + std::to_string(records.size()) + ".spv");
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(words.data()), words.size_bytes());
        file.close(); Require(bool(file), "Cannot archive shader");
        const auto child = fork();
        Require(child >= 0, "Cannot start spirv-val");
        if (!child) {
            execl(validator.c_str(), validator.c_str(), "--target-env", "vulkan1.3", path.c_str(),
                  static_cast<char*>(nullptr));
            _exit(127);
        }
        int status{}; pid_t result;
        do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
        Require(result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                "Refusing creation of invalid emitted SPIR-V");
    }
    static VKAPI_ATTR VkResult VKAPI_CALL Create(VkDevice device,
        const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* allocator,
        VkShaderModule* module) {
        auto& self = *active;
        try {
            const std::span words{info->pCode, info->codeSize / sizeof(u32)};
            const auto storage_buffers = self.Inspect(words);
            self.Validate(words); // Before forwarding to the actual host driver.
            const auto result = self.create(device, info, allocator, module);
            if (result == VK_SUCCESS) self.records.push_back({*module, storage_buffers});
            return result;
        } catch (const std::exception& error) {
            self.rejected = true;
            std::fprintf(stderr, "RESOURCE_VARIANT_PREFLIGHT_REJECT %s\n", error.what());
            return VK_ERROR_UNKNOWN;
        }
    }
    u32 StorageBuffers(vk::ShaderModule module) const {
        for (auto it = records.rbegin(); it != records.rend(); ++it)
            if (it->module == static_cast<VkShaderModule>(module)) return it->storage_buffers;
        throw std::runtime_error("Returned module was not observed");
    }
};

} // namespace
#include "core/memory.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

// Owner callbacks run outside PM4 tasks (curr_qid == -1). Give this synthetic
// workload the same real queue-zero context that a graphics task establishes.
template <class Tag, typename Tag::type Member> struct FixtureMemberAccess {
    friend typename Tag::type FixtureMember(Tag) { return Member; }
};
struct CurrentQueueTag {
    using type = s32 AmdGpu::Liverpool::*;
    friend type FixtureMember(CurrentQueueTag);
};
template struct FixtureMemberAccess<CurrentQueueTag, &AmdGpu::Liverpool::curr_qid>;

namespace {
struct GuestPages {
    Core::MemoryManager& memory;
    void* pointer{};
    u64 bytes;
    explicit GuestPages(Core::MemoryManager& memory_, u64 bytes_ = 128_KB)
        : memory(memory_), bytes(bytes_) {
        Require(memory.MapMemory(&pointer, 0, bytes,
            Core::MemoryProt::CpuReadWrite | Core::MemoryProt::GpuReadWrite,
            Core::MemoryMapFlags::NoFlags, Core::VMAType::Flexible,
            "Descriptor publication fixture") == 0, "Cannot map fixture pages");
        std::memset(pointer, 0, bytes);
    }
    VAddr At(u32 page) const { return reinterpret_cast<VAddr>(pointer) + page * 16_KB; }
    ~GuestPages() { memory.UnmapMemory(reinterpret_cast<VAddr>(pointer), bytes); }
};
AmdGpu::Buffer Descriptor(VAddr backing, u32 stride, bool component) {
    AmdGpu::Buffer descriptor{};
    descriptor.base_address = backing; descriptor.stride = stride; descriptor.num_records = 16;
    descriptor.data_format = u32(AmdGpu::DataFormat::Format32_32_32_32);
    descriptor.num_format = u32(AmdGpu::NumberFormat::Float);
    descriptor.dst_sel_x = component ? 4 : 0;
    descriptor.dst_sel_y = component ? 5 : 0;
    descriptor.dst_sel_z = component ? 6 : 0;
    descriptor.dst_sel_w = component ? 7 : 0;
    return descriptor;
}
void CopyDescriptor(VAddr destination, const AmdGpu::Buffer& descriptor) {
    std::memcpy(reinterpret_cast<void*>(destination), &descriptor, sizeof(descriptor));
}
void Produce(Vulkan::Rasterizer& rasterizer, VAddr destination, VAddr source,
             u32 bytes = sizeof(AmdGpu::Buffer)) {
    auto& buffers = rasterizer.GetBufferCache();
    // Force the existing GPU copy route instead of CopyBuffer's CPU-owned fast path.
    const auto [buffer, offset] = buffers.ObtainBuffer(destination, bytes, true);
    Require(buffer != nullptr, "Cannot obtain destination buffer");
    rasterizer.CopyBuffer(destination, source, bytes, false, false);
    Require(buffers.IsRegionGpuModifiedExact(destination, bytes),
            "Producer did not leave the exact descriptor GPU-dirty");
}
bool CheckFetch(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                AmdGpu::Liverpool& liverpool, Vulkan::Rasterizer& rasterizer,
                Core::MemoryManager& memory, bool warm) {
    GuestPages pages(memory);
    const auto a = Descriptor(pages.At(2), 16, false);
    const auto b = Descriptor(pages.At(2), 16, true);
    CopyDescriptor(pages.At(0), a); CopyDescriptor(pages.At(1), b);
    constexpr std::array<u32, 4> fetch{0xc0840300, 0xe00c2000, 0x80020400, 0xbe802000};
    constexpr std::array<u32, 6> code{
        0xbeeb03ff, 0, 0xbe802104, 0xf80000cf, 0x07060504, 0xbf810000};
    std::array<u32, 16> userdata{};
    const auto table = pages.At(0); const auto* fetch_pointer = reinterpret_cast<const u32*>(pages.At(3));
    std::memcpy(reinterpret_cast<void*>(pages.At(3)), fetch.data(), sizeof(fetch));
    std::memcpy(userdata.data() + 2, &table, sizeof(table));
    std::memcpy(userdata.data() + 4, &fetch_pointer, sizeof(fetch_pointer));
    liverpool.regs.vs_program.settings.num_user_regs = 6;
    liverpool.regs.vs_program.settings.num_vgprs = 2;
    liverpool.regs.primitive_type = AmdGpu::PrimitiveType::TriangleList;
    const Shader::ShaderParams params{.user_data = userdata, .code = code,
        .hash = 0x5055424645544300ULL + warm};
    auto& cache = rasterizer.GetPipelineCache();
    const auto query = [&] {
        Shader::Backend::Bindings bindings{};
        return cache.GetProgram(Shader::Stage::Vertex, Shader::LogicalStage::Vertex, params, bindings);
    };
    Vulkan::PipelineCache::Result pre{};
    if (warm) { pre = query(); Require(std::get<0>(pre)->active_vertex_input_mask == 0,
                                    "Fetch A should use only constants"); }
    Produce(rasterizer, table, pages.At(1));
    const auto selected = query(); const auto* info = std::get<0>(selected);
    Require(info->active_vertex_input_mask == 1, "Fetch compiled stale pre-publication selectors");
    Require(*reinterpret_cast<const AmdGpu::Buffer*>(table) == b,
            "Fetch table was not published before compilation");
    Require(!rasterizer.GetBufferCache().IsRegionGpuModifiedExact(table, sizeof(b)),
            "Fetch table remained GPU-dirty after compilation");
    Require(!warm || std::get<1>(selected) != std::get<1>(pre),
            "Warm fetch selection reused the stale A module");
    std::array<vk::ShaderModule, 2> modules{warm ? std::get<1>(pre) : vk::ShaderModule{}, std::get<1>(selected)};
    for (u32 round = 0; round != 4; ++round) {
        const bool live = round & 1;
        CopyDescriptor(pages.At(1), live ? b : a);
        rasterizer.InvalidateMemory(pages.At(1), sizeof(b));
        Produce(rasterizer, table, pages.At(1));
        const auto current = query();
        Require(std::get<0>(current)->active_vertex_input_mask == u32(live),
                "Alternating fetch descriptor selected stale input mask");
        if (modules[live]) Require(modules[live] == std::get<1>(current), "Fetch permutation identity changed");
        modules[live] = std::get<1>(current);
    }
    for (u32 offset : {4u, 0u, 4u}) {
        auto updated_fetch = fetch;
        updated_fetch[1] |= offset; // BUFFER_LOAD_FORMAT_XYZW instruction byte offset
        const auto upload = pages.At(4);
        std::memcpy(reinterpret_cast<void*>(upload), updated_fetch.data(), sizeof(updated_fetch));
        rasterizer.InvalidateMemory(upload, sizeof(updated_fetch));
        Produce(rasterizer, pages.At(3), upload, sizeof(updated_fetch));
        const auto current = query();
        const auto& parsed = std::get<2>(current);
        Require(parsed && parsed->attributes.size() == 1 &&
                    parsed->attributes.front().inst_offset == offset &&
                    parsed->attributes.front().GetSharp(*std::get<0>(current)).base_address ==
                        b.base_address + offset,
                "GPU-written fetch instructions reused stale fetch offsets");
    }
    std::fprintf(stderr, "FETCH_PUBLICATION_PASS warm=%u pre_read=1 permutations=2 alternating_hits=4 "
                        "producer=GPU_COPY consumer_dispatches=0\n", warm);
    scheduler.Finish(); return true;
}

bool CheckSrt(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
              AmdGpu::Liverpool& liverpool, Vulkan::Rasterizer& rasterizer,
              Core::MemoryManager& memory, bool warm) {
    GuestPages pages(memory);
    const auto a = Descriptor(pages.At(2), 16, true);
    const auto b = Descriptor(pages.At(2), 32, true);
    CopyDescriptor(pages.At(0), a); CopyDescriptor(pages.At(1), b);
    // S_LOAD_DWORDX4 s8:11 from s2:3; BUFFER_STORE_DWORD using s8:11.
    constexpr std::array<u32, 9> code{0xbeeb03ff, 0, 0xc0840300, 0xbf8c007f,
        0x7e000283, 0x7e020287, 0xe0702000, 0x80020100, 0xbf810000};
    std::array<u32, 16> userdata{}; const auto table = pages.At(0);
    std::memcpy(userdata.data() + 2, &table, sizeof(table));
    auto& regs = liverpool.GetCsRegs();
    regs.settings.num_user_regs = 4; regs.settings.num_vgprs = 2;
    regs.num_thread_x.full = regs.num_thread_y.full = regs.num_thread_z.full = 1;
    const Shader::ShaderParams params{.user_data = userdata, .code = code,
        .hash = 0x5055425352540000ULL + warm};
    auto& cache = rasterizer.GetPipelineCache();
    const auto query = [&] {
        Shader::Backend::Bindings bindings{};
        return cache.GetProgram(Shader::Stage::Compute, Shader::LogicalStage::Compute, params, bindings);
    };
    Vulkan::PipelineCache::Result pre{}; if (warm) pre = query();
    Produce(rasterizer, table, pages.At(1));
    const auto selected = query(); const auto* info = std::get<0>(selected);
    Require(info->buffers.size() == 1 && info->buffers[0].GetSharp(*info) == b,
            "SRT compiled stale pre-publication descriptor");
    Require(!rasterizer.GetBufferCache().IsRegionGpuModifiedExact(table, sizeof(b)),
            "SRT remained GPU-dirty after compilation");
    Require(!warm || std::get<1>(selected) != std::get<1>(pre),
            "Warm SRT selection reused the stale A module");
    std::array<vk::ShaderModule, 2> modules{warm ? std::get<1>(pre) : vk::ShaderModule{}, std::get<1>(selected)};
    for (u32 round = 0; round != 4; ++round) {
        const bool second = round & 1;
        CopyDescriptor(pages.At(1), second ? b : a);
        rasterizer.InvalidateMemory(pages.At(1), sizeof(b));
        Produce(rasterizer, table, pages.At(1));
        const auto current = query(); const auto* current_info = std::get<0>(current);
        Require(current_info->buffers[0].GetSharp(*current_info) == (second ? b : a),
                "Alternating SRT selected stale descriptor");
        if (modules[second]) Require(modules[second] == std::get<1>(current), "SRT permutation identity changed");
        modules[second] = std::get<1>(current);
    }
    std::fprintf(stderr, "SRT_PUBLICATION_PASS warm=%u pre_read=1 permutations=2 alternating_hits=4 "
                        "producer=GPU_COPY consumer_dispatches=0\n", warm);
    scheduler.Finish(); return true;
}

void CheckGraphicsRuntimePrefilter(const Vulkan::Instance& instance,
                                  Vulkan::Scheduler& scheduler, AmdGpu::Liverpool& liverpool,
                                  Core::MemoryManager& memory) {
    GuestPages pages(memory);
    const auto descriptor = Descriptor(pages.At(2), 16, true);
    CopyDescriptor(pages.At(0), descriptor);
    constexpr std::array<u32, 4> fetch{0xc0840300, 0xe00c2000, 0x80020400, 0xbe802000};
    constexpr std::array<u32, 6> code{
        0xbeeb03ff, 0, 0xbe802104, 0xf80000cf, 0x07060504, 0xbf810000};
    std::array<u32, 16> userdata{};
    const VAddr table = pages.At(0), fetch_pointer = pages.At(3);
    std::memcpy(reinterpret_cast<void*>(fetch_pointer), fetch.data(), sizeof(fetch));
    std::memcpy(userdata.data() + 2, &table, sizeof(table));
    std::memcpy(userdata.data() + 4, &fetch_pointer, sizeof(fetch_pointer));
    liverpool.regs.vs_program.settings.num_user_regs = 6;
    liverpool.regs.vs_program.settings.num_vgprs = 2;
    liverpool.regs.primitive_type = AmdGpu::PrimitiveType::TriangleList;
    const auto saved_step_rate = liverpool.regs.vgt_instance_step_rate_0;
    const Shader::ShaderParams params{
        .user_data = userdata, .code = code, .hash = 0x50524546494c5445ULL};
    Vulkan::PipelineCache cache(instance, scheduler, &liverpool);
    std::vector<VAddr> prepared;
    cache.SetGuestSourceReader([&](VAddr address, u64 size) {
        Require(size == 4096 && (address & 4095) == 0,
                "Runtime prefilter source was not a complete aligned page");
        prepared.push_back(address);
        return memory.GetMappedRangeSize(address, size) == size;
    });
    const auto query = [&](u32 step_rate) {
        prepared.clear();
        liverpool.regs.vgt_instance_step_rate_0 = step_rate;
        Shader::Backend::Bindings bindings{};
        return cache.GetProgram(Shader::Stage::Vertex, Shader::LogicalStage::Vertex,
                                params, bindings);
    };
    const auto first = query(1);
    Require(std::get<1>(query(1)) == std::get<1>(first), "Single runtime variant missed cache");
    const auto single_variant_pages = prepared;
    Require(!single_variant_pages.empty(), "Runtime fixture did not read any guest sources");
    const auto second = query(2);
    Require(std::get<1>(second) != std::get<1>(first),
            "Distinct graphics runtime information reused the first module");
    for (u32 round = 0; round != 8; ++round) {
        const bool use_second = (round & 1) == 0;
        const auto& expected = use_second ? second : first;
        const auto selected = query(use_second ? 2 : 1);
        Require(std::get<1>(selected) == std::get<1>(expected) &&
                    std::get<0>(selected) == std::get<0>(expected) &&
                    std::get<3>(selected) == std::get<3>(expected),
                "Runtime prefilter changed retained variant identity");
        Require(prepared == single_variant_pages,
                "Incompatible graphics runtime variant unnecessarily read guest sources");
        const auto* info = std::get<0>(selected);
        const auto& selected_fetch = std::get<2>(selected);
        Require(info->active_vertex_input_mask == 1 && selected_fetch &&
                    selected_fetch->attributes.size() == 1 &&
                    selected_fetch->attributes.front().GetSharp(*info) == descriptor,
                "Runtime prefilter changed selected fetch descriptors");
    }
    liverpool.regs.vgt_instance_step_rate_0 = saved_step_rate;
    std::fprintf(stderr,
                 "GRAPHICS_RUNTIME_PREFILTER_PASS variants=2 alternating_hits=8 "
                 "prepared_pages_per_hit=%zu selected_module_and_descriptors_preserved=1\n",
                 single_variant_pages.size());
}
bool CheckNested(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                 AmdGpu::Liverpool& liverpool, Vulkan::Rasterizer& rasterizer,
                 Core::MemoryManager& memory, bool warm) {
    GuestPages pages(memory);
    const auto a = Descriptor(pages.At(4), 16, true);
    const auto b = Descriptor(pages.At(4), 32, true);
    CopyDescriptor(pages.At(2), a);
    CopyDescriptor(pages.At(5), b);
    // The CPU still sees a valid old table A; the GPU redirects the root to B.
    auto pointer = pages.At(2);
    std::memcpy(reinterpret_cast<void*>(pages.At(0)), &pointer, sizeof(pointer));
    pointer = pages.At(5);
    std::memcpy(reinterpret_cast<void*>(pages.At(1)), &pointer, sizeof(pointer));
    constexpr std::array<u32, 11> code{0xbeeb03ff, 0, 0xc0420300, 0xbf8c007f,
        0xc0840500, 0xbf8c007f, 0x7e000283, 0x7e020287, 0xe0702000, 0x80020100, 0xbf810000};
    std::array<u32,16> userdata{}; const auto root = pages.At(0);
    std::memcpy(userdata.data()+2,&root,sizeof(root));
    auto& regs=liverpool.GetCsRegs(); regs.settings.num_user_regs=4; regs.settings.num_vgprs=2;
    regs.num_thread_x.full=regs.num_thread_y.full=regs.num_thread_z.full=1;
    const Shader::ShaderParams params{.user_data=userdata,.code=code,.hash=0x5055424e45535400ULL+warm};
    auto& cache=rasterizer.GetPipelineCache();
    const auto query=[&] { Shader::Backend::Bindings bindings{};
        return cache.GetProgram(Shader::Stage::Compute,Shader::LogicalStage::Compute,params,bindings); };
    Vulkan::PipelineCache::Result pre{}; if(warm) pre=query();
    Produce(rasterizer,root,pages.At(1));
    const auto selected=query(); const auto* info=std::get<0>(selected);
    Require(info->buffers.size()==1 && info->buffers[0].GetSharp(*info)==b,
            "Nested SRT followed stale root before publishing its GPU pointer");
    Require(!warm || std::get<1>(pre)!=std::get<1>(selected), "Nested SRT reused old pointer specialization");
    std::fprintf(stderr,"NESTED_SRT_PUBLICATION_PASS warm=%u root_pointer_published_before_deref=1 "
                        "producer=GPU_COPY consumer_dispatches=0\n",warm);
    scheduler.Finish(); return true;
}

constexpr std::array<u32, 7> MainCode{0xbeeb03ff, 3, 0x7e000280, 0x7e020287,
                                    0xe0702000, 0x80000100, 0xbf810000};
void ProgramBlob(VAddr address, u64 hash, bool fallback, u32 value = 11) {
    std::memset(reinterpret_cast<void*>(address), 0, 256);
    auto code = MainCode;
    code[1] = fallback ? UINT32_MAX : 3;
    code[3] = 0x7e020280u | value;
    std::memcpy(reinterpret_cast<void*>(address), code.data(), sizeof(code));
    AmdGpu::BinaryInfo metadata{};
    metadata.signature = AmdGpu::BinaryInfo::signature_ref;
    metadata.length = sizeof(code);
    metadata.shader_hash = hash;
    std::memcpy(reinterpret_cast<void*>(address + (fallback ? 224 : 32)), &metadata, sizeof(metadata));
}
void CheckMainProgram(Vulkan::Scheduler& scheduler, AmdGpu::Liverpool& liverpool,
                      Vulkan::Rasterizer& rasterizer, Core::MemoryManager& memory,
                      bool warm, bool fallback) {
    GuestPages code_pages(memory, 16_KB), source_pages(memory, 16_KB);
    const VAddr base = code_pages.At(0) + 16_KB - 256;
    const VAddr source = source_pages.At(0);
    const u64 hash_b = 0x5055424d41494e00ULL + warm + u32(fallback) * 2;
    const u64 hash_a = hash_b + 16;
    auto& regs = liverpool.GetCsRegs();
    regs.address = base >> 8;
    regs.settings.num_user_regs = 4; regs.settings.num_vgprs = 2;
    regs.num_thread_x.full = regs.num_thread_y.full = regs.num_thread_z.full = 1;
    const auto output = Descriptor(source + 4096, 16, true);
    std::memcpy(regs.user_data.data(), &output, sizeof(output));
    auto& cache = rasterizer.GetPipelineCache();
    const auto query = [&] {
        const auto params = cache.GetShaderParams(regs);
        Shader::Backend::Bindings bindings{};
        return std::pair{params, cache.GetProgram(Shader::Stage::Compute,
            Shader::LogicalStage::Compute, params, bindings)};
    };
    Vulkan::PipelineCache::Result prior{};
    if (warm) {
        ProgramBlob(base, hash_a, fallback, 7);
        auto initial = query();
        Require(initial.first.hash == hash_a, "Warm initial main program metadata mismatch");
        prior = initial.second;
    } // Cold storage has no valid header or metadata until GPU publication.
    ProgramBlob(source, hash_b, fallback);
    Produce(rasterizer, base, source, 256);
    auto selected = query();
    Require(selected.first.hash == hash_b && selected.first.code.size_bytes() == sizeof(MainCode),
            "Main program header/metadata was read before GPU publication");
    Require(selected.first.code[0] == MainCode[0] && selected.first.code[3] == (0x7e020280u | 11),
            "Main code span still contains stale CPU instructions");
    Require(!warm || std::get<1>(prior) != std::get<1>(selected.second),
            "Warm main shader reused the prior metadata identity");
    auto hit = query();
    Require(std::get<1>(hit.second) == std::get<1>(selected.second), "Main shader warm cache miss");
    std::fprintf(stderr, "MAIN_PROGRAM_PUBLICATION_PASS warm=%u fallback=%u first_header_prepared=1 "
                        "metadata_at_page_end=%u validated_code_span=1 cache_hit=1 consumer_dispatches=0\n",
                 warm, fallback, fallback);
    scheduler.Finish();
}
void CheckMainBounds(Vulkan::Rasterizer& rasterizer, Core::MemoryManager& memory) {
    GuestPages pages(memory, 16_KB);
    const VAddr base = pages.At(0) + 16_KB - 256;
    AmdGpu::ComputeProgram regs{}; regs.address = base >> 8;
    auto& cache = rasterizer.GetPipelineCache();
    const auto expect_rejection = [&](const char* reason) {
        bool rejected{};
        try { (void)cache.GetShaderParams(regs); }
        catch (const std::runtime_error& error) {
            rejected = true;
            std::fprintf(stderr, "MAIN_PROGRAM_REJECT reason=%s error=%s\n", reason, error.what());
        }
        Require(rejected, "Main program accepted an unavailable source range");
    };
    // No tag: the 7-byte probe must stop at the mapped page boundary.
    std::memset(reinterpret_cast<void*>(base), 0, 256);
    expect_rejection("no-metadata-before-unmapped-page");
    // A full signature fits, while the BinaryInfo record crosses the boundary.
    std::memcpy(reinterpret_cast<void*>(base + 248), AmdGpu::BinaryInfo::signature_ref.data(), 7);
    expect_rejection("truncated-full-record");
    // A partial signature cannot authorize even the seven-byte comparison.
    std::memset(reinterpret_cast<void*>(base + 248), 0, 8);
    std::memcpy(reinterpret_cast<void*>(base + 252), AmdGpu::BinaryInfo::signature_ref.data(), 4);
    expect_rejection("truncated-signature");
    for (u32 length : {0u, 3u, 4096u}) {
        ProgramBlob(base, 0x424f554e4453ULL, false);
        auto* metadata = reinterpret_cast<AmdGpu::BinaryInfo*>(base + 32);
        metadata->length = length;
        expect_rejection(length == 0 ? "zero-code-length" : length == 3 ? "unaligned-code-length" :
                         "code-span-crosses-unmapped-page");
    }
    ProgramBlob(base, 0x424f554e4453ULL, false);
    Require(memory.Protect(pages.At(0), 16_KB, Core::MemoryProt::NoAccess) == 0,
            "Cannot protect fixture main program");
    expect_rejection("logical-no-read");
    Require(memory.Protect(pages.At(0), 16_KB,
                Core::MemoryProt::CpuReadWrite | Core::MemoryProt::GpuReadWrite) == 0,
            "Cannot restore fixture main program protection");
    std::puts("MAIN_PROGRAM_BOUNDS_PASS cases=7 no_invalid_memory_reads=1 consumer_dispatches=0");
}

void CheckEmbeddedPrograms(Vulkan::Rasterizer& rasterizer, Core::MemoryManager& memory) {
    using namespace Libraries::GnmDriver;
    struct EmbeddedCase {
        decltype(&sceGnmSetEmbeddedPsShader) build_packet;
        u32 shader_id;
        u32 program_register;
        size_t binary_words;
        size_t code_words;
        u64 hash;
    };
    constexpr std::array cases{
        EmbeddedCase{sceGnmSetEmbeddedPsShader, 0, 0x08, 32, 8, 0x1d39766db0a45b2b},
        EmbeddedCase{sceGnmSetEmbeddedPsShader, 1, 0x08, 27, 6, 0x0000000098b9cb94},
        EmbeddedCase{sceGnmSetEmbeddedVsShader, 0, 0x48, 32, 16, 0x9b2da5cf47f8c29f},
    };
    auto& cache = rasterizer.GetPipelineCache();
    for (const auto& fixture : cases) {
        std::array<u32, 64> command{};
        Require(fixture.build_packet(command.data(), command.size(), fixture.shader_id, 0) == 0,
                "Failed to emit embedded shader packet");
        const auto header = std::bit_cast<AmdGpu::PM4Type3Header>(command[0]);
        Require(header.type == AmdGpu::PM4Type3Header::TYPE &&
                    header.opcode == AmdGpu::PM4ItOpcode::SetShReg &&
                    command[1] == fixture.program_register,
                "Missing embedded shader address registers");
        const VAddr base = (VAddr(command[3]) << 40) | (VAddr(command[2]) << 8);
        Require(memory.GetMappedRangeSize(base, sizeof(u32)) == 0,
                "Embedded shader fixture unexpectedly belongs to the guest VM");
        AmdGpu::ShaderProgram program{};
        program.address = base >> 8;
        const auto params = cache.GetShaderParams(program);
        const auto binary = GetEmbeddedShaderCode(base);
        Require(binary.size() == fixture.binary_words &&
                    reinterpret_cast<VAddr>(binary.data()) == base,
                "Embedded lookup must return the exact binary span");
        Require(params.hash == fixture.hash && params.code.size() == fixture.code_words &&
                    params.code.data() == binary.data() && params.code.back() == 0xbf810000,
                "Embedded shader code or metadata was not resolved");
        Require(GetEmbeddedShaderCode(base + sizeof(u32)).empty() &&
                    GetEmbeddedShaderCode(base + binary.size_bytes()).empty(),
                "Embedded lookup accepted an interior or end address");

        // The same bytes at another host address must still use the guest validation path.
        alignas(256) std::array<u32, 32> copy{};
        std::ranges::copy(binary, copy.begin());
        const auto copy_base = reinterpret_cast<VAddr>(copy.data());
        Require(GetEmbeddedShaderCode(copy_base).empty(), "Unregistered host source was accepted");
        program.address = copy_base >> 8;
        bool rejected{};
        try {
            (void)cache.GetShaderParams(program);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        Require(rejected, "Renderer accepted an unregistered host shader");
    }
    std::puts("EMBEDDED_PROGRAMS_PASS ps=2 vs=1 unregistered_copies_rejected=3");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 1) { std::puts("Shader source publication SKIP: validator and output directory required"); return 77; }
        Require(argc == 3, "Expected validator and output directory");
        const std::filesystem::path output(argv[2]); std::filesystem::create_directories(output);
        const auto path = std::filesystem::temp_directory_path() /
            ("lumen-publication-order-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("publication-order.log"); UserSettings.Load();
        EmulatorSettings.SetPipelineCacheEnabled(false); EmulatorSettings.SetPipelineCacheArchived(false);
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::warn);
        bool all = true;
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320,240,&controllers,"Descriptor publication order", "publication-order");
            Vulkan::Instance instance(window,-1,false,false);
            Vulkan::Scheduler scheduler(instance); AmdGpu::Liverpool liverpool;
            auto& memory = *Core::Memory::Instance();
            Vulkan::Rasterizer rasterizer(instance,scheduler,&liverpool);
            ModuleObserver observer{argv[1],output};
            std::exception_ptr failure;
            liverpool.SendCommand<true>([&] {
                auto& current_queue = liverpool.*FixtureMember(CurrentQueueTag{});
                const auto previous_queue = current_queue;
                current_queue = AmdGpu::Liverpool::GfxQueueId;
                try {
                    CheckEmbeddedPrograms(rasterizer, memory);
                    for (bool warm : {false, true}) {
                        all &= CheckFetch(instance,scheduler,liverpool,rasterizer,memory,warm);
                        all &= CheckSrt(instance,scheduler,liverpool,rasterizer,memory,warm);
                        all &= CheckNested(instance,scheduler,liverpool,rasterizer,memory,warm);
                        for (bool fallback : {false, true})
                            CheckMainProgram(scheduler,liverpool,rasterizer,memory,warm,fallback);
                    }
                    CheckMainBounds(rasterizer,memory);
                    CheckGraphicsRuntimePrefilter(instance,scheduler,liverpool,memory);
                } catch (...) { failure = std::current_exception(); }
                current_queue = previous_queue;
            });
            if(failure) std::rethrow_exception(failure);
            scheduler.Finish();
            std::fprintf(stderr,"SOURCE_PUBLICATION_SUMMARY cases=11 bounds_rejections=7 passed_all=%u validated_modules=%zu "
                "consumer_dispatches=0 runtime_pre_read=1\n",all,observer.records.size());
        }
        Common::Log::Shutdown(); UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path); return all ? 0 : 1;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"PUBLICATION_ORDER_FIXTURE_ERROR %s\n",error.what()); return 2;
    }
}
