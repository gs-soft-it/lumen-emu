// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/recompiler.h"
#include "video_core/texture_cache/image_view.h"

namespace VideoCore {
vk::ImageViewType ConvertImageViewType(AmdGpu::ImageType type);
}

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Case {
    const char* name;
    u32 opcode;
    bool array;
    bool storage;
    bool atomic;
};
constexpr std::array Cases{
    Case{"array-fetch", 0, true, false, false},
    Case{"array-query", 14, true, false, false},
    Case{"array-write", 8, true, true, false},
    Case{"array-atomic-add", 17, true, true, true},
    Case{"array-atomic-swap", 15, true, true, true},
    Case{"array-atomic-cmpswap", 16, true, true, true},
    Case{"single-fetch", 0, false, false, false},
    Case{"single-query", 14, false, false, false},
    Case{"single-write", 8, false, true, false},
    Case{"single-atomic-add", 17, false, true, true},
};

std::vector<u32> Compile(const Case& test, bool storage_msaa = true) {
    // AMD Sea Islands table8.8: x,y,[slice],fragid occupy consecutive VGPRs.
    // Actual GCN sets x=3,y=5,slice=2,fragid=1, loads/stores/queries/atomics,
    // and copies returned values to a buffer so resource DCE cannot erase them.
    std::vector<u32> code{0xbeeb03ff, 0, 0x7e000283, 0x7e020285,
                          test.array ? 0x7e040282u : 0x7e040281u,
                          0x7e060281, 0x7e080287, 0x7e0a0285};
    const u32 dmask = test.opcode == 14 ? 15 : 1;
    code.push_back(0xf0000000 | (test.opcode << 18) | (dmask << 8) | (1u << 12) |
                   (u32(test.array) << 14) | (u32(test.atomic) << 13));
    code.push_back(4u << 8); // vaddr0, vdata4, srsrc0 (s0:7).
    if (test.opcode != 8) {
        code.push_back(0xe0000000 | ((test.opcode == 14 ? 30u : 28u) << 18));
        code.push_back(0x80020400); // vdata4, srsrc2 (s8:11), soffset0.
    }
    code.push_back(0xbf810000);

    auto image = AmdGpu::Image::Null(false);
    image.base_address = 0x1000;
    image.type = u64(test.array ? AmdGpu::ImageType::Color2DMsaaArray
                                : AmdGpu::ImageType::Color2DMsaa);
    image.data_format = u64(AmdGpu::DataFormat::Format32);
    image.num_format = u64(AmdGpu::NumberFormat::Uint);
    image.width = image.height = image.pitch = 7;
    image.depth = test.array ? 2 : 0;
    image.last_array = test.array ? 2 : 0;
    image.last_level = 2; // Four samples, exactly one mip level.
    AmdGpu::Buffer buffer{};
    buffer.base_address = 0x2000;
    buffer.num_records = 4096;
    std::array<u32, 16> user_data{};
    const auto sharp = std::bit_cast<std::array<u32, 8>>(image);
    std::copy(sharp.begin(), sharp.end(), user_data.begin());
    const auto output = std::bit_cast<std::array<u32, 4>>(buffer);
    std::copy(output.begin(), output.end(), user_data.begin() + 8);

    Shader::ShaderParams params{.user_data = user_data, .code = code,
                                .hash = 0x4d53414141525259ULL};
    Shader::Info info{Shader::Stage::Compute, Shader::LogicalStage::Compute, params};
    Shader::RuntimeInfo runtime{};
    runtime.Initialize(Shader::Stage::Compute);
    runtime.num_allocated_vgprs = 8;
    runtime.num_user_data = 12;
    runtime.cs_info.workgroup_size = {1, 1, 1};
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010500;
    profile.max_ubo_size = 16384;
    profile.max_shared_memory_size = 32768;
    profile.support_int8 = profile.support_int16 = profile.support_int64 = true;
    profile.support_float64 = true;
    profile.support_fp32_denorm_flush = true;
    profile.supports_storage_image_multisample = storage_msaa;
    Shader::Pools pools;
    auto program = Shader::TranslateProgram(code, pools, info, runtime, profile);
    Require(!info.translation_failed && info.images.size() == 1,
            "Actual GCN did not retain exactly one image resource");
    Require(info.images[0].is_written == test.storage &&
                info.images[0].is_array == test.array,
            "GCN array/storage resource identity was lost");
    const VideoCore::ImageViewInfo view{image, info.images[0]};
    Require(view.range.extent.levels == 1 &&
                view.range.extent.layers == (test.array ? 3 : 1) &&
                VideoCore::ConvertImageViewType(view.type) ==
                    (test.array ? vk::ImageViewType::e2DArray : vk::ImageViewType::e2D),
            "Host view changed MSAA dimensions, mip count or array layers");
    Shader::Backend::Bindings bindings{};
    return Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

void Inspect(const std::vector<u32>& words, const Case& test) {
    std::map<u32, u32> constants;
    std::map<u32, std::vector<u32>> composites;
    std::map<u32, std::vector<u32>> expressions;
    std::map<u32, u32> vector_widths;
    std::set<spv::Capability> capabilities;
    std::vector<std::vector<u32>> operations;
    u32 image_types = 0;
    for (size_t at = 5; at < words.size();) {
        const u32 size = words[at] >> 16;
        Require(size && at + size <= words.size(), "Malformed production SPIR-V");
        const auto* w = words.data() + at;
        const auto op = spv::Op(w[0] & 0xffff);
        if (op == spv::Op::OpCapability) capabilities.insert(spv::Capability(w[1]));
        if (op == spv::Op::OpTypeVector) vector_widths[w[1]] = w[3];
        if (op == spv::Op::OpConstant && size == 4) constants[w[2]] = w[3];
        if (op == spv::Op::OpConstantComposite || op == spv::Op::OpCompositeConstruct)
            composites[w[2]] = std::vector<u32>(w + 3, w + size);
        if (op == spv::Op::OpVectorShuffle || op == spv::Op::OpCompositeExtract ||
            op == spv::Op::OpBitcast)
            expressions[w[2]] = std::vector<u32>(w, w + size);
        if (op == spv::Op::OpTypeImage) {
            ++image_types;
            Require(w[3] == u32(spv::Dim::Dim2D) && w[5] == u32(test.array) && w[6] == 1 &&
                        w[7] == (test.storage ? 2u : 1u),
                    "SPIR-V image type lost 2D/array/MS/storage identity");
        }
        if (op == spv::Op::OpImageFetch || op == spv::Op::OpImageWrite ||
            op == spv::Op::OpImageTexelPointer || op == spv::Op::OpImageQuerySize)
            operations.emplace_back(w, w + size);
        Require(op != spv::Op::OpImageQuerySizeLod && op != spv::Op::OpImageQueryLevels,
                "MSAA query incorrectly uses a mip/LOD instruction");
        at += size;
    }
    Require(image_types == 1 && operations.size() == 1,
            "Expected exactly one production image type and operation");
    Require(capabilities.contains(spv::Capability::StorageImageMultisample) == test.storage &&
                capabilities.contains(spv::Capability::ImageMSArray) == (test.storage && test.array),
            "MSAA capabilities do not follow actual storage/array use");
    const auto& w = operations[0];
    const auto op = spv::Op(w[0] & 0xffff);
    std::function<std::vector<u32>(u32)> evaluate = [&](u32 id) -> std::vector<u32> {
        if (constants.contains(id)) return {constants.at(id)};
        if (composites.contains(id)) {
            std::vector<u32> result;
            for (const u32 component : composites.at(id)) {
                const auto value = evaluate(component);
                result.insert(result.end(), value.begin(), value.end());
            }
            return result;
        }
        const auto& expr = expressions.at(id);
        const auto expr_op = spv::Op(expr[0] & 0xffff);
        if (expr_op == spv::Op::OpBitcast) return evaluate(expr[3]);
        if (expr_op == spv::Op::OpCompositeExtract)
            return {evaluate(expr[3]).at(expr[4])};
        Require(expr_op == spv::Op::OpVectorShuffle, "Unexpected coordinate expression");
        auto source = evaluate(expr[3]);
        const auto second = evaluate(expr[4]);
        source.insert(source.end(), second.begin(), second.end());
        std::vector<u32> result;
        for (size_t i = 5; i < expr.size(); ++i) result.push_back(source.at(expr[i]));
        return result;
    };
    if (test.opcode == 14) {
        Require(op == spv::Op::OpImageQuerySize &&
                    vector_widths.at(w[1]) == (test.array ? 3u : 2u),
                "MSAA query result width does not include array layer count");
        return;
    }
    const u32 coords = op == spv::Op::OpImageWrite ? w[2] : w[4];
    const u32 mask_index = op == spv::Op::OpImageWrite ? 4 : 5;
    if (test.atomic) {
        Require(op == spv::Op::OpImageTexelPointer, "GCN atomic lost texel pointer");
        Require(evaluate(w[5]) == std::vector<u32>{1},
                "GCN atomic sample index was replaced with sample zero");
    } else {
        Require(op == (test.storage ? spv::Op::OpImageWrite : spv::Op::OpImageFetch),
                "GCN load/store changed operation class");
        Require(w[mask_index] == u32(spv::ImageOperandsMask::Sample) &&
                    constants.at(w[mask_index + 1]) == 1,
                "MSAA fetch/write must preserve sample1 and omit Lod");
    }
    Require(evaluate(coords) == (test.array ? std::vector<u32>{3, 5, 2}
                                           : std::vector<u32>{3, 5}),
            "GCN x/y/layer coordinates changed during lowering");
}

void Validate(const std::filesystem::path& validator, const std::filesystem::path& path) {
    const auto child = fork();
    Require(child >= 0, "Cannot fork spirv-val");
    if (!child) {
        execl(validator.c_str(), validator.c_str(), "--target-env", "vulkan1.3", path.c_str(),
              static_cast<char*>(nullptr));
        _exit(127);
    }
    int status{};
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    Require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "spirv-val rejected production MSAA shader");
}
}

int main(int argc, char** argv) {
    try {
        std::filesystem::path validator, output;
        for (int i = 1; i < argc; ++i) {
            Require(i + 1 < argc, "Expected option value");
            const std::string_view arg{argv[i]};
            if (arg == "--spirv-val") validator = argv[++i];
            else if (arg == "--output-dir") output = argv[++i];
            else Require(false, "Unknown MSAA test option");
        }
        if (!output.empty()) std::filesystem::create_directories(output);
        Require(validator.empty() || !output.empty(), "Validation requires an output directory");
        for (const auto& test : Cases) {
            const auto words = Compile(test);
            Inspect(words, test);
            if (!output.empty()) {
                const auto path = output / (std::string(test.name) + ".spv");
                std::ofstream file(path, std::ios::binary);
                file.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(u32));
                file.close();
                Require(bool(file), "Cannot write MSAA shader module");
                if (!validator.empty()) Validate(validator, path);
            }
            std::printf("MSAA_ARRAY %s PASS actual-GCN=1 coordinate/sample-oracle=1\n", test.name);
        }
        for (const u32 index : {0u, 1u}) {
            Require(Compile(Cases[index], false) == Compile(Cases[index], true),
                    "Sampled MSAA fetch/query must not require storage MSAA support");
        }
        std::puts("MSAA_ARRAY sampled-without-storage-capability PASS cases=2");
        const auto child = fork();
        Require(child >= 0, "Cannot fork unavailable-capability check");
        if (!child) {
            Compile(Cases[2], false);
            _exit(0);
        }
        int status{};
        pid_t result;
        do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
        Require(result == child && WIFSIGNALED(status),
                "Storage MSAA must be rejected when the host feature is unavailable");
        std::puts("MSAA_ARRAY unsupported-storage-capability PASS expected-rejection=1");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "MSAA_ARRAY FAIL: %s\n", error.what());
        return 1;
    }
}
