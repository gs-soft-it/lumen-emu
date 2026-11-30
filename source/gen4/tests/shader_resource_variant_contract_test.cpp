// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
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
#include "core/user_settings.h"
#include "input/controller.h"
#include "sdl_window.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "video_core/amdgpu/liverpool.h"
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

struct SavedMeta {
    std::vector<u8> bytes;
    size_t permutation{};
    u32 shared_bytes{};
    u32 buffers{};
};

void WaitForWrites() {
    constexpr std::array<u32, 2> marker{0x52455356, 0x41524941};
    static u32 sequence{};
    auto expected = marker; expected[1] ^= ++sequence;
    auto& database = Storage::DataBase::Instance();
    Require(database.Save(Storage::BlobType::ShaderProfile, "variant-writes-complete",
                           std::vector<u32>(expected.begin(), expected.end())), "Cannot queue database marker");
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
                      "CUSA00000/variant-writes-complete.bin";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        std::array<u32, 2> actual{}; std::ifstream file(path, std::ios::binary);
        file.read(reinterpret_cast<char*>(actual.data()), sizeof(actual));
        if (file && actual == expected) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    throw std::runtime_error("Timed out waiting for real metadata writes");
}

std::vector<SavedMeta> ReadMetadata(u64 hash) {
    std::vector<SavedMeta> saved;
    Storage::DataBase::Instance().ForEachBlob(Storage::BlobType::ShaderMeta,
        [&](std::vector<u8>&& bytes) {
            SavedMeta result{.bytes = bytes};
            Serialization::Archive archive{std::move(bytes)};
            Serialization::Reader reader{archive};
            u32 meta_version{}, binary_version{}; u64 permutation_hash{};
            reader.Read(meta_version); reader.Read(binary_version); reader.Read(permutation_hash);
            reader.Read(result.permutation);
            Shader::StageSpecialization spec{}; Shader::Info info{};
            Require(spec.Deserialize(archive) && info.Deserialize(archive), "Cannot parse stored metadata");
            if (info.pgm_hash != hash) return;
            result.shared_bytes = spec.runtime_info.cs_info.shared_memory_size;
            result.buffers = info.buffers.size();
            saved.push_back(std::move(result));
        });
    std::ranges::sort(saved, {}, &SavedMeta::permutation);
    return saved;
}

void CheckSamplerPermutations(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                              AmdGpu::Liverpool& liverpool, ModuleObserver& observer) {
    // IMAGE_SAMPLE_L and a live position export. The MSAA permutation lowers
    // the same guest instruction to a texel fetch without a Vulkan sampler.
    constexpr std::array<u32, 7> code{0xbeeb03ff, 0, 0xf0900100, 0x00400400,
                                      0xf80000cf, 0x04040404, 0xbf810000};
    std::array<u32, 16> user_data{};
    user_data[8] = 1u << 15;
    liverpool.regs.vs_program.settings.num_user_regs = 12;
    liverpool.regs.vs_program.settings.num_vgprs = 2;
    const Shader::ShaderParams params{.user_data = user_data, .code = code, .hash = CodeHash + 128};
    auto& database = Storage::DataBase::Instance();
    const auto exercise = [&](Vulkan::PipelineCache& cache, bool restored) {
        for (const unsigned step : {0, 1, 2, 3}) {
            const bool multisampled = (step & 1) != 0;
            auto image = AmdGpu::Image::Null(false);
            image.base_address = 1;
            image.type = u32(multisampled ? AmdGpu::ImageType::Color2DMsaa : AmdGpu::ImageType::Color2D);
            image.last_level = multisampled;
            std::memcpy(user_data.data(), &image, sizeof(image));
            const size_t before = observer.records.size();
            Shader::Backend::Bindings bindings{};
            const auto result = cache.GetProgram(Shader::Stage::Vertex, Shader::LogicalStage::Vertex,
                                                 params, bindings);
            const auto* info = std::get<0>(result);
            Require(info->samplers.size() == 1 && info->IsSamplerUsed(0) != multisampled &&
                        bindings.unified == 2, "Wrong sampler slot on selected permutation");
            Require(observer.records.size() == before + (!restored && step < 2),
                    "Sampler permutation compiled on a warm cache hit");
        }
    };
    {
        Vulkan::PipelineCache cache(instance, scheduler, &liverpool);
        exercise(cache, false);
    }
    WaitForWrites();
    database.Close();
    database.Open();
    const auto rows = ReadMetadata(params.hash);
    Require(rows.size() == 2, "Sampler permutations did not reach the disk cache");
    Vulkan::PipelineCache cache(instance, scheduler, &liverpool);
    for (auto row = rows.rbegin(); row != rows.rend(); ++row) {
        auto bytes = row->bytes;
        Serialization::Archive archive{std::move(bytes)};
        Require(cache.LoadPipelineStage(archive, u32(Shader::LogicalStage::Vertex)),
                "Sampler permutation failed actual disk reload");
    }
    exercise(cache, true);
    database.FinishPreload();
    std::puts("SAMPLER_PERMUTATIONS PASS: 2D/MSAA, cold, warm, reverse disk reload");
}

bool Probe(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
           AmdGpu::Liverpool& liverpool, ModuleObserver& observer) {
    bool all_consistent = true;
    auto& regs = liverpool.GetCsRegs();
    regs.settings.num_user_regs = 0;
    regs.settings.num_vgprs = 1;
    regs.num_thread_x.full = regs.num_thread_y.full = regs.num_thread_z.full = 1;
    auto& database = Storage::DataBase::Instance();
    database.Open(); database.FinishPreload();
    CheckSamplerPermutations(instance, scheduler, liverpool, observer);
    for (const bool distinct_runtime : {false, true}) for (const bool first_spill : {false, true}) {
        // Separate synthetic program identities keep the four independent
        // cold/warm experiments from overwriting each other's database rows.
        const Shader::ShaderParams params{.user_data = UserData, .code = Code,
            .hash = CodeHash + u32(distinct_runtime) * 2 + u32(first_spill)};
        std::array<u64, 2> persisted_hashes{};
        u32 limit{};
        const auto exercise = [&](Vulkan::PipelineCache& cache, bool restored,
                                  const std::vector<SavedMeta>* saved_metadata) {
            limit = cache.GetProfile().max_shared_memory_size;
            const u32 native_bytes = 512;
            const u32 spill_bytes = (limit / 512 + 1) * 512;
            Require(limit >= native_bytes && spill_bytes <= 65536,
                    "Host does not expose legal guest LDS sizes straddling its real limit");
            std::fprintf(stderr, "RESOURCE_VARIANT_PROFILE max_shared=%u native_bytes=%u spill_bytes=%u first_spill=%u distinct_runtime=%u restored=%u\n",
                         limit, native_bytes, spill_bytes, first_spill, distinct_runtime, restored);
            Vulkan::DescriptorHeap heap;
            struct Retained {
                std::unique_ptr<Vulkan::ComputePipeline> pipeline;
                const Shader::Info* info{};
                u32 expected_buffers{};
                Vulkan::ComputePipeline::SerializationSupport serialization{};
            };
            std::array<Retained, 2> retained;
            std::array<vk::ShaderModule, 2> selected{};
            std::array<const Shader::Info*, 2> selected_infos{};
            for (u32 query = 0; query < 6; ++query) {
                const bool spill = (query & 1) ? !first_spill : first_spill;
                regs.settings.lds_dwords = (spill ? spill_bytes : native_bytes) / 512;
                // The independent key change isolates resource publication
                // from a missing LDS-size key in the original implementation.
                regs.settings.tgid_enable = distinct_runtime && spill ? 1 : 0;
                const size_t creates_before = observer.records.size();
                Shader::Backend::Bindings emitted_bindings{};
                auto result = cache.GetProgram(Shader::Stage::Compute, Shader::LogicalStage::Compute,
                                              params, emitted_bindings);
                const auto* info = std::get<0>(result);
                const auto module = std::get<1>(result);
                Require(info && bool(module) && !observer.rejected, "Production lookup failed");
                const auto spv_buffers = observer.StorageBuffers(module);
                const auto info_buffers = info->buffers.size();
                const auto spill_resources = std::ranges::count_if(info->buffers, [](const auto& resource) {
                    return resource.buffer_type == Shader::BufferType::SharedMemory;
                });
                Shader::Backend::Bindings owner_bindings{}; info->AddBindings(owner_bindings);
                const bool consistent = spv_buffers == info_buffers &&
                    emitted_bindings.buffer == spv_buffers && owner_bindings.buffer == spv_buffers &&
                    spill_resources == static_cast<u32>(spill) && spv_buffers == static_cast<u32>(spill);
                all_consistent &= consistent;
                if (query < 2) {
                    selected[spill] = module; selected_infos[spill] = info;
                    if (!restored) persisted_hashes[spill] = std::get<3>(result);
                } else {
                    Require(module == selected[spill] && info == selected_infos[spill],
                            "A cache hit did not preserve selected module/Info identity");
                }
                if (restored) {
                    all_consistent &= observer.records.size() == creates_before &&
                                      std::get<3>(result) == persisted_hashes[spill];
                }
                if (consistent && !retained[spill].pipeline) {
                    // Never create a pipeline for the RED module/layout mismatch.
                    // A validated, matching module/layout is safe to compile;
                    // no command buffer, resource binding or dispatch follows.
                    auto& old = retained[spill]; old.info = info; old.expected_buffers = spv_buffers;
                    old.pipeline = std::make_unique<Vulkan::ComputePipeline>(instance, scheduler,
                        heap, cache.GetProfile(), vk::PipelineCache{},
                        Vulkan::ComputePipelineKey{std::get<3>(result)}, *info, module,
                        old.serialization, restored);
                }
                if (restored && query == 3 && saved_metadata && !saved_metadata->empty()) {
                    const auto before = observer.records.size();
                    auto bytes = saved_metadata->front().bytes;
                    Serialization::Archive archive{std::move(bytes)};
                    Require(cache.LoadPipelineStage(archive, u32(Shader::LogicalStage::Compute)) &&
                                observer.records.size() == before,
                            "Duplicate reload with live pipelines created another module");
                }
                u32 retained_checked{};
                for (const auto& old : retained) if (old.pipeline) {
                    const auto& old_info = old.pipeline->GetStage(Shader::LogicalStage::Compute);
                    Shader::Backend::Bindings old_bindings{}; old_info.AddBindings(old_bindings);
                    const bool stable = &old_info == old.info &&
                        old_info.buffers.size() == old.expected_buffers &&
                        old_bindings.buffer == old.expected_buffers;
                    all_consistent &= stable;
                    Require(stable, "Selecting another variant mutated an existing pipeline's Info");
                    ++retained_checked;
                }
                std::fprintf(stderr,
                    "RESOURCE_VARIANT_%s restored=%u distinct_runtime=%u first_spill=%u query=%u requested_spill=%u new_module=%u "
                    "owner_buffers=%zu owner_spill=%zu spv_storage_buffers=%u return_next_binding=%u "
                    "owner_next_binding=%u info=%p retained_pipelines_checked=%u permutation=0x%llx dispatches=0\n",
                    consistent ? "PASS" : "RED", restored, distinct_runtime, first_spill, query, spill,
                    observer.records.size() != creates_before, info_buffers,
                    static_cast<size_t>(spill_resources), spv_buffers, emitted_bindings.buffer,
                    owner_bindings.buffer, static_cast<const void*>(info), retained_checked,
                    static_cast<unsigned long long>(std::get<3>(result)));
            }
            all_consistent &= selected_infos[0] != selected_infos[1];
        };
        { Vulkan::PipelineCache cache(instance, scheduler, &liverpool); exercise(cache, false, nullptr); }
        WaitForWrites(); database.Close(); database.Open();
        const auto saved = ReadMetadata(params.hash);
        all_consistent &= saved.size() == 2;
        for (const auto& row : saved) {
            const bool consistent = row.buffers == u32(row.shared_bytes > limit);
            all_consistent &= consistent;
            std::fprintf(stderr, "RESOURCE_VARIANT_META_%s hash=0x%llx permutation=%zu shared_bytes=%u buffers=%u\n",
                         consistent ? "PASS" : "RED", static_cast<unsigned long long>(params.hash),
                         row.permutation, row.shared_bytes, row.buffers);
        }
        {
            Vulkan::PipelineCache restored(instance, scheduler, &liverpool);
            for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
                auto bytes = it->bytes; Serialization::Archive archive{std::move(bytes)};
                Require(restored.LoadPipelineStage(archive, u32(Shader::LogicalStage::Compute)),
                        "Cannot reload actual stored shader stage in nonzero-first order");
            }
            if (!saved.empty()) {
                const auto before = observer.records.size();
                auto bytes = saved.front().bytes; Serialization::Archive archive{std::move(bytes)};
                Require(restored.LoadPipelineStage(archive, u32(Shader::LogicalStage::Compute)) &&
                            observer.records.size() == before,
                        "Duplicate stage reload created another module");
            }
            exercise(restored, true, &saved);
        }
    }
    database.Close();
    {
        // Sixteen legal runtime combinations exceed Program::MaxPermutations8,
        // exercising small_vector relocation without submitting any work.
        Vulkan::PipelineCache cache(instance, scheduler, &liverpool);
        Vulkan::DescriptorHeap heap;
        const u32 limit = cache.GetProfile().max_shared_memory_size;
        const u32 spill_bytes = (limit / 512 + 1) * 512;
        const Shader::ShaderParams params{.user_data = UserData, .code = Code, .hash = CodeHash + 4};
        std::array<const Shader::Info*, 16> infos{};
        std::array<vk::ShaderModule, 16> modules{};
        std::array<std::unique_ptr<Vulkan::ComputePipeline>, 2> retained;
        std::array<Vulkan::ComputePipeline::SerializationSupport, 2> serialization{};
        const auto query = [&](u32 index, bool revisit) {
            const bool spill = index & 1;
            regs.settings.lds_dwords = (spill ? spill_bytes : 512) / 512;
            regs.settings.tgid_enable = index / 2;
            const auto before = observer.records.size();
            Shader::Backend::Bindings bindings{};
            auto result = cache.GetProgram(Shader::Stage::Compute, Shader::LogicalStage::Compute,
                                          params, bindings);
            const auto* info = std::get<0>(result); const auto module = std::get<1>(result);
            const auto expected = u32(spill);
            const bool consistent = info && info->buffers.size() == expected &&
                bindings.buffer == expected && observer.StorageBuffers(module) == expected;
            all_consistent &= consistent;
            if (revisit) {
                Require(info == infos[index] && module == modules[index] && observer.records.size() == before,
                        "Relocating module vector changed a prior variant identity");
            } else {
                infos[index] = info; modules[index] = module;
                if (index < 2 && consistent) {
                    retained[index] = std::make_unique<Vulkan::ComputePipeline>(instance, scheduler,
                        heap, cache.GetProfile(), vk::PipelineCache{},
                        Vulkan::ComputePipelineKey{std::get<3>(result)}, *info, module,
                        serialization[index], false);
                }
            }
            for (u32 i = 0; i < retained.size(); ++i) if (retained[i]) {
                const auto& prior = retained[i]->GetStage(Shader::LogicalStage::Compute);
                Shader::Backend::Bindings prior_bindings{}; prior.AddBindings(prior_bindings);
                Require(&prior == infos[i] && prior.buffers.size() == i && prior_bindings.buffer == i,
                        "Module vector growth invalidated an existing ComputePipeline Info");
            }
            std::fprintf(stderr, "RESOURCE_VARIANT_GROWTH_%s index=%u revisit=%u tgid_mask=%u spill=%u info=%p buffers=%zu nextbinding=%u dispatches=0\n",
                         consistent ? "PASS" : "RED", index, revisit, index / 2, spill,
                         static_cast<const void*>(info), info->buffers.size(), bindings.buffer);
        };
        for (u32 i = 0; i < infos.size(); ++i) query(i, false);
        for (u32 i = infos.size(); i-- > 0;) query(i, true);
    }
    return all_consistent;
}
}

int main(int argc, char** argv) {
    if (argc == 1) {
        std::puts("Resource permutation contract SKIP: explicit --spirv-val and --output-dir required");
        return 77;
    }
    try {
        std::filesystem::path validator, output;
        for (int i = 1; i < argc; ++i) {
            Require(i + 1 < argc, "Expected option value");
            const std::string_view option{argv[i]};
            if (option == "--spirv-val") validator = argv[++i];
            else if (option == "--output-dir") output = argv[++i];
            else Require(false, "Unknown option");
        }
        Require(!validator.empty() && !output.empty(), "Require validator and evidence output");
        std::filesystem::create_directories(output);
        const auto path = std::filesystem::temp_directory_path() /
            ("lumen-resource-variant-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("resource-variant.log"); UserSettings.Load();
        EmulatorSettings.SetPipelineCacheEnabled(false);
        EmulatorSettings.SetPipelineCacheArchived(false);
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::warn);
        bool passed{};
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen resource permutation contract", "resource-variant");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            AmdGpu::Liverpool liverpool;
            ModuleObserver observer{validator, output};
            std::exception_ptr failure;
            liverpool.SendCommand<true>([&] {
                try { passed = Probe(instance, scheduler, liverpool, observer); }
                catch (...) { failure = std::current_exception(); }
            });
            if (failure) std::rethrow_exception(failure);
            std::fprintf(stderr, "RESOURCE_VARIANT_SUMMARY modules_validated=%zu dispatches=0 result=%s\n",
                         observer.records.size(), passed ? "PASS" : "RED");
        }
        Common::Log::Shutdown(); UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        return passed ? 0 : 1;
    } catch (const std::exception& error) {
        Storage::DataBase::Instance().Close();
        std::fprintf(stderr, "Resource permutation contract FAIL: %s\n", error.what());
        return 1;
    }
}
