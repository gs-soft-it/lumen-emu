// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include "common/serdes.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/specialization.h"

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void CheckFetchCodePublication() {
    // The 64-bit BUFFER_LOAD straddles two guest pages. Publishing its second
    // word can update the first page after the decoder has already peeked there.
    constexpr auto words_per_page = Shader::Info::GuestSourcePageSize / sizeof(u32);
    alignas(Shader::Info::GuestSourcePageSize) std::array<u32, 2 * words_per_page> storage{};
    u32* code = storage.data() + words_per_page - 2;
    std::array<u32, 16> user_data{};
    std::memcpy(user_data.data(), &code, sizeof(code));
    Shader::Info info{};
    info.user_data = user_data;
    info.has_fetch_shader = true;
    const VAddr first = reinterpret_cast<VAddr>(storage.data());
    const VAddr second = first + Shader::Info::GuestSourcePageSize;
    bool permit_second = true;
    bool shorten_on_second = false;
    unsigned continuations = 0;
    const Shader::Info::GuestSourceReader publish = [&](VAddr page, u64 bytes) {
        Require(bytes == Shader::Info::GuestSourcePageSize, "Unexpected fetch publication span");
        if (page == first) return true;
        if (page != second) return false;
        ++continuations;
        if (shorten_on_second) {
            code[1] = 0xbe802000; // New return replaces the already observed load opcode.
            shorten_on_second = false;
        }
        return permit_second;
    };
    const auto parse = [&] {
        info.BeginGuestSourceReads(publish);
        return Shader::Gcn::ParseFetchShader(info).value();
    };
    const std::array<u32, 4> fetch{0xc0840300, 0xe00c2000, 0x80020400, 0xbe802000};
    std::ranges::copy(fetch, code);
    shorten_on_second = true;
    auto result = parse();
    Require(result.size == sizeof(fetch) && result.attributes.size() == 1,
            "Later publication changed bytes the fetch decoder had already consumed");
    permit_second = false;
    continuations = 0;
    result = parse();
    Require(result.size == 8 && result.attributes.empty() && continuations == 0,
            "Shorter fetch in a remapped page touched an obsolete continuation");
    result = parse();
    Require(result.size == 8 && continuations == 0, "Short fetch reread an inaccessible page");

    // Reuse the same guest address with a longer mapping and different operands.
    std::ranges::copy(fetch, code);
    bool rejected = false;
    try { (void)parse(); } catch (const std::runtime_error&) { rejected = true; }
    Require(rejected && continuations == 1, "Missing fetch continuation was accepted");
    permit_second = true;
    code[2] = 0x80020800;
    result = parse();
    Require(result.attributes.size() == 1 && result.attributes[0].dest_vgpr == 8,
            "Remapped continuation returned stale fetch operands");
    code[1] |= 12;
    result = parse();
    Require(result.attributes[0].inst_offset == 12, "Same-address mutation returned stale offset");
    code[2] = 0x80020c00;
    result = parse();
    Require(result.attributes[0].dest_vgpr == 12, "Mutation on the second page was missed");

    // Routines beyond the memoization budget must still be fully decoded.
    code = storage.data();
    std::memcpy(user_data.data(), &code, sizeof(code));
    std::fill_n(code, 300, 0xbf800000u); // S_NOP
    std::ranges::copy(fetch, code + 300);
    result = parse();
    Require(result.attributes.size() == 1 && result.size == 304 * sizeof(u32),
            "Oversized fetch routine was truncated");
    code[302] = 0x80021000;
    Require(parse().attributes[0].dest_vgpr == 16, "Tail of oversized fetch remained stale");
}

struct Case {
    const char* name;
    Shader::Stage stage;
    bool export_middle;
    bool zero_middle;
    bool blue_middle{};
};
constexpr std::array Cases{
    Case{"vertex-dead-middle", Shader::Stage::Vertex, false, false},
    Case{"vertex-all-live", Shader::Stage::Vertex, true, false},
    Case{"vertex-default-middle", Shader::Stage::Vertex, true, true},
    Case{"vertex-blue-middle", Shader::Stage::Vertex, true, true, true},
    Case{"export-dead-middle", Shader::Stage::Export, false, false},
    Case{"local-dead-middle", Shader::Stage::Local, false, false},
};

u32 DeclaredInputMask(std::span<const u32> words) {
    std::set<u32> inputs;
    std::vector<std::pair<u32, u32>> locations;
    for (size_t offset = 5; offset < words.size();) {
        const auto* w = words.data() + offset;
        const u32 count = w[0] >> 16;
        Require(count && offset + count <= words.size(), "Malformed emitted SPIR-V");
        const auto op = static_cast<spv::Op>(w[0] & 0xffff);
        if (op == spv::Op::OpVariable && count >= 4 &&
            w[3] == static_cast<u32>(spv::StorageClass::Input)) {
            inputs.insert(w[2]);
        }
        if (op == spv::Op::OpDecorate && count == 4 &&
            w[2] == static_cast<u32>(spv::Decoration::Location)) {
            locations.emplace_back(w[1], w[3]);
        }
        offset += count;
    }
    u32 mask{};
    for (const auto [id, location] : locations) {
        if (inputs.contains(id)) {
            Require(location < 32, "Unexpected vertex location");
            mask |= 1u << location;
        }
    }
    return mask;
}

bool Check(const Case& test, const std::filesystem::path& output) {
    // Actual GCN fetch: three S_LOAD_DWORDX4 descriptor loads, each followed by
    // BUFFER_LOAD_FORMAT_XYZW into v4, v8, and v12. Only v4/v12 are exported
    // unless export_middle is set. The middle backing address is never accessed.
    constexpr std::array<u32, 10> fetch{
        0xc0840300, 0xe00c2000, 0x80020400,
        0xc0840304, 0xe00c2000, 0x80020800,
        0xc0840308, 0xe00c2000, 0x80020c00, 0xbe802000};
    std::vector<u32> code{0xbeeb03ff, 0, 0xbe802104,
                          0xf80000cf, 0x07060504, // EXP POS0 v4..v7
                          0xf800020f, 0x0f0e0d0c}; // EXP PARAM0 v12..v15
    if (test.export_middle) {
        code.push_back(0xf800021f); // EXP PARAM1 v8..v11
        code.push_back(0x0b0a0908);
    }
    code.push_back(0xbf810000);

    std::array<AmdGpu::Buffer, 3> descriptors{};
    for (auto& descriptor : descriptors) {
        descriptor.base_address = 0x1000;
        descriptor.stride = 16;
        descriptor.num_records = 16;
        descriptor.data_format = static_cast<u32>(AmdGpu::DataFormat::Format32_32_32_32);
        descriptor.num_format = static_cast<u32>(AmdGpu::NumberFormat::Float);
        descriptor.dst_sel_x = 4;
        descriptor.dst_sel_y = 5;
        descriptor.dst_sel_z = 6;
        descriptor.dst_sel_w = 7;
    }
    // A readable descriptor table with an unused backing range that cannot be
    // mapped. This is a synthetic general contract, not a guest/title address.
    descriptors[1].base_address = 0x1;
    descriptors[1].num_records = 0x08000000;
    if (test.zero_middle) {
        descriptors[1].dst_sel_x = descriptors[1].dst_sel_y =
            descriptors[1].dst_sel_z = descriptors[1].dst_sel_w = 0;
        if (test.blue_middle) descriptors[1].dst_sel_x = 6;
    }
    Require(descriptors[1].GetSize() >= (1u << 30), "Bad-range fixture lost its large size");

    std::array<u32, 16> user_data{};
    const auto* descriptor_pointer = descriptors.data();
    const auto* fetch_pointer = fetch.data();
    std::memcpy(user_data.data() + 2, &descriptor_pointer, sizeof(descriptor_pointer));
    std::memcpy(user_data.data() + 4, &fetch_pointer, sizeof(fetch_pointer));
    Shader::ShaderParams params{.user_data = user_data, .code = code,
                                .hash = 0x56455254494e5055ULL};
    Shader::Info info{test.stage, Shader::LogicalStage::Vertex, params};
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(test.stage);
    runtime.num_allocated_vgprs = 16;
    runtime.num_user_data = 6;
    if (test.stage == Shader::Stage::Local) runtime.ls_info.ls_stride = 32;
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010500;
    profile.subgroup_size = 64;
    profile.max_ubo_size = 16384;
    profile.max_shared_memory_size = 32768;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    profile.support_float64 = true;
    profile.support_fp32_denorm_flush = true;
    Shader::Pools pools;
    auto program = Shader::TranslateProgram(code, pools, info, runtime, profile);
    Require(!info.translation_failed, "Actual GCN translation failed");
    u32 live{};
    for (u32 semantic = 0; semantic < 3; ++semantic) {
        if (info.loads.GetAny(Shader::IR::Attribute::Param0 + semantic)) {
            live |= 1u << semantic;
        }
    }
    // Constant selectors must not retain the unused stream, while selecting
    // Blue still requires its real input. The descriptor table stays readable.
    const u32 expected = test.export_middle && (!test.zero_middle || test.blue_middle) ? 7u : 5u;
    Require(live == expected, "Post-DCE GCN inputs differ from exported-value oracle");
    Require(info.VertexInputMask() == expected, "Logical vertex mask ignores the physical role");
    Shader::Backend::Bindings specialization_bindings{};
    Shader::StageSpecialization specialization{info, runtime, profile, specialization_bindings};
    Require(specialization.vertex_input_mask == expected,
            "Specialization did not capture this exact module's input mask");
    Serialization::Archive archive{};
    specialization.Serialize(archive);
    Shader::StageSpecialization restored{};
    Serialization::Archive input{archive.TakeOff()};
    Shader::Info loaded_info{};
    loaded_info.stage = test.stage;
    loaded_info.l_stage = Shader::LogicalStage::Vertex;
    Require(restored.Deserialize(input) && restored.vertex_input_mask == expected,
            "Warm metadata lost the vertex input mask");
    Require(loaded_info.VertexInputMask() == 0,
            "Warm metadata fixture unexpectedly has transient IR load state");
    restored.info = &loaded_info;
    auto query = specialization;
    query.vertex_input_mask = 0;
    Require(restored == query, "Derived input mask incorrectly participates in cache lookup");
    if (test.zero_middle && test.stage == Shader::Stage::Vertex) {
        descriptors[1].dst_sel_x = 4;
        Shader::StageSpecialization revived{info, runtime, profile, specialization_bindings};
        Require(!(specialization == revived),
                "Changing a constant selector to a component reused a stale specialization");
        descriptors[1].dst_sel_x = test.blue_middle ? 6 : 0;
    }
    const auto parsed = Shader::Gcn::ParseFetchShader(info);
    Require(parsed && parsed->attributes.size() == 3, "Fetch parser lost the three semantic slots");
    Require(parsed->attributes[1].GetSharp(info).base_address == 1,
            "Fetch descriptor does not retain the unused backing address");
    Shader::Backend::Bindings bindings{};
    const auto words = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    if (!output.empty()) {
        std::filesystem::create_directories(output);
        std::ofstream file(output / (std::string(test.name) + ".spv"), std::ios::binary);
        file.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(u32));
        Require(bool(file), "Cannot save emitted contract SPIR-V");
    }
    const auto declared = DeclaredInputMask(words);
    const bool pass = declared == expected;
    std::fprintf(stderr, "VERTEX_INPUT_CONTRACT %s %s ir_mask=0x%x declared_mask=0x%x "
                         "fetch_attributes=3 unused_backing_size=0x%x gpu_submissions=0\n",
                 test.name, pass ? "PASS" : "FAIL", live, declared, descriptors[1].GetSize());
    return pass;
}
} // namespace

int main(int argc, char** argv) {
    std::filesystem::path output;
    if (argc == 3 && std::string_view(argv[1]) == "--output-dir") output = argv[2];
    else if (argc != 1) return 2;
    try {
        CheckFetchCodePublication();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FETCH_CODE_PUBLICATION FAIL %s\n", error.what());
        return 1;
    }
    unsigned failures{};
    for (const auto& test : Cases) {
        try {
            failures += !Check(test, output);
        } catch (const std::exception& error) {
            ++failures;
            std::fprintf(stderr, "VERTEX_INPUT_CONTRACT %s ERROR %s\n", test.name, error.what());
        }
    }
    return failures ? 1 : 0;
}
