// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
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
        info.title = "Lumen shader program identity contract";
        info.sdk_ver = Common::ElfInfo::FW_900;
        info.initialized = true;
    }
};
} // namespace Core

namespace {
constexpr u64 CodeHash = 0xa19f28c34d5607e8ULL;
// One actual GCN program is valid in both roles: s_mov_b32 vcc_hi, 0;
// s_endpgm. Its bytecode/hash stay identical throughout the regression.
constexpr std::array<u32, 3> Code{0xbeeb03ff, 0, 0xbf810000};
constexpr std::array<u32, 16> UserData{};
constexpr std::array<u32, 4> WriteMarker{0x7149c8e2, 0x5ab136d0, 0x0f3268ad, 0xe89bc451};
struct Role {
    Shader::Stage stage;
    Shader::LogicalStage logical;
    spv::ExecutionModel model;
};
constexpr std::array Roles{
    Role{Shader::Stage::Fragment, Shader::LogicalStage::Fragment, spv::ExecutionModel::Fragment},
    Role{Shader::Stage::Compute, Shader::LogicalStage::Compute, spv::ExecutionModel::GLCompute}};

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

Shader::ShaderParams Parameters() {
    return {.user_data = UserData, .code = Code, .hash = CodeHash};
}

Vulkan::PipelineCache::Result Query(Vulkan::PipelineCache& cache, const Role& role) {
    Shader::Backend::Bindings bindings{};
    return cache.GetProgram(role.stage, role.logical, Parameters(), bindings);
}

void CheckReturnedRole(const Vulkan::PipelineCache::Result& result, const Role& role,
                         u64 expected_hash = CodeHash) {
    const auto* info = std::get<0>(result);
    Require(info && info->pgm_hash == expected_hash && info->stage == role.stage &&
                info->l_stage == role.logical,
            "Same-code lookup returned Shader::Info owned by another physical/logical role");
    Require(bool(std::get<1>(result)), "Same-code lookup returned no production shader module");
}

void CheckOwners(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                  AmdGpu::Liverpool& liverpool) {
    Vulkan::PipelineCache cache(instance, scheduler, &liverpool);
    std::array<Vulkan::PipelineCache::Result, Roles.size()> first;
    for (u32 index = 0; index < Roles.size(); ++index) {
        first[index] = Query(cache, Roles[index]);
        CheckReturnedRole(first[index], Roles[index]);
    }
    Require(std::get<0>(first[0]) != std::get<0>(first[1]),
            "One Program::Info is shared by distinct shader roles");
    Require(std::get<1>(first[0]) != std::get<1>(first[1]) &&
                std::get<3>(first[0]) != std::get<3>(first[1]),
            "Same-code shader roles collide in module/permutation identity");
    for (u32 round = 0; round < 6; ++round) {
        for (u32 index = 0; index < Roles.size(); ++index) {
            const auto result = Query(cache, Roles[index]);
            CheckReturnedRole(result, Roles[index]);
            Require(std::get<0>(result) == std::get<0>(first[index]) &&
                        std::get<1>(result) == std::get<1>(first[index]) &&
                        std::get<3>(result) == std::get<3>(first[index]),
                    "Alternating same-code roles lost stable cached ownership/module reuse");
        }
    }
    std::fprintf(stderr, "SHADER_PROGRAM_IDENTITY_OWNERS PASS same_binary=1 roles=2 "
        "alternating_rounds=6 owner_info=distinct modules=distinct permutations=distinct\n");
}

spv::ExecutionModel EntryPoint(std::span<const u32> words) {
    Require(words.size() >= 5 && words[0] == 0x07230203,
            "Stored production shader is not SPIR-V");
    std::optional<spv::ExecutionModel> model;
    for (std::size_t cursor = 5; cursor < words.size();) {
        const auto count = words[cursor] >> 16;
        Require(count != 0 && cursor + count <= words.size(), "Stored SPIR-V is truncated");
        if (static_cast<spv::Op>(words[cursor] & 0xffff) == spv::Op::OpEntryPoint) {
            Require(count >= 4 && !model, "Unexpected production shader entry points");
            model = static_cast<spv::ExecutionModel>(words[cursor + 1]);
        }
        cursor += count;
    }
    Require(model.has_value(), "Stored shader lost its entry point");
    return *model;
}

void WaitForWrites(const std::filesystem::path& directory) {
    auto& database = Storage::DataBase::Instance();
    static u32 sequence{};
    auto expected_marker = WriteMarker;
    expected_marker[0] ^= ++sequence;
    Require(database.Save(Storage::BlobType::ShaderProfile, "identity-storage-complete",
                          std::vector<u32>(expected_marker.begin(), expected_marker.end())),
            "Cannot enqueue the shader-storage completion marker");
    // The real database serializes its write queue. A complete marker queued
    // last proves both roles' preceding binary and metadata writes completed.
    const auto marker = directory / "identity-storage-complete.bin";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        std::ifstream file(marker, std::ios::binary);
        std::array<u32, WriteMarker.size()> actual{};
        file.read(reinterpret_cast<char*>(actual.data()), sizeof(actual));
        if (file && actual == expected_marker) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    Require(false, "Timed out waiting for production shader-storage writes");
}

struct StoredMeta {
    std::vector<u8> bytes;
    u64 permutation_hash{};
    Shader::Stage stage{};
    Shader::LogicalStage logical{};
    size_t permutation{};
    u32 fragment_mask{};
    u32 transient_load_mask{};
    u32 vertex_mask{};
    u32 transient_vertex_mask{};
};

std::vector<StoredMeta> ReadMetadata(u64 expected_hash = CodeHash) {
    std::vector<StoredMeta> saved;
    Storage::DataBase::Instance().ForEachBlob(Storage::BlobType::ShaderMeta,
        [&](std::vector<u8>&& bytes) {
            StoredMeta result{.bytes = bytes};
            Serialization::Archive archive{std::move(bytes)};
            Serialization::Reader reader{archive};
            u32 metadata_version{}, binary_version{};
            size_t permutation{};
            reader.Read(metadata_version);
            reader.Read(binary_version);
            reader.Read(result.permutation_hash);
            reader.Read(permutation);
            Shader::StageSpecialization specialization{};
            Shader::Info info{};
            Require(specialization.Deserialize(archive) && info.Deserialize(archive),
                    "Production shader metadata cannot roundtrip");
            if (info.pgm_hash != expected_hash) return;
            result.permutation = permutation;
            result.fragment_mask = specialization.fragment_input_mask;
            result.transient_load_mask = info.FragmentInputMask();
            result.vertex_mask = specialization.vertex_input_mask;
            result.transient_vertex_mask = info.VertexInputMask();
            Require(specialization.runtime_info.stage == info.stage,
                    "Stored specialization and owner disagree on physical stage");
            result.stage = info.stage;
            result.logical = info.l_stage;
            saved.push_back(std::move(result));
        });
    return saved;
}


void CheckInfoResourceOwnership() {
    struct Shape { u32 images; u32 samplers; };
    const std::array shapes{Shape{0, 0}, Shape{1, 1},
        Shape{Shader::NUM_IMAGES + 3, Shader::NUM_SAMPLERS + 3}, Shape{1, 1}, Shape{0, 0}};
    Shader::Info receiver{};
    for (u32 round = 0; round < shapes.size(); ++round) {
        const auto shape = shapes[round];
        const u32 tag = 0x2a400000u + round * 0x100;
        std::vector<u8> bytes;
        {
            Shader::Info producer{};
            producer.stage = Shader::Stage::Fragment;
            producer.l_stage = Shader::LogicalStage::Fragment;
            producer.pgm_hash = CodeHash + round;
            producer.ud_mask.mask = tag + 1;
            producer.fetch_shader_sgpr_base = 8 + round;
            producer.tess_consts_dword_offset = 24 + round;
            producer.tess_consts_ptr_base = Shader::IR::ScalarReg::S4;
            producer.mrt_mask = 0x3c;
            producer.has_fetch_shader = true;
            producer.has_bitwise_xor = true;
            producer.uses_dma = true;
            if (shape.images) {
                producer.buffers.emplace_back(Shader::BufferResource{
                    .used_types = Shader::IR::Type::U32, .is_written = true});
                producer.buffers.back().sharp_fetch.immediates[0] = tag + 2;
                producer.fmasks.emplace_back(Shader::FMaskResource{.sharp_idx = 7});
            }
            for (u32 index = 0; index < shape.images; ++index) {
                auto& image = producer.images.emplace_back();
                image.sharp_fetch.immediates[0] = tag + index;
                image.constant_mip_index = index % 16;
                image.table_count = index % 8;
                image.is_written = (index & 1) != 0;
            }
            for (u32 index = 0; index < shape.samplers; ++index) {
                auto& sampler = producer.samplers.emplace_back();
                sampler.sharp_fetch.immediates[0] = tag + 0x80 + index;
                sampler.post_op_tsharp_dw3_off = index + 1;
                sampler.is_compare = (index & 1) != 0;
            }
            producer.flattened_ud_buf.assign(16, tag + 3);
            producer.flattened_ud_ignored_source_indices = {2, 5};
            Serialization::Archive output;
            producer.Serialize(output);
            bytes = output.TakeOff();
        } // Destroy inline/heap storage before the consumer sees these bytes.
        Serialization::Archive input{std::move(bytes)};
        Require(receiver.Deserialize(input), "Resource metadata cannot deserialize");
        Require(receiver.images.size() == shape.images && receiver.samplers.size() == shape.samplers &&
                    receiver.buffers.size() == (shape.images ? 1u : 0u) &&
                    receiver.fmasks.size() == (shape.images ? 1u : 0u),
                "Reused metadata receiver appended resource lists or lost their counts");
        Require(receiver.stage == Shader::Stage::Fragment &&
                    receiver.l_stage == Shader::LogicalStage::Fragment &&
                    receiver.pgm_hash == CodeHash + round && receiver.ud_mask.mask == tag + 1 &&
                    receiver.fetch_shader_sgpr_base == 8 + round &&
                    receiver.tess_consts_dword_offset == 24 + round &&
                    receiver.tess_consts_ptr_base == Shader::IR::ScalarReg::S4 &&
                    receiver.mrt_mask == 0x3c && receiver.has_fetch_shader &&
                    receiver.has_bitwise_xor && receiver.uses_dma,
                "Fieldwise resource metadata lost an InfoPersistent scalar");
        if (shape.images) {
            Require(receiver.buffers[0].sharp_fetch.immediates[0] == tag + 2 &&
                        receiver.buffers[0].is_written && receiver.fmasks[0].sharp_idx == 7,
                    "Static resource metadata changed during ownership roundtrip");
        }
        for (u32 index = 0; index < shape.images; ++index) {
            const auto& image = receiver.images[index];
            Require(image.sharp_fetch.immediates[0] == tag + index &&
                        image.constant_mip_index == index % 16 && image.table_count == index % 8 &&
                        image.is_written == ((index & 1) != 0),
                    "Inline/heap image descriptors changed after producer destruction");
        }
        for (u32 index = 0; index < shape.samplers; ++index) {
            const auto& sampler = receiver.samplers[index];
            Require(sampler.sharp_fetch.immediates[0] == tag + 0x80 + index &&
                        sampler.post_op_tsharp_dw3_off == index + 1 &&
                        sampler.is_compare == ((index & 1) != 0),
                    "Inline/heap sampler descriptors changed after producer destruction");
        }
        Require(receiver.flattened_ud_buf == std::vector<u32>(16, tag + 3) &&
                    receiver.flattened_ud_ignored_source_indices == std::vector<u16>{2, 5},
                "Reused receiver appended persisted flattened user-data vectors");
    } // The receiver frees only its own valid storage when this scope ends.
    std::fprintf(stderr, "SHADER_INFO_RESOURCE_OWNERSHIP PASS cases=5 empty_inline_heap=1 "
        "producer_destroyed_before_load=1 receiver_reused=1 all_scalars=preserved resources=preserved\n");
}

void CheckStorage(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                   AmdGpu::Liverpool& liverpool) {
    CheckInfoResourceOwnership();
    auto& database = Storage::DataBase::Instance();
    database.Open();
    database.FinishPreload();
    std::array<u64, Roles.size()> permutation_hashes{};
    for (u32 index = 0; index < Roles.size(); ++index) {
        // Separate real caches deliberately assign permutation index zero to
        // both roles. Sharing one list would hide a disk-name collision by
        // assigning an unrelated index to the second role.
        Vulkan::PipelineCache cache(instance, scheduler, &liverpool);
        const auto result = Query(cache, Roles[index]);
        CheckReturnedRole(result, Roles[index]);
        permutation_hashes[index] = std::get<3>(result);
    }
    const auto directory = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / "CUSA00000";
    WaitForWrites(directory);
    database.Close();
    database.Open();
    std::set<spv::ExecutionModel> models;
    u32 binaries{};
    database.ForEachBlob(Storage::BlobType::ShaderBinary, [&](std::vector<u8>&& bytes) {
        Require(bytes.size() % sizeof(u32) == 0, "Stored SPIR-V has a partial word");
        std::vector<u32> words(bytes.size() / sizeof(u32));
        std::memcpy(words.data(), bytes.data(), bytes.size());
        models.insert(EntryPoint(words));
        ++binaries;
    });
    Require(binaries == Roles.size() && models.size() == Roles.size() &&
                models.contains(Roles[0].model) && models.contains(Roles[1].model),
            "Persisting same-code roles overwrote a production SPIR-V binary");
    Require(permutation_hashes[0] != permutation_hashes[1],
            "Independent shader roles collided in persisted permutation/meta identity");
    const auto metadata = ReadMetadata();
    Require(metadata.size() == Roles.size(), "Persisting same-code roles overwrote shader metadata");
    std::set<std::pair<Shader::Stage, Shader::LogicalStage>> stored_roles;
    for (const auto& saved : metadata) {
        Require(saved.permutation == 0,
                "Independent role caches did not each persist their initial permutation");
        bool expected_role = false;
        for (u32 index = 0; index < Roles.size(); ++index) {
            if (saved.stage == Roles[index].stage && saved.logical == Roles[index].logical) {
                Require(saved.permutation_hash == permutation_hashes[index],
                        "Stored role metadata has another role's permutation identity");
                expected_role = true;
            }
        }
        Require(expected_role && stored_roles.emplace(saved.stage, saved.logical).second,
                "Stored shader metadata changed or duplicated a physical/logical role");
    }
    {
        Vulkan::PipelineCache restored(instance, scheduler, &liverpool);
        for (const auto& saved : metadata) {
            auto bytes = saved.bytes;
            Serialization::Archive archive{std::move(bytes)};
            Require(restored.LoadPipelineStage(archive, static_cast<u32>(saved.logical)),
                    "Production cache cannot reload a persisted role");
        }
        std::array<const Shader::Info*, Roles.size()> owners{};
        for (u32 index = 0; index < Roles.size(); ++index) {
            const auto result = Query(restored, Roles[index]);
            CheckReturnedRole(result, Roles[index]);
            Require(std::get<3>(result) == permutation_hashes[index],
                    "Reloaded role did not select its original stored permutation");
            owners[index] = std::get<0>(result);
        }
        Require(owners[0] != owners[1], "Reload merged distinct shader-role owners");
    }
    database.Close();
    std::fprintf(stderr, "SHADER_PROGRAM_IDENTITY_STORAGE PASS independent_caches=2 "
        "same_binary=1 same_permutation_index=0 binaries=2 entry_models=fragment,compute "
        "metadata=2 close_reopen=1 actual_stage_reload=1\n");
}

void CheckFragmentMaskMetadata() {
    Shader::Info info{};
    info.stage = Shader::Stage::Fragment;
    info.l_stage = Shader::LogicalStage::Fragment;
    info.loads.Set(Shader::IR::Attribute::Param0);
    info.loads.Set(Shader::IR::Attribute::Param31);
    info.loads.Set(Shader::IR::Attribute::Position0);
    Require(info.FragmentInputMask() == 0x80000001u,
            "Fragment input mask lost slot31 or included a non-parameter attribute");
    Shader::Profile profile{};
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(Shader::Stage::Fragment);
    Shader::StageSpecialization original(info, runtime, profile, {});
    Require(original.fragment_input_mask == 0x80000001u,
            "Specialization did not capture actual fragment IR load slots");
    auto probe = original;
    probe.fragment_input_mask = 0;
    Require(original == probe && probe == original,
            "Derived fragment mask became an input to specialization lookup equality");
    Serialization::Archive archive;
    original.Serialize(archive);
    auto bytes = archive.TakeOff();
    Serialization::Archive input{std::move(bytes)};
    Shader::Info fresh_info{};
    fresh_info.stage = Shader::Stage::Fragment;
    fresh_info.l_stage = Shader::LogicalStage::Fragment;
    Shader::StageSpecialization restored{};
    restored.info = &fresh_info;
    Require(restored.Deserialize(input) && restored.fragment_input_mask == 0x80000001u &&
                fresh_info.FragmentInputMask() == 0,
            "Persisted derived fragment mask depends on absent transient Info.loads");
}

void CheckFragmentMaskPermutations(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                                    AmdGpu::Liverpool& liverpool) {
    CheckFragmentMaskMetadata();
    constexpr u64 MaskHash = 0x26b9c7a814e350dfULL;
    // VINTRP P1/P2 feed a live MRTZ depth export. Default interpolation lowers
    // to a constant; ordinary interpolation retains a real Param0 load. MRTZ
    // avoids depending on a graphics pipeline's color-export format key.
    constexpr std::array<u32, 7> mask_code{
        0xbeeb03ff, 0, 0xc8000000, 0xc8010001, 0xf8001881, 0, 0xbf810000};
    const Shader::ShaderParams params{.user_data = UserData, .code = mask_code, .hash = MaskHash};
    auto& regs = liverpool.regs;
    regs.num_interp = 1;
    regs.ps_input_ena.persp_center_ena = 1;
    regs.ps_input_addr.persp_center_ena = 1;
    regs.ps_inputs[0].input_offset = 5;
    regs.ps_inputs[0].flat_shade = 0;
    regs.ps_inputs[0].default_value = 1;
    regs.depth_shader_control.z_export_enable = 1;
    regs.z_export_format = AmdGpu::ShaderExportFormat::R_32;
    auto& database = Storage::DataBase::Instance();
    database.Open();
    database.FinishPreload();
    const auto query = [&](Vulkan::PipelineCache& cache, bool use_default) {
        regs.ps_inputs[0].use_default = use_default;
        Shader::Backend::Bindings bindings{};
        auto result = cache.GetProgram(Shader::Stage::Fragment, Shader::LogicalStage::Fragment,
                                        params, bindings);
        CheckReturnedRole(result, Roles[0], MaskHash);
        Require(std::get<0>(result)->active_fragment_input_mask == (use_default ? 0u : 1u),
                "Selected fragment permutation published a stale default/nondefault load mask");
        return result;
    };
    std::array<u64, 2> hashes{};
    {
        Vulkan::PipelineCache cache(instance, scheduler, &liverpool);
#if defined(LUMEN_GEN4_NATIVE_METAL)
        // V_INTERP_MOV_F32 P0 followed by a live MRTZ depth export. The
        // Metal backend must accept the module even when center barycentrics
        // are enabled and PerVertexKHR is unavailable.
        constexpr std::array<u32, 6> p0_code{
            0xbeeb03ff, 0, 0xc8020002, 0xf8001881, 0, 0xbf810000};
        const Shader::ShaderParams p0_params{
            .user_data = UserData, .code = p0_code, .hash = 0x8bf1463dd42a075cULL};
        Shader::Backend::Bindings p0_bindings{};
        regs.ps_inputs[0].flat_shade = 1;
        const auto p0 = cache.GetProgram(Shader::Stage::Fragment, Shader::LogicalStage::Fragment,
                                         p0_params, p0_bindings);
        Require(std::get<1>(p0) && std::get<0>(p0)->fs_interpolation[0].primary == Shader::Qualifier::Flat,
                "P0 must compile to a flat Metal fragment input");
        regs.ps_inputs[0].flat_shade = 0;
#endif
        const auto default_result = query(cache, true);
        const auto input_result = query(cache, false);
        Require(std::get<0>(default_result) != std::get<0>(input_result) &&
                    std::get<1>(default_result) != std::get<1>(input_result),
                "Fragment permutations did not retain independent compiled metadata");
        hashes = {std::get<3>(default_result), std::get<3>(input_result)};
        Require(hashes[0] != hashes[1], "Default and real-input permutations share an identity");
        for (u32 round = 0; round < 4; ++round) {
            const auto default_hit = query(cache, true);
            const auto input_hit = query(cache, false);
            Require(std::get<1>(default_hit) == std::get<1>(default_result) &&
                        std::get<1>(input_hit) == std::get<1>(input_result) &&
                        std::get<3>(default_hit) == hashes[0] && std::get<3>(input_hit) == hashes[1],
                    "Default/nondefault cache hits recompiled or selected another permutation");
        }
    }
    const auto directory = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / "CUSA00000";
    WaitForWrites(directory);
    database.Close();
    database.Open();
    const auto saved = ReadMetadata(MaskHash);
    Require(saved.size() == 2, "Default/nondefault fragment permutations did not both persist");
    std::set<u32> masks;
    for (const auto& metadata : saved) {
        Require(metadata.stage == Shader::Stage::Fragment &&
                    metadata.logical == Shader::LogicalStage::Fragment &&
                    metadata.transient_load_mask == 0,
                "Reloaded fragment metadata unexpectedly retained transient IR usage");
        masks.insert(metadata.fragment_mask);
    }
    Require(masks == std::set<u32>{0, 1}, "Metadata lost the nonzero derived fragment mask");
    {
        Vulkan::PipelineCache restored(instance, scheduler, &liverpool);
        for (const auto& metadata : saved) {
            auto bytes = metadata.bytes;
            Serialization::Archive archive{std::move(bytes)};
            Require(restored.LoadPipelineStage(archive, u32(Shader::LogicalStage::Fragment)),
                    "Cannot load the actual stored default/nondefault fragment stage");
        }
        for (u32 round = 0; round < 4; ++round) {
            const auto default_hit = query(restored, true);
            const auto input_hit = query(restored, false);
            Require(std::get<0>(default_hit)->FragmentInputMask() == 0 &&
                        std::get<0>(input_hit)->FragmentInputMask() == 0,
                    "Warm permutation check is not exercising absent transient Info.loads");
            Require(std::get<3>(default_hit) == hashes[0] && std::get<3>(input_hit) == hashes[1],
                    "Warm fragment lookup recompiled instead of selecting persisted permutations");
        }
    }
    database.Close();
    std::fprintf(stderr, "SHADER_FRAGMENT_MASK_PERMUTATIONS PASS actual_gcn_interp_depth_export=1 "
        "default_nondefault_masks=0,1 cold_hit_rounds=4 warm_hit_rounds=4 "
        "serialized_nonzero_mask=1 transient_loads_after_reload=0 bit31=1 equality_excludes_derived=1\n");
}

void CheckVertexMaskPermutations(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                                 AmdGpu::Liverpool& liverpool) {
    constexpr u64 MaskHash = 0x564552544d41534bULL;
    constexpr std::array<u32, 8> code{
        0xbeeb03ff, 0, 0xbe802104, 0xf80000cf, 0x07060504,
        0xf800020f, 0x0f0e0d0c, 0xbf810000};
    // Same main GCN and same resource descriptors, two actual fetch programs:
    // swapping the destination VGPRs changes which semantic supplies live v12.
    constexpr std::array<u32, 10> fetch_a{
        0xc0840300, 0xe00c2000, 0x80020400,
        0xc0840304, 0xe00c2000, 0x80020800,
        0xc0840308, 0xe00c2000, 0x80020c00, 0xbe802000};
    auto fetch_b = fetch_a;
    std::swap(fetch_b[5], fetch_b[8]);
    std::array<AmdGpu::Buffer, 3> descriptors{};
    for (auto& descriptor : descriptors) {
        descriptor.base_address = 0x1000; // Modules are compiled; no draw accesses backing data.
        descriptor.stride = 16;
        descriptor.num_records = 16;
        descriptor.data_format = u32(AmdGpu::DataFormat::Format32_32_32_32);
        descriptor.num_format = u32(AmdGpu::NumberFormat::Float);
        descriptor.dst_sel_x = 4;
        descriptor.dst_sel_y = 5;
        descriptor.dst_sel_z = 6;
        descriptor.dst_sel_w = 7;
    }
    std::array<u32, 16> user_data{};
    const auto* descriptor_pointer = descriptors.data();
    std::memcpy(user_data.data() + 2, &descriptor_pointer, sizeof(descriptor_pointer));
    const Shader::ShaderParams params{.user_data = user_data, .code = code, .hash = MaskHash};
    liverpool.regs.vs_program.settings.num_user_regs = 6;
    liverpool.regs.vs_program.settings.num_vgprs = 3;
    liverpool.regs.primitive_type = AmdGpu::PrimitiveType::TriangleList;
    auto& database = Storage::DataBase::Instance();
    database.Open();
    database.FinishPreload();
    const auto query = [&](Vulkan::PipelineCache& cache, bool swapped) {
        const auto* fetch_pointer = swapped ? fetch_b.data() : fetch_a.data();
        std::memcpy(user_data.data() + 4, &fetch_pointer, sizeof(fetch_pointer));
        Shader::Backend::Bindings bindings{};
        auto result = cache.GetProgram(Shader::Stage::Vertex, Shader::LogicalStage::Vertex,
                                       params, bindings);
        const auto* info = std::get<0>(result);
        Require(info && info->stage == Shader::Stage::Vertex &&
                    info->l_stage == Shader::LogicalStage::Vertex && info->pgm_hash == MaskHash,
                "Vertex fetch permutation returned the wrong program owner");
        Require(info->active_vertex_input_mask == (swapped ? 3u : 5u),
                "Selected vertex permutation published stale owner/other-permutation usage");
        Require(bool(std::get<1>(result)), "Vertex permutation returned no compiled module");
        return result;
    };
    std::array<u64, 2> hashes{};
    {
        Vulkan::PipelineCache cache(instance, scheduler, &liverpool);
        const auto first = query(cache, false);
        const auto second = query(cache, true);
        Require(std::get<0>(first) != std::get<0>(second) &&
                    std::get<1>(first) != std::get<1>(second),
                "Fetch variants did not retain separate module metadata owners");
        Require(std::get<0>(first)->VertexInputMask() == 5 &&
                    std::get<0>(second)->VertexInputMask() == 3,
                "Vertex variants did not retain their own translated input analysis");
        hashes = {std::get<3>(first), std::get<3>(second)};
        Require(hashes[0] != hashes[1], "Vertex fetch variants share a permutation identity");
        for (u32 round = 0; round < 4; ++round) {
            const auto first_hit = query(cache, false);
            const auto second_hit = query(cache, true);
            Require(std::get<1>(first_hit) == std::get<1>(first) &&
                        std::get<1>(second_hit) == std::get<1>(second),
                    "Vertex fetch hit recompiled or returned the other module");
        }
    }
    WaitForWrites(Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / "CUSA00000");
    database.Close();
    database.Open();
    const auto saved = ReadMetadata(MaskHash);
    Require(saved.size() == 2, "Both vertex fetch variants were not persisted");
    std::set<u32> masks;
    for (const auto& metadata : saved) {
        Require(metadata.stage == Shader::Stage::Vertex &&
                    metadata.logical == Shader::LogicalStage::Vertex &&
                    metadata.transient_vertex_mask == 0,
                "Warm vertex metadata unexpectedly depends on transient IR analysis");
        masks.insert(metadata.vertex_mask);
    }
    Require(masks == std::set<u32>{3, 5}, "Persisted metadata lost selected vertex masks");
    {
        Vulkan::PipelineCache restored(instance, scheduler, &liverpool);
        for (const auto& metadata : saved) {
            auto bytes = metadata.bytes;
            Serialization::Archive archive{std::move(bytes)};
            Require(restored.LoadPipelineStage(archive, u32(Shader::LogicalStage::Vertex)),
                    "Production cache cannot reload the stored vertex stage");
        }
        for (u32 round = 0; round < 4; ++round) {
            const auto first_hit = query(restored, false);
            const auto second_hit = query(restored, true);
            Require(std::get<0>(first_hit)->VertexInputMask() == 0 &&
                        std::get<0>(second_hit)->VertexInputMask() == 0,
                    "Warm vertex check retained transient loads");
            Require(std::get<3>(first_hit) == hashes[0] &&
                        std::get<3>(second_hit) == hashes[1],
                    "Warm vertex lookup recompiled instead of selecting persisted variants");
        }
    }
    database.Close();
    std::fprintf(stderr, "SHADER_VERTEX_MASK_PERMUTATIONS PASS actual_gcn_fetch=1 "
        "selected_masks=5,3 independent_analysis_masks=5,3 cold_hit_rounds=4 warm_hit_rounds=4 "
        "serialized_masks=5,3 transient_loads_after_reload=0 draws=0\n");
}

} // namespace

int main(int argc, char** argv) {
    try {
        const std::string_view option = argc == 2 ? argv[1] : "";
        Require(argc <= 2 && (option.empty() || option == "--owners-only" ||
                              option == "--storage-only" || option == "--fragment-masks-only" ||
                              option == "--vertex-masks-only" ||
                              option == "--resource-metadata-only"),
                "Unknown shader identity test option");
        if (option == "--resource-metadata-only") {
            CheckInfoResourceOwnership();
            return 0;
        }
        const auto path = std::filesystem::temp_directory_path() /
                          ("lumen-shader-identity-contract-" + std::to_string(getpid()));
        Common::FS::InitializeUserPaths(path);
        EmulatorState::SetInstance(std::make_shared<EmulatorState>());
        EmulatorSettingsImpl::SetInstance(std::make_shared<EmulatorSettingsImpl>());
        Core::PthreadWaitContractTest::InitializeBootMetadata();
        Common::Log::Setup("shader-identity-contract.log");
        UserSettings.Load();
        EmulatorSettings.SetPipelineCacheEnabled(false);
        EmulatorSettings.SetPipelineCacheArchived(false);
        for (auto& [name, logger] : Common::Log::ALL_LOGGERS) logger->set_level(spdlog::level::info);
        {
            Input::GameControllers controllers;
            Frontend::WindowSDL window(320, 240, &controllers, "Lumen shader identity contract",
                                       "shader-identity-contract");
            Vulkan::Instance instance(window, -1, false, false);
            Vulkan::Scheduler scheduler(instance);
            AmdGpu::Liverpool liverpool;
            std::exception_ptr failure;
            liverpool.SendCommand<true>([&] {
                try {
                    auto& compute = liverpool.GetCsRegs();
                    compute.num_thread_x.full = compute.num_thread_y.full =
                        compute.num_thread_z.full = 1;
                    if (option.empty() || option == "--owners-only")
                        CheckOwners(instance, scheduler, liverpool);
                    if (option.empty() || option == "--storage-only")
                        CheckStorage(instance, scheduler, liverpool);
                    if (option.empty() || option == "--fragment-masks-only")
                        CheckFragmentMaskPermutations(instance, scheduler, liverpool);
                    if (option.empty() || option == "--vertex-masks-only")
                        CheckVertexMaskPermutations(instance, scheduler, liverpool);
                } catch (...) {
                    const auto error = std::current_exception();
                    scheduler.Finish();
                    Storage::DataBase::Instance().Close();
                    failure = error;
                }
            });
            if (failure) std::rethrow_exception(failure);
        }
        Common::Log::Shutdown();
        UserSettingsImpl::SetInstance(nullptr);
        std::filesystem::remove_all(path);
        std::puts("Production shader program role identity contract PASS");
        return 0;
    } catch (const std::exception& error) {
        Storage::DataBase::Instance().Close();
        std::fprintf(stderr, "Shader program role identity contract FAIL: %s\n", error.what());
        return 1;
    }
}
