#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/pipeline/blendMapping.h"
#include "graphics/host_gpu/renderer/pipeline/driverCacheCheckpoint.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/spirvModuleAdmission.h"
#include "graphics/host_gpu/computeSubgroupPolicy.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/shaderCompiler.h"
#include "graphics/shader/barycentricFallback.h"
#include "kernel/memory.h"
#include "loader/systemContent.h"

#if defined(LUMEN_PS5_DIRECT_FEX)
#include "DirectPerformanceOptions.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fmt/format.h>
#include <limits>
#include <span>
#if defined(LUMEN_ANDROID_SPIRV_PROGRAMS)
#include "graphics/shader/spirvBinary/androidTools.h"
#elif defined(LUMEN_PS5_IOS_SPIRV_READER)
#include "graphics/shader/spirvBinary/reader.h"
#else
#include <spirv-tools/libspirv.hpp>
#endif
#include <string_view>
#include <utility>
#include <vector>
#include <xxhash.h>

namespace Libs::Graphics {

namespace {

constexpr auto DriverCacheSaveInterval = std::chrono::minutes {5};

uint8_t RemapSourceAlphaFactor(uint8_t factor) {
	switch (static_cast<Prospero::BlendFactor>(factor)) {
		case Prospero::BlendFactor::kSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Alpha);
		case Prospero::BlendFactor::kOneMinusSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Alpha);
		default: return factor;
	}
}

vk::PolygonMode ResolvePolygonMode(const HW::ModeControl& mode, bool cull_front, bool cull_back) {
	// CxPrimitiveSetup::PolygonMode disables both per-face modes when it is zero.
	if (mode.poly_mode == 0) {
		return vk::PolygonMode::eFill;
	}
	EXIT_NOT_IMPLEMENTED(mode.poly_mode != 1);
	if (cull_front && cull_back) {
		return vk::PolygonMode::eFill;
	}
	if (!cull_front && !cull_back && mode.polymode_front_ptype != mode.polymode_back_ptype) {
		EXIT("Pipeline: different polygon modes for two visible faces are unsupported\n");
	}
	// Vulkan has one polygon mode. A culled face does not constrain that mode.
	const auto polygon_mode = cull_front ? mode.polymode_back_ptype : mode.polymode_front_ptype;
	switch (polygon_mode) {
		case 0: return vk::PolygonMode::ePoint;
		case 1: return vk::PolygonMode::eLine;
		case 2: return vk::PolygonMode::eFill;
		default: EXIT("Pipeline: invalid polygon mode %u\n", polygon_mode);
	}
}

std::string DriverCacheSignature(const vk::PhysicalDeviceProperties& properties) {
	constexpr char hex[] = "0123456789abcdef";
	std::string    uuid(VK_UUID_SIZE * 2, '0');
	for (size_t i = 0; i < VK_UUID_SIZE; i++) {
		uuid[i * 2]     = hex[properties.pipelineCacheUUID[i] >> 4u];
		uuid[i * 2 + 1] = hex[properties.pipelineCacheUUID[i] & 0xfu];
	}
	// Driver cache entries already distinguish shader code and pipeline state across builds.
	return fmt::format("KytyPC2:{:08x}:{:08x}:{:08x}:{}\n",
	                   properties.vendorID, properties.deviceID, properties.driverVersion, uuid);
}

std::string PipelineCacheTitleId() {
	std::string title_id;
	if ((!Loader::SystemContentParamSfoGetString("TITLE_ID", &title_id) || title_id.empty()) &&
	    (!Loader::SystemContentParamSfoGetString("CONTENT_ID", &title_id) || title_id.empty())) {
		return {};
	}
	if (!std::ranges::all_of(title_id, [](unsigned char c) {
		    return std::isalnum(c) != 0 || c == '-' || c == '_';
	    })) {
		return {};
	}
	return title_id;
}

template <typename... Args>
void PipelineCacheLog(fmt::format_string<Args...> format, Args&&... args) {
	auto message = fmt::format(format, std::forward<Args>(args)...);
	message += '\n';
	Log::WriteToConsoleAndLog(message);
}

bool ReadShaderGuestMemory(void*, uint64_t address, std::span<uint32_t> values) {
	// Scalar and unformatted buffer dependencies use the same backing as native raw loads.
	// Image synchronization belongs to formatted buffer bindings, not these reads.
	return !values.empty() &&
	       Libs::LibKernel::Memory::TryReadBufferBacking(address, values.data(), values.size_bytes());
}

#if defined(LUMEN_PS5_DIRECT_FEX)
bool ReadShaderWatchedMemory(void*, uint64_t address, std::span<uint32_t> values) {
	uint64_t host = 0;
	if (values.empty() ||
	    !LibKernel::Memory::TranslateGuestMemory(address, values.size_bytes(), &host)) return false;
	// Ordinary scalar reads retain the watched-view fault/readback protocol. The
	// callback also prevents the SRT JIT from emitting identity-address raw loads.
	std::memcpy(values.data(), reinterpret_cast<const void*>(host), values.size_bytes());
	return true;
}

bool ReadShaderExactMemory(void* opaque, uint64_t address, std::span<uint32_t> values) {
	if (values.empty()) return false;
	if (LibKernel::Memory::TryReadShaderBufferBacking(address, values.data(), values.size_bytes()))
		return true;
	// Keep private mappings and other ineligible sources on the established
	// watched path. A callback disables direct SRT JIT loads, including nested
	// pointers, so every ordinary read retains its complete requested byte span.
	return ReadShaderWatchedMemory(opaque, address, values);
}
#endif

bool ShaderCaptureEnabled() {
	// File diagnostics retain executable inputs/outputs without enabling the much
	// larger per-command register dump or changing shader debug instrumentation.
	return Config::GraphicsDebugDumpEnabled() ||
	       Config::GetShaderLogDirection() == Config::LogDirection::File;
}

void DumpRasterSubgroupDenial(const ShaderRecompiler::IR::Program& program,
                              std::span<const uint32_t> spirv) {
	// Fatal-only capture: no global shader logging/validation, allocations proportional
	// to the shader, or game selector. Preserve the failing IR's dependencies and flags.
	namespace IR = ShaderRecompiler::IR;
	constexpr size_t MaxInstructions = 4096;
	constexpr size_t MaxArguments = 32;
	constexpr size_t MaxIrBytes = 256 * 1024;
	constexpr size_t MaxSpirvWords = 16384;
	std::array<const IR::Inst*, MaxInstructions> instructions {};
	size_t total = 0;
	for (const auto* block: program.blocks) {
		for (const auto& inst: *block) {
			if (total < instructions.size()) instructions[total] = &inst;
			++total;
		}
	}
	const auto captured = std::min(total, instructions.size());
	size_t bytes = 0;
	bool truncated = total > captured;
	const auto print = [&](const char* format, auto... args) {
		std::array<char, 512> text {};
		int requested;
		if constexpr (sizeof...(args) == 0)
			requested = std::snprintf(text.data(), text.size(), "%s", format);
		else requested = std::snprintf(text.data(), text.size(), format, args...);
		if (requested <= 0) return;
		const auto size = std::min({static_cast<size_t>(requested), text.size() - 1u,
		                            MaxIrBytes - bytes});
		truncated |= size != static_cast<size_t>(requested);
		bytes += std::fwrite(text.data(), 1, size, stderr);
	};
	const auto value = [&](IR::Value arg) {
		if (arg.IsEmpty()) { print("<null>"); return; }
		if (const auto* source = arg.TryInstruction()) {
			const auto found = std::find(instructions.begin(), instructions.begin() + captured, source);
			if (found == instructions.begin() + captured) {
				print("<outside-capture>");
				truncated = true;
			} else print("%%%zu", static_cast<size_t>(found - instructions.begin()) + 1u);
			return;
		}
		switch (arg.GetType()) {
			case IR::Type::U1: print("%s", arg.U1() ? "true" : "false"); break;
			case IR::Type::U8: print("%uu8", arg.U8()); break;
			case IR::Type::U16: print("%uu16", arg.U16()); break;
			case IR::Type::U32: print("0x%08x", arg.U32()); break;
			case IR::Type::U64: print("0x%016" PRIx64, arg.U64()); break;
			case IR::Type::F16: print("f16(0x%04x)", arg.F16Bits()); break;
			case IR::Type::F32: print("%gf", static_cast<double>(arg.F32Value())); break;
			case IR::Type::ScalarReg: print("s%u", IR::RegIndex(arg.ScalarRegister())); break;
			case IR::Type::VectorReg: print("v%u", IR::RegIndex(arg.VectorRegister())); break;
			default: print("<type=%u>", static_cast<uint32_t>(arg.GetType())); break;
		}
	};
	const auto& info = program.info;
	std::fprintf(stderr, "PS5_RASTER_SUBGROUP_DIAGNOSTIC_V1 hash=0x%016" PRIx64
	    " ballot=%u vote=%u barrier=%u shuffle=%u arithmetic=%u lane_id=%u"
	    " ir_instructions=%zu ir_cap=%zu ir_byte_cap=%zu arg_cap=%zu spirv_words=%zu spirv_cap=%zu\n",
	    program.shader_hash, info.subgroup_ballot, info.subgroup_vote, info.subgroup_barrier,
	    info.subgroup_shuffle, info.subgroup_arithmetic, info.subgroup_local_invocation_id,
	    total, MaxInstructions, MaxIrBytes, MaxArguments, spirv.size(), MaxSpirvWords);
	size_t index = 0;
	for (const auto* block: program.blocks) {
		if (index >= captured || bytes >= MaxIrBytes) break;
		print("Block $%u pc=0x%08x..0x%08x term=%u true=$%u false=$%u condition=",
		      block->id, block->start_pc, block->end_pc, static_cast<uint32_t>(block->terminator.kind),
		      block->terminator.true_block ? block->terminator.true_block->id : UINT32_MAX,
		      block->terminator.false_block ? block->terminator.false_block->id : UINT32_MAX);
		value(block->condition);
		print("\n");
		for (const auto& inst: *block) {
			if (index >= captured || bytes >= MaxIrBytes) break;
			const auto name = IR::ValueOpcodeName(inst.GetOpcode());
			print("  %%%zu = %.*s flags=0x%016" PRIx64 " uses=%zu args=",
			      ++index, static_cast<int>(name.size()), name.data(), inst.Flags<uint64_t>(), inst.UseCount());
			const auto args = std::min(inst.NumArgs(), MaxArguments);
			for (size_t arg = 0; arg < args; ++arg) {
				if (arg) print(", ");
				if (inst.GetOpcode() == IR::ValueOpcode::Phi)
					print("[$%u]", inst.PhiBlock(arg) ? inst.PhiBlock(arg)->id : UINT32_MAX);
				value(inst.Arg(arg));
			}
			if (args != inst.NumArgs()) { print(", <arguments-truncated>"); truncated = true; }
			print("\n");
		}
	}
	std::fprintf(stderr, "PS5_RASTER_SUBGROUP_IR_END bytes=%zu instructions=%zu truncated=%u\n",
	             bytes, index, truncated || index != total);
	const auto words = std::min(spirv.size(), MaxSpirvWords);
	for (size_t offset = 0; offset < words; offset += 16u) {
		std::fprintf(stderr, "PS5_RASTER_SUBGROUP_SPV offset=%zu", offset);
		for (size_t word = offset; word < std::min(offset + 16u, words); ++word)
			std::fprintf(stderr, " %08x", spirv[word]);
		std::fputc('\n', stderr);
	}
	std::fprintf(stderr, "PS5_RASTER_SUBGROUP_SPV_END words=%zu truncated=%u\n",
	             words, words != spirv.size());
	std::fflush(stderr);
}

void WriteCaptureText(const std::filesystem::path& path, std::string_view text) {
	Common::File::CreateDirectories(path.parent_path());
	Common::File file(path);
	if (file.IsInvalid()) {
		LOGF_COLOR(Log::Color::BrightRed, "Can't create file: %s\n",
		           Common::PathToString(path).c_str());
		return;
	}
	file.Write(text.data(), static_cast<uint32_t>(text.size()));
}

std::string ShaderCaptureMetadata(const ShaderRecompiler::CompileOptions& options,
                                  const ShaderRecompiler::IR::Program& program,
                                  uint64_t shader_id) {
	std::string text = fmt::format(
	    "ShaderCaptureV1 id={} hash=0x{:016x} stage={} wave={} buffers={} images={} samplers={}\n",
	    shader_id, options.shader_hash, static_cast<uint32_t>(options.stage), options.wave_size,
	    program.info.buffers.size(), program.info.images.size(), program.info.samplers.size());
	if (options.stage == ShaderType::Pixel && options.input_info.pixel != nullptr) {
		const auto& pixel = *options.input_info.pixel;
		text += fmt::format("pixel shader_mask=0x{:08x} dual_source={} alpha_source={} kill={}\n",
		                    pixel.target_shader_mask, pixel.dual_source_blending,
		                    static_cast<uint32_t>(pixel.alpha_blend_source),
		                    pixel.ps_pixel_kill_enable);
		for (uint32_t slot = 0; slot < pixel.target_export_mapping.size(); ++slot) {
			text += fmt::format("target slot={} mode={} numeric_class={} mapping=0x{:02x}\n", slot,
			                    pixel.target_output_mode[slot],
			                    static_cast<uint32_t>(pixel.target_numeric_class[slot]),
			                    pixel.target_export_mapping[slot].packed);
		}
	}
	for (uint32_t i = 0; i < program.info.buffers.size(); ++i) {
		const auto& buffer = program.info.buffers[i];
		text += fmt::format(
		    "buffer index={} source={} descriptor={} pc=0x{:x} format={} swizzle=0x{:x} "
		    "stride={} read={} written={} formatted={}\n", i, buffer.source,
		    buffer.descriptor_index, buffer.first_use_pc, static_cast<uint32_t>(buffer.descriptor_format),
		    buffer.descriptor_swizzle, buffer.packed_stride, buffer.read, buffer.written, buffer.formatted);
	}
	for (uint32_t i = 0; i < program.info.images.size(); ++i) {
		const auto& image = program.info.images[i];
		text += fmt::format(
		    "image index={} source={} descriptor={} pc=0x{:x} class={} numeric={} dimension={} "
		    "format={} swizzle=0x{:x} mips={} read={} written={} null={}\n", i, image.source,
		    image.descriptor_index, image.first_use_pc, static_cast<uint32_t>(image.resource_class),
		    static_cast<uint32_t>(image.numeric_class), static_cast<uint32_t>(image.dimension),
		    static_cast<uint32_t>(image.conversion_format), image.shader_swizzle, image.mip_count,
		    image.read, image.written, image.null_descriptor);
	}
	for (const auto& pair: program.info.sampled_pairs) {
		text += fmt::format("sampled image={} sampler={} pc=0x{:x}\n", pair.image,
		                    pair.sampler, pair.first_use_pc);
	}
	return text;
}

void DumpShaderSpirv(const char* stage_name, uint64_t shader_hash,
                     const std::vector<uint32_t>& spirv, std::string_view metadata = {}) {
	if (!ShaderCaptureEnabled()) {
		return;
	}
	static std::atomic_int id = 0;
	const auto path = Config::GetShaderLogFolder() / fmt::format("{:04d}_new_shader_{}_{:016x}.spv",
	                                                             id++, stage_name, shader_hash);
	Common::File::CreateDirectories(path.parent_path());
	Common::File file(path);
	if (file.IsInvalid()) {
		const auto path_text = Common::PathToString(path);
		LOGF_COLOR(Log::Color::BrightRed, "Can't create file: %s\n", path_text.c_str());
		return;
	}
	file.Write(spirv.data(), spirv.size() * sizeof(uint32_t));
	if (!metadata.empty()) {
		auto metadata_path = path;
		metadata_path.replace_extension(".txt");
		WriteCaptureText(metadata_path, metadata);
	}
}

void DumpShaderOriginal(const char* stage_name, uint64_t shader_hash,
                        std::span<const uint32_t> code) {
	if (!ShaderCaptureEnabled()) {
		return;
	}
	EXIT_IF(code.empty());
	static std::atomic_int id = 0;
	const auto path = Config::GetShaderLogFolder() / "original" /
	                  fmt::format("{:04d}_new_shader_{}_{:016x}.bin", id++, stage_name, shader_hash);
	Common::File::CreateDirectories(path.parent_path());
	Common::File file(path);
	if (file.IsInvalid()) {
		const auto path_text = Common::PathToString(path);
		LOGF_COLOR(Log::Color::BrightRed, "Can't create file: %s\n", path_text.c_str());
		return;
	}
	uint64_t host = 0;
	EXIT_IF(!LibKernel::Memory::TranslateGuestMemory(
	    reinterpret_cast<uint64_t>(code.data()), code.size_bytes(), &host));
	// The file syscall must receive a native pointer, while shader_base remains guest VA.
	file.Write(reinterpret_cast<const void*>(host), code.size_bytes());
}

bool ValidateShaderSpirv(const char* label, uint64_t shader_hash,
                         const std::vector<uint32_t>& spirv, bool maintenance8_enabled,
                         bool force_validate = false) {
	if (!force_validate && !Config::ShaderValidationEnabled()) {
		return true;
	}
#if defined(LUMEN_ANDROID_SPIRV_PROGRAMS)
	return SpirvBinary::ValidateAndroidShader(spirv, maintenance8_enabled, label, shader_hash);
#elif defined(LUMEN_PS5_IOS_SPIRV_READER)
	(void)maintenance8_enabled;
	const auto issue = SpirvBinary::Inspect(spirv);
	if (!issue.message) {
		return true;
	}
	LOGF_COLOR(Log::Color::BrightRed,
	           "%s SPIR-V structure check failed hash=0x%016" PRIx64 " word=%zu: %s\n",
	           label, shader_hash, issue.offset, issue.message);
#else
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*,
	                                     const spv_position_t& position, const char* message) {
		messages += fmt::format("{}: {} ({}) {}\n", static_cast<int>(position.line),
		                        static_cast<int>(position.column), static_cast<int>(position.index),
		                        message);
	});
	spvtools::ValidatorOptions validator_options;
	validator_options.SetAllowOffsetTextureOperand(maintenance8_enabled);
	if (tools.Validate(spirv.data(), spirv.size(), validator_options)) {
		return true;
	}
	spvtools::SpirvTools disassembler(SPV_ENV_VULKAN_1_2);
	std::string          text;
	disassembler.Disassemble(spirv, &text,
	                         static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_NO_HEADER) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_COMMENT) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_INDENT) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_COLOR));
	LOGF_COLOR(Log::Color::BrightRed, "%s SPIR-V validation failed hash=0x%016" PRIx64 ":\n%s",
	           label, shader_hash, messages.c_str());
	LOGF("%s\n", text.c_str());
#endif
	return false;
}

} // namespace

std::size_t PipelineCache::GraphicsPipelineKeyHash::operator()(const GraphicsPipelineKey& key) const {
	std::size_t hash = 0;
	PipelineKeyHash::Mix(hash, key.rendering.color_count);
	for (uint32_t i = 0; i < key.rendering.color_count; i++) {
		PipelineKeyHash::Mix(hash, static_cast<uint32_t>(key.rendering.color_formats[i]));
	}
	PipelineKeyHash::Mix(hash, static_cast<uint32_t>(key.rendering.depth_format));
	PipelineKeyHash::Mix(hash, static_cast<uint32_t>(key.rendering.stencil_format));
	for (const auto id: key.vertex_shader_ids) {
		PipelineKeyHash::Mix(hash, id);
	}
	PipelineKeyHash::Mix(hash, key.ps_shader_id);
	PipelineKeyHash::Mix(hash, key.vertex_input.binding_count);
	for (uint32_t i = 0; i < key.vertex_input.binding_count; i++) {
		PipelineKeyHash::Mix(hash, key.vertex_input.bindings[i].stride);
		PipelineKeyHash::Mix(hash, key.vertex_input.bindings[i].instance);
	}
	PipelineKeyHash::Mix(hash, key.vertex_input.attribute_count);
	for (uint32_t i = 0; i < key.vertex_input.attribute_count; i++) {
		PipelineKeyHash::Mix(hash, key.vertex_input.attributes[i].offset);
		PipelineKeyHash::Mix(hash, key.vertex_input.attributes[i].binding);
		PipelineKeyHash::Mix(hash, key.vertex_input.attributes[i].format);
	}
	PipelineKeyHash::Mix(hash, XXH3_64bits(&key.static_params, sizeof(key.static_params)));
	return hash;
}

struct PipelineCache::ProgramCache {
	struct ProgramKey {
		ShaderType            stage           = ShaderType::Unknown;
		uint64_t              hash            = 0;
		uint32_t              user_data_count = 0;
		uint32_t              code_size       = 0;
		std::vector<uint32_t> static_state;

		bool operator==(const ProgramKey&) const = default;
	};

	struct Permutation {
		std::vector<uint32_t>                       function_code;
		ShaderRecompiler::IR::ResourceSpecialization specialization;
		ShaderRecompiler::IR::CompiledShaderInfo     program;
		ShaderProgram                                handle;
	};

	struct SourceEntry {
		SourceEntry(ShaderRecompiler::IR::ResourcePlan plan,
		            std::unique_ptr<ShaderRecompiler::ShaderSource> call_source)
		    : call_source(std::move(call_source)), resource_plan(std::move(plan)) {
			permutations.reserve(8);
		}

		std::span<const uint32_t> FunctionCode() const {
			return call_source
			    ? std::span<const uint32_t>(call_source->linked->code).subspan(call_source->code.size())
			    : std::span<const uint32_t>{};
		}

		bool RefreshCallSource(const ShaderRecompiler::IR::SrtRuntime& runtime) {
			const auto revision = call_source->revision;
			ShaderRecompiler::RefreshShaderSource(*call_source, runtime);
			resource_plan.source_reads = call_source->reads;
			return revision != call_source->revision;
		}

		template <bool HasCalls>
		Permutation* FindPermutation(const ShaderRecompiler::IR::SrtRuntime& runtime,
		                             uint32_t push_data_cursor) {
			EXIT_IF(!ShaderRecompiler::IR::MaterializeResources(
			    resource_plan, runtime, resources, specialization));
			for (auto& candidate: permutations) {
				const auto& layout = candidate.program.bindings;
				if (layout.push_data_start_dword != ShaderRecompiler::IR::PushData::StartFor(
				        push_data_cursor, layout.ShaderDataDwords()) ||
				    candidate.specialization != specialization) {
					continue;
				}
				if constexpr (HasCalls) {
					if (!std::ranges::equal(candidate.function_code, FunctionCode())) continue;
				}
				return &candidate;
			}
			return nullptr;
		}

		std::unique_ptr<ShaderRecompiler::ShaderSource> call_source;
		ShaderRecompiler::IR::ResourcePlan           resource_plan;
		ShaderRecompiler::IR::ResourceSnapshot       resources;
		ShaderRecompiler::IR::ResourceSpecialization specialization;
		std::vector<Permutation>                    permutations;
	};

	struct ProgramKeyHash {
		std::size_t operator()(const ProgramKey& key) const {
			std::size_t hash = static_cast<std::size_t>(key.stage);
			PipelineKeyHash::Mix(hash, static_cast<std::size_t>(key.hash));
			if constexpr (sizeof(std::size_t) < sizeof(uint64_t)) {
				PipelineKeyHash::Mix(hash, static_cast<std::size_t>(key.hash >> 32u));
			}
			PipelineKeyHash::Mix(hash, key.user_data_count);
			PipelineKeyHash::Mix(hash, key.code_size);
			PipelineKeyHash::Mix(hash, key.static_state.size());
			// Bucket same-shape static variants by source. ProgramKey equality performs the one
			// exact state comparison needed on a stable hit without hashing the full state first.
			return hash;
		}
	};

	static constexpr std::size_t MaxStaticKeyWords = 32 + ShaderVertexInputInfo::RES_MAX * 6;

	Permutation CompilePermutation(const char*                                  stage_name,
	                               const ShaderRecompiler::CompileOptions&      options,
	                               ShaderRecompiler::TranslateResult            translated,
	                               ShaderRecompiler::IR::ResourceSpecialization specialization,
	                               uint32_t push_data_start_dword,
	                               std::span<const uint32_t> function_code) {
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::ShadersCompiled,
		                                         Common::DebugCounters::Counter::ShaderCompileNs,
		                                         Common::DebugCounters::Peak::ShaderCompileNs);
		auto result = ShaderRecompiler::CompileProgram(std::move(translated), options,
		                                               specialization, push_data_start_dword);
		// Every guest module is admitted before publication into the per-device
		// permutation cache. The disk cache stores driver pipelines, not SPIR-V,
		// and cannot bypass this path. Generated helper modules use no buffer64 atomics.
		const auto& requirements = result.program.info;
		const bool lds_storage = options.stage == ShaderType::Compute &&
		                         options.input_info.compute != nullptr &&
		                         options.input_info.compute->lds_storage;
		if (AdmitShaderBufferInt64Atomics(graphics.shader_buffer_int64_atomics_enabled,
		                                  requirements.buffer_int64_atomics,
		                                  requirements.shared_int64_atomics, lds_storage) !=
		    SpirvModuleAdmission::Allowed) {
			EXIT("PS5_SHADER_MODULE_ADMISSION_DENIED reason=shaderBufferInt64Atomics "
			     "featureEnabled=0 stage=%s hash=0x%016" PRIx64
			     " nativeShaderModule=NOT_CREATED\n", stage_name, options.shader_hash);
		}
		std::shared_ptr<const BarycentricFallback::FragmentPlan> barycentric_plan;
		std::shared_ptr<const BarycentricFallback::MeshPlan> mesh_barycentric_plan;
		std::shared_ptr<const std::vector<uint32_t>> retained_vertex_spirv;
		if (graphics.barycentric_fallback_enabled) {
			if (options.stage == ShaderType::Pixel) {
				const auto& limits = graphics.physical_device_properties.limits;
				const BarycentricFallback::Limits fallback_limits {
				    limits.maxGeometryInputComponents, limits.maxGeometryOutputComponents,
				    limits.maxGeometryTotalOutputComponents, limits.maxGeometryOutputVertices,
				    limits.maxFragmentInputComponents, graphics.fragment_quad_control_enabled};
				auto fallback = BarycentricFallback::PrepareFragment(result.spirv, fallback_limits);
				if (fallback.status == BarycentricFallback::Status::Ready) {
					if (options.input_info.pixel->mesh_barycentric_fallback) {
						auto mesh_fallback = BarycentricFallback::PrepareMeshFragment(
						    fallback.plan, fallback_limits, !options.input_info.pixel->ps_sample_shading);
						if (mesh_fallback.status != BarycentricFallback::Status::Ready) {
							DumpShaderSpirv(stage_name, options.shader_hash, result.spirv);
							EXIT("PS5_BARYCENTRIC_MESH_DENIED hash=0x%016" PRIx64 " reason=%s\n",
							     options.shader_hash, mesh_fallback.reason.c_str());
						}
						mesh_barycentric_plan = std::make_shared<BarycentricFallback::MeshPlan>(
						    std::move(mesh_fallback.plan));
						result.spirv = mesh_barycentric_plan->spirv;
						LOGF("PS5_BARYCENTRIC_MESH_FRAGMENT_PREPARED hash=0x%016" PRIx64
						     " coordinates=%zu raw=%zu compact=%u\n", options.shader_hash,
						     mesh_barycentric_plan->coordinate_inputs.size(),
						     mesh_barycentric_plan->raw_inputs.size(),
						     static_cast<uint32_t>(mesh_barycentric_plan->compact));
					} else {
						LOGF("PS5_BARYCENTRIC_FRAGMENT_PREPARED hash=0x%016" PRIx64 " inputs=%zu raw=%zu\n",
						     options.shader_hash, fallback.plan.barycentric_inputs.size(),
						     fallback.plan.per_vertex_inputs.size());
						barycentric_plan = std::make_shared<BarycentricFallback::FragmentPlan>(
						    std::move(fallback.plan));
						result.spirv = barycentric_plan->spirv;
					}
				} else if (fallback.status == BarycentricFallback::Status::Unsupported) {
					DumpShaderSpirv(stage_name, options.shader_hash, result.spirv);
					EXIT("PS5_BARYCENTRIC_FALLBACK_DENIED hash=0x%016" PRIx64 " reason=%s\n",
					     options.shader_hash, fallback.reason.c_str());
				}
			} else if (options.stage == ShaderType::Vertex) {
				retained_vertex_spirv = std::make_shared<const std::vector<uint32_t>>(result.spirv);
			}
		}
		if (!ValidateShaderSpirv(options.dump_label, options.shader_hash, result.spirv,
		                         options.maintenance8_enabled,
		                         barycentric_plan != nullptr || mesh_barycentric_plan != nullptr ||
		                             result.program.info.fragment_quad_partitioned)) {
			DumpShaderSpirv(stage_name, options.shader_hash, result.spirv);
			EXIT("%s failed hash=0x%016" PRIx64 ": SPIR-V validation failed\n", options.dump_label,
			     options.shader_hash);
		}
		if (ShaderCaptureEnabled()) {
			DumpShaderSpirv(stage_name, options.shader_hash, result.spirv,
			                ShaderCaptureMetadata(options, result.program, next_shader_id + 1u));
		}

		if (graphics.subgroup_size < 32u && options.stage != ShaderType::Compute &&
		    options.stage != ShaderType::Mesh) {
			const auto& info = result.program.info;
			const bool consumes_subgroup = info.subgroup_ballot || info.subgroup_vote ||
			    info.subgroup_barrier || info.subgroup_shuffle || info.subgroup_arithmetic ||
			    info.subgroup_local_invocation_id;
			const bool certified_quad_partition = options.stage == ShaderType::Pixel &&
			    options.fragment_quad_control_enabled && graphics.fragment_quad_control_enabled &&
			    info.fragment_quad_partitioned;
			if (consumes_subgroup && !certified_quad_partition) {
				vk::PhysicalDeviceSubgroupProperties subgroup {};
				vk::PhysicalDeviceProperties2 properties {};
				properties.pNext = &subgroup;
				graphics.physical_device.getProperties2(&properties);
				vk::ShaderStageFlags stage {};
				switch (options.stage) {
					case ShaderType::Vertex:
					case ShaderType::Local: stage = vk::ShaderStageFlagBits::eVertex; break;
					case ShaderType::Pixel: stage = vk::ShaderStageFlagBits::eFragment; break;
					case ShaderType::TessellationControl:
						stage = vk::ShaderStageFlagBits::eTessellationControl; break;
					case ShaderType::TessellationEvaluation:
						stage = vk::ShaderStageFlagBits::eTessellationEvaluation; break;
					default: break;
				}
				const auto admission = SubgroupPolicy::AdmitRaster(
				    consumes_subgroup, subgroup.subgroupSize, bool(subgroup.supportedStages & stage));
				if (admission != SubgroupPolicy::RasterAdmission::Supported) {
					DumpRasterSubgroupDenial(result.program, result.spirv);
					EXIT("PS5_RASTER_SUBGROUP_DENIED hash=0x%016" PRIx64
					     " stage=%u guest_wave=%u host_subgroup=%u reason=%s\n",
					     options.shader_hash, static_cast<uint32_t>(options.stage), options.wave_size,
					     subgroup.subgroupSize,
					     admission == SubgroupPolicy::RasterAdmission::StageUnavailable
					         ? "stage_unavailable" : "raster_wave_lowering_unavailable");
				}
			}
		}

		const auto module = CompileSPV(result.spirv, graphics);
		EXIT_IF(module == nullptr);
		if (options.dump_ir) {
			LOGF("%s SPIR-V words=%" PRIu64 " wave_size=%u\n", options.dump_label,
			     static_cast<uint64_t>(result.spirv.size()), options.wave_size);
		}
		return {
		    .function_code  = {function_code.begin(), function_code.end()},
		    .specialization = std::move(specialization),
		    .program        = std::move(result.program).TakeCompiledInfo(),
		    .handle         = {.id = ++next_shader_id, .module = module,
		                       .retained_vertex_spirv = std::move(retained_vertex_spirv),
		                       .barycentric_fallback = std::move(barycentric_plan),
		                       .mesh_barycentric_fallback = std::move(mesh_barycentric_plan)},
		};
	}

	template <typename InputInfo>
	ShaderProgram Get(const ShaderParams& params, InputInfo& input_info,
	                  uint32_t& push_data_cursor) {
		ShaderType stage;
		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			stage = input_info.logical_stage;
		} else if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
			stage = ShaderType::Pixel;
		} else {
			static_assert(std::is_same_v<InputInfo, ShaderComputeInputInfo>);
			stage = ShaderType::Compute;
		}

		const auto user_data = std::span(params.user_data).first(params.user_data_count);
		lookup_key.stage           = stage;
		lookup_key.hash            = params.hash;
		lookup_key.user_data_count = params.user_data_count;
		lookup_key.code_size       = static_cast<uint32_t>(params.code.size());
		BuildStageStaticKey(input_info, lookup_key.static_state);
		auto                                         entry = programs.find(lookup_key);
		ShaderRecompiler::IR::SrtRuntime             runtime {
		    .user_data                  = user_data,
		    .shader_base                = params.Base(),
#if defined(LUMEN_PS5_DIRECT_FEX)
		    .read_memory                = Lumen::Ps5::DirectPerformance::Get().srt_exact_readback
		                                      ? ReadShaderExactMemory
#if defined(__APPLE__)
		                                      : ReadShaderWatchedMemory,
#else
		                                      : nullptr,
#endif
#endif
		    .read_specialization_memory = ReadShaderGuestMemory,
		    .null_descriptor_fallback = graphics.null_descriptor_fallback_enabled,
		    .explicit_image_bounds = !graphics.robust_image_access_enabled,
#if defined(LUMEN_PS5_NATIVE_METAL)
		    .shader_image_view_min_lod = !graphics.image_view_min_lod_enabled,
#endif
		};
		if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
			runtime.workgroup_counts = input_info.workgroup_counts;
			runtime.indirect_args_address = input_info.indirect_args_address;
		}
		bool source_changed = false;
		if (entry != programs.end()) {
			auto& cached = entry->second;
			Permutation* permutation = nullptr;
			if (cached.call_source) {
				source_changed = cached.RefreshCallSource(runtime);
				if (!source_changed) permutation = cached.FindPermutation<true>(runtime, push_data_cursor);
			} else {
				permutation = cached.FindPermutation<false>(runtime, push_data_cursor);
			}
			if (permutation != nullptr) {
				input_info.stage = {.program = &permutation->program, .resources = &entry->second.resources};
				permutation->program.bindings.AdvancePushData(push_data_cursor);
				return permutation->handle;
			}
		}

		ShaderStageInputInfo stage_input {};
		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			stage_input.vertex = &input_info;
		} else if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
			stage_input.pixel = &input_info;
		} else {
			stage_input.compute = &input_info;
		}
		const char* label = nullptr;
		const char* stage_name = nullptr;
		switch (stage) {
			case ShaderType::Vertex: label = "ShaderRecompiler VS"; stage_name = "vs"; break;
			case ShaderType::Mesh: label = "ShaderRecompiler MS"; stage_name = "ms"; break;
			case ShaderType::Local: label = "ShaderRecompiler LS"; stage_name = "ls"; break;
			case ShaderType::TessellationControl: label = "ShaderRecompiler HS"; stage_name = "hs"; break;
			case ShaderType::TessellationEvaluation: label = "ShaderRecompiler DS"; stage_name = "ds"; break;
			case ShaderType::Pixel: label = "ShaderRecompiler PS"; stage_name = "ps"; break;
			case ShaderType::Compute: label = "ShaderRecompiler CS"; stage_name = "cs"; break;
			default: EXIT("invalid pipeline shader stage\n");
		}
		ShaderRecompiler::CompileOptions options;
		options.stage       = stage;
		options.maintenance8_enabled = graphics.maintenance8_enabled;
		options.fragment_quad_control_enabled = stage == ShaderType::Pixel &&
		    graphics.subgroup_size < 32u && graphics.fragment_quad_control_enabled;
		options.shader_hash = params.hash;
		options.user_data   = user_data;
		options.back_code      = params.back_code;
		options.dump_ir     = Config::GetShaderLogDirection() != Config::LogDirection::Silent;
		options.early_dump  = options.dump_ir;
		options.emit_debug_info = Config::GraphicsDebugDumpEnabled();
		options.dump_label  = label;
		options.input_info  = stage_input;

		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			options.user_data_base = 8;
			options.wave_size = input_info.wave_size;
			if (stage == ShaderType::Mesh || stage == ShaderType::TessellationControl) {
				options.user_data_base = 0;
				options.wave_size = stage == ShaderType::Mesh ? input_info.mesh.wave_size : 64u;
			}
		} else {
			options.wave_size = input_info.wave_size;
		}
		DumpShaderOriginal(stage_name, options.shader_hash, params.code);
		ShaderRecompiler::ShaderSource source;
		if (entry == programs.end()) source = ShaderRecompiler::PrepareShaderSource(params.code, options);
		auto* current = entry == programs.end() ? &source : entry->second.call_source.get();
		ShaderRecompiler::TranslateResult translated;
		if (current != nullptr) {
			if (current->call) {
				if (entry == programs.end()) ShaderRecompiler::RefreshShaderSource(*current, runtime);
				translated = ShaderRecompiler::TranslateProgram(current->linked->decoded, options);
				translated.program.source_reads = current->reads;
				translated.program.info.reads_queue_id |= current->call_targets.info.reads_queue_id;
			} else {
				translated = ShaderRecompiler::TranslateProgram(current->decoded, options);
			}
		} else {
			translated = ShaderRecompiler::TranslateProgram(params.code, options);
		}
		if (entry == programs.end()) {
			auto retained = source.call ? std::make_unique<ShaderRecompiler::ShaderSource>(std::move(source)) : nullptr;
			entry = programs.try_emplace(lookup_key,
			    ShaderRecompiler::IR::ExtractResourcePlan(translated.program), std::move(retained)).first;
			EXIT_IF(!ShaderRecompiler::IR::MaterializeResources(
			    entry->second.resource_plan, runtime, entry->second.resources,
			    entry->second.specialization));
		} else if (source_changed) {
			entry->second.resource_plan = ShaderRecompiler::IR::ExtractResourcePlan(translated.program);
			if (const auto* permutation = entry->second.FindPermutation<true>(runtime, push_data_cursor)) {
				input_info.stage = {.program = &permutation->program, .resources = &entry->second.resources};
				permutation->program.bindings.AdvancePushData(push_data_cursor);
				return permutation->handle;
			}
		}
		entry->second.permutations.push_back(CompilePermutation(
		    stage_name, options, std::move(translated), entry->second.specialization, push_data_cursor,
		    entry->second.FunctionCode()));
		const auto& permutation = entry->second.permutations.back();
		input_info.stage = {.program = &permutation.program, .resources = &entry->second.resources};
		permutation.program.bindings.AdvancePushData(push_data_cursor);

		++compiled_counts[static_cast<size_t>(entry->first.stage)];
		// Guest geometry shaders are compiled through the host mesh stage.
		std::printf("Shaders: VS %zu | PS %zu | CS %zu | GS %zu | LS %zu | HS %zu | TES %zu\n",
		            compiled_counts[static_cast<size_t>(ShaderType::Vertex)],
		            compiled_counts[static_cast<size_t>(ShaderType::Pixel)],
		            compiled_counts[static_cast<size_t>(ShaderType::Compute)],
		            compiled_counts[static_cast<size_t>(ShaderType::Mesh)],
		            compiled_counts[static_cast<size_t>(ShaderType::Local)],
		            compiled_counts[static_cast<size_t>(ShaderType::TessellationControl)],
		            compiled_counts[static_cast<size_t>(ShaderType::TessellationEvaluation)]);
		return permutation.handle;
	}

	explicit ProgramCache(GraphicContext& graphics): graphics(graphics) {
		lookup_key.static_state.reserve(MaxStaticKeyWords);
	}
	~ProgramCache() {
		for (const auto& [key, entry]: programs) {
			(void)key;
			for (const auto& permutation: entry.permutations) {
				graphics.device.destroyShaderModule(permutation.handle.module, nullptr);
			}
		}
	}

	std::array<size_t, static_cast<size_t>(ShaderType::TessellationEvaluation) + 1> compiled_counts {};
	std::unordered_map<ProgramKey, SourceEntry, ProgramKeyHash> programs;
	ProgramKey                                                  lookup_key;
	GraphicContext&                                             graphics;
	uint64_t                                                    next_shader_id = 0;
};

PipelineCache::PipelineCache(GraphicContext& graphics)
    : m_graphics(graphics), m_program_cache(std::make_unique<ProgramCache>(graphics)),
      m_next_driver_cache_save(std::chrono::steady_clock::now() + DriverCacheSaveInterval) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	InitializeDriverCache();
}

PipelineCache::~PipelineCache() {
	if (m_driver_cache_worker) {
		// Stop before destroying the Vulkan cache, device users or saved payload.
		// The renderer has already stopped producers; do not hold the cache mutex.
		if (!m_driver_cache_worker->Stop()) {
			std::fprintf(stderr, "Vulkan pipeline cache: final checkpoint failed\n");
		}
		m_driver_cache_worker.reset();
	} else {
		Save();
	}
	auto destroy = [this](const auto& pipelines) {
		for (const auto& [key, pipeline]: pipelines) {
			(void)key;
			m_graphics.device.destroyPipeline(pipeline->pipeline, nullptr);
			m_graphics.device.destroyPipelineLayout(pipeline->pipeline_layout, nullptr);
			m_graphics.device.destroyDescriptorSetLayout(pipeline->descriptor_set_layout, nullptr);
		}
	};
	destroy(m_graphics_pipelines);
	destroy(m_compute_pipelines);
	if (m_driver_cache != nullptr) {
		m_graphics.device.destroyPipelineCache(m_driver_cache, nullptr);
	}
}

void PipelineCache::InitializeDriverCache() {
	const auto title_id = PipelineCacheTitleId();
	if (title_id.empty()) {
		return;
	}
	if (KYTY_BUILD != KYTY_BUILD_RELEASE) {
		PipelineCacheLog("Vulkan pipeline cache: disabled (non-Release build)");
		return;
	}
	m_driver_cache_path     = std::filesystem::path("_PipelineCache") / (title_id + ".bin");
	const auto path         = Common::PathToString(m_driver_cache_path);
	const bool cache_exists = Common::File::IsFileExisting(m_driver_cache_path);
	if (cache_exists) {
		PipelineCacheLog("Vulkan pipeline cache: loading {}", path);
	} else {
		PipelineCacheLog("Vulkan pipeline cache: initializing {}", path);
	}
	std::vector<uint8_t> initial_data;
	if (cache_exists) {
		Common::File file(m_driver_cache_path, Common::File::Mode::Read);
		const auto   file_size = file.IsInvalid() ? 0 : file.Size();
		const auto   signature = DriverCacheSignature(m_graphics.GetPhysicalDeviceProperties());
		if (file_size >= signature.size() + sizeof(uint64_t) &&
		    file_size <= std::numeric_limits<uint32_t>::max()) {
			std::string cached_signature(signature.size(), '\0');
			uint64_t    payload_hash = 0;
			initial_data.resize(file_size - signature.size() - sizeof(payload_hash));
			uint32_t signature_read = 0;
			uint32_t hash_read      = 0;
			uint32_t payload_read   = 0;
			file.Read(cached_signature.data(), static_cast<uint32_t>(cached_signature.size()),
			          &signature_read);
			file.Read(&payload_hash, sizeof(payload_hash), &hash_read);
			file.Read(initial_data.data(), static_cast<uint32_t>(initial_data.size()),
			          &payload_read);
			file.Close();
			if (signature_read != cached_signature.size() || hash_read != sizeof(payload_hash) ||
			    payload_read != initial_data.size() || cached_signature != signature ||
			    XXH3_64bits(initial_data.data(), initial_data.size()) != payload_hash) {
				initial_data.clear();
				PipelineCacheLog(
				    "Vulkan pipeline cache: invalidating {} (driver or data mismatch)",
				    path);
			}
		} else {
			file.Close();
			PipelineCacheLog("Vulkan pipeline cache: invalidating {} (invalid file size)", path);
		}
	}

	vk::PipelineCacheCreateInfo create {};
	create.initialDataSize = initial_data.size();
	create.pInitialData    = initial_data.empty() ? nullptr : initial_data.data();
	auto result = m_graphics.device.createPipelineCache(&create, nullptr, &m_driver_cache);
	if (result != vk::Result::eSuccess && !initial_data.empty()) {
		PipelineCacheLog("Vulkan pipeline cache: driver rejected {} ({}); starting empty", path,
		                 vk::to_string(result));
		initial_data.clear();
		create.initialDataSize = 0;
		create.pInitialData    = nullptr;
		result = m_graphics.device.createPipelineCache(&create, nullptr, &m_driver_cache);
	}
	if (result != vk::Result::eSuccess) {
		PipelineCacheLog("Vulkan pipeline cache: disabled ({})", vk::to_string(result));
		m_driver_cache = nullptr;
		return;
	}
	if (!initial_data.empty()) {
		PipelineCacheLog("Vulkan pipeline cache: loaded {} bytes from {}", initial_data.size(),
		                 path);
	} else {
		PipelineCacheLog("Vulkan pipeline cache: initialized empty");
	}
#if defined(__ANDROID__) && defined(LUMEN_PS5_DIRECT_FEX)
	if (Lumen::Ps5::DirectPerformance::Get().async_pipeline_cache) {
		try {
			m_saved_driver_payload =
			    std::make_unique<DriverCacheCheckpoint::SavedPayload>(std::move(initial_data));
			m_driver_cache_worker = std::make_unique<DriverCacheCheckpoint::Worker>(
			    [this] { return SaveDriverCacheAsync(); }, DriverCacheSaveInterval);
		} catch (const std::exception& error) {
			// An optional checkpoint worker cannot make renderer startup fail.
			// With no worker, CheckpointDriverCache/Save retain the synchronous path.
			std::fprintf(stderr, "Vulkan pipeline cache: async unavailable: %s\n", error.what());
			m_saved_driver_payload.reset();
		}
	}
#endif
}

void PipelineCache::CheckpointDriverCache() {
	if (m_driver_cache == nullptr) {
		return;
	}
	if (m_driver_cache_worker) {
		m_driver_cache_worker->MarkDirty();
		return;
	}
	m_driver_cache_dirty = true;
	if (std::chrono::steady_clock::now() >= m_next_driver_cache_save) {
		Save();
	}
}

void PipelineCache::Save() {
	if (m_driver_cache_worker) {
		m_driver_cache_worker->Request();
		return;
	}
	if (m_driver_cache == nullptr || !m_driver_cache_dirty) {
		return;
	}
	m_next_driver_cache_save = std::chrono::steady_clock::now() + DriverCacheSaveInterval;

	size_t               size = 0;
	vk::Result           result;
	std::vector<uint8_t> payload;
	for (uint32_t attempt = 0; attempt < 3; attempt++) {
		size   = 0;
		result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, nullptr);
		if (result != vk::Result::eSuccess || size == 0 ||
		    size > std::numeric_limits<uint32_t>::max()) {
			break;
		}
		payload.resize(size);
		result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, payload.data());
		if (result != vk::Result::eIncomplete) {
			break;
		}
	}
	if (result != vk::Result::eSuccess || size == 0 ||
	    size > std::numeric_limits<uint32_t>::max()) {
		PipelineCacheLog("Vulkan pipeline cache: save failed ({}, {} bytes)",
		                 vk::to_string(result), size);
		return;
	}
	payload.resize(size);
	auto       prefix       = DriverCacheSignature(m_graphics.GetPhysicalDeviceProperties());
	const auto payload_hash = XXH3_64bits(payload.data(), payload.size());
	prefix.append(reinterpret_cast<const char*>(&payload_hash), sizeof(payload_hash));
	if (!Common::File::CreateDirectories(m_driver_cache_path.parent_path())) {
		PipelineCacheLog("Vulkan pipeline cache: failed to create cache directory");
		return;
	}
	auto temp_path = m_driver_cache_path;
	temp_path += ".tmp";
	Common::File file;
	uint32_t     prefix_written  = 0;
	uint32_t     payload_written = 0;
	if (file.Create(temp_path)) {
		file.Write(prefix.data(), static_cast<uint32_t>(prefix.size()), &prefix_written);
		file.Write(payload.data(), static_cast<uint32_t>(payload.size()), &payload_written);
	}
	const bool flushed = !file.IsInvalid() && file.Flush();
	file.Close();
	const bool written = prefix_written == prefix.size() && payload_written == payload.size() && flushed;
	std::error_code error;
	if (written) {
		std::filesystem::rename(temp_path, m_driver_cache_path, error);
	}
	if (!written || error) {
		PipelineCacheLog("Vulkan pipeline cache: failed to write {}",
		                 Common::PathToString(m_driver_cache_path));
		return;
	}
	PipelineCacheLog("Vulkan pipeline cache: saved {} bytes to {}", payload.size(),
	                 Common::PathToString(m_driver_cache_path));
	m_driver_cache_dirty = false;
}

bool PipelineCache::SaveDriverCacheAsync() noexcept {
	try {
		std::vector<uint8_t> payload;
		{
			// Both pipeline creation paths below take this same lock. The worker
			// never acquires the renderer mutex, avoiding a reversed lock order.
			std::lock_guard lock(m_driver_cache_mutex);
			size_t size = 0;
			vk::Result result = vk::Result::eIncomplete;
			for (uint32_t attempt = 0; attempt < 3; ++attempt) {
				size = 0;
				result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, nullptr);
				if (result != vk::Result::eSuccess || size == 0 ||
				    size > std::numeric_limits<uint32_t>::max()) {
					return false;
				}
				payload.resize(size);
				result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, payload.data());
				if (result != vk::Result::eIncomplete) {
					break;
				}
			}
			if (result != vk::Result::eSuccess || size == 0 || size > payload.size()) {
				return false;
			}
			payload.resize(size);
		}
		// The worker owns persistence state. Byte comparison, hashing and I/O all
		// happen after releasing the cache lock, so storage cannot stall a draw.
		return m_saved_driver_payload->Save(std::move(payload), [this](std::span<const uint8_t> data) {
			auto prefix = DriverCacheSignature(m_graphics.GetPhysicalDeviceProperties());
			const auto hash = XXH3_64bits(data.data(), data.size());
			prefix.append(reinterpret_cast<const char*>(&hash), sizeof(hash));
			if (!Common::File::CreateDirectories(m_driver_cache_path.parent_path())) {
				PipelineCacheLog("Vulkan pipeline cache: failed to create cache directory");
				return false;
			}
			auto temp_path = m_driver_cache_path;
			temp_path += ".tmp";
			Common::File file;
			uint32_t prefix_written = 0;
			uint32_t payload_written = 0;
			if (file.Create(temp_path)) {
				file.Write(prefix.data(), static_cast<uint32_t>(prefix.size()), &prefix_written);
				file.Write(data.data(), static_cast<uint32_t>(data.size()), &payload_written);
			}
			const bool flushed = !file.IsInvalid() && file.Flush();
			file.Close();
			const bool written = prefix_written == prefix.size() && payload_written == data.size() && flushed;
			std::error_code error;
			if (written) {
				std::filesystem::rename(temp_path, m_driver_cache_path, error);
			}
			if (!written || error) {
				PipelineCacheLog("Vulkan pipeline cache: failed to write {}",
				                 Common::PathToString(m_driver_cache_path));
				return false;
			}
			// Logging must not turn a committed rename into a failed checkpoint.
			return true;
		});
	} catch (const std::exception& error) {
		std::fprintf(stderr, "Vulkan pipeline cache: checkpoint exception: %s\n", error.what());
		return false;
	} catch (...) {
		std::fprintf(stderr, "Vulkan pipeline cache: checkpoint exception\n");
		return false;
	}
}

PipelineCache::GraphicsPrograms PipelineCache::GetGraphicsPrograms(
    const HW::VertexShaderInfo& vertex_regs, const HW::PixelShaderInfo& pixel_regs,
    const HW::ShaderRegisters& sh, const HW::Context& context, const HW::UserConfig& user_config,
    std::span<const Prospero::ColorComponentMapping, 8> target_export_mapping, bool pixel_active,
    std::array<ShaderVertexInputInfo, 3>& vertex_info, ShaderPixelInputInfo& pixel_info,
    std::span<const Prospero::TextureNumericClass> target_numeric_class, uint32_t rasterization_samples) {
	const bool tess_active = user_config.GetPrimType() == Prospero::PrimitiveType::kPatch;
	std::array<ShaderParams, 3> vertex_params;
	if (tess_active) {
		vertex_params = PrepareTessellationPrograms(vertex_regs, context, vertex_info);
	} else {
		vertex_params[0] = PrepareProgram(vertex_regs, context, user_config, vertex_info[0]);
	}
	const bool mesh_active = vertex_info[0].logical_stage == ShaderType::Mesh;
	const bool object_primitive_id = context.HasObjectPrimitiveIdOutput();
	if (object_primitive_id) {
		// CxObjectIdMode: register source plus a 32-bit pipelined primitive-ID addition.
		EXIT_NOT_IMPLEMENTED(sh.m_paClObjprimIdCntl != 2u || mesh_active || tess_active ||
		                     !pixel_active || (sh.m_vgtDrawPayloadCntl & 8u) == 0 ||
		                     user_config.GetPrimType() != Prospero::PrimitiveType::kTriList);
		const auto& target = context.GetRenderTarget(7);
		EXIT_NOT_IMPLEMENTED(Prospero::ResolveRenderTargetFormat(target.info.format,
		                                                       target.info.channel_type)
		                         .buffer_format != Prospero::BufferFormat::k32UInt);
	}
	if (mesh_active) {
		auto& mesh              = vertex_info[0].mesh;
		if (!m_graphics.mesh_shader_enabled) {
			const auto& shader = vertex_params[0];
			DumpShaderOriginal("ms", shader.hash, shader.code);
			if (!shader.back_code.empty()) {
				DumpShaderOriginal("ms_back", shader.hash, shader.back_code);
			}
			EXIT("mesh shader unavailable: hash=%016" PRIx64 " front=%zu back=%zu input=%u "
			     "fast_launch=%u wave=%u threads=%u input_vertices=%u input_primitives=%u "
			     "max_vertices=%u max_primitives=%u lds_bytes=%u\n",
			     shader.hash, shader.code.size_bytes(), shader.back_code.size_bytes(),
			     mesh.input_primitive, static_cast<uint32_t>(mesh.fast_launch), mesh.wave_size,
			     mesh.threads_num[0], mesh.vertices_per_group, mesh.primitives_per_group,
			     mesh.max_vertices, mesh.max_primitives, mesh.lds_size_dwords * 4u);
		}
		const auto& limits      = m_graphics.mesh_shader_properties;
		mesh.barycentric_limits = {
		    std::min(limits.maxMeshSharedMemorySize, limits.maxMeshPayloadAndSharedMemorySize),
		    std::min(limits.maxMeshOutputMemorySize, limits.maxMeshPayloadAndOutputMemorySize),
		    limits.maxMeshOutputComponents, limits.meshOutputPerVertexGranularity,
		    limits.meshOutputPerPrimitiveGranularity};
		const auto  logical_threads =
		    uint64_t(mesh.threads_num[0]) * mesh.threads_num[1] * mesh.threads_num[2];
		mesh.host_subgroup_size = m_graphics.SelectMeshSubgroupSize(mesh.wave_size, logical_threads);
		if (mesh.host_subgroup_size == 0u) {
			EXIT("mesh shader has no supported subgroup: guest_wave=%u threads=%" PRIu64
			     " default=%u max_invocations=%u max_size_x=%u\n",
			     mesh.wave_size, logical_threads, m_graphics.subgroup_size,
			     limits.maxMeshWorkGroupInvocations, limits.maxMeshWorkGroupSize[0]);
		}
		const auto host_threads = GraphicContext::MeshHostInvocationCount(
		    logical_threads, mesh.wave_size, mesh.host_subgroup_size);
		if (host_threads > limits.maxMeshWorkGroupInvocations ||
		    host_threads > limits.maxMeshWorkGroupSize[0] ||
		    mesh.max_vertices > limits.maxMeshOutputVertices ||
		    mesh.max_primitives > limits.maxMeshOutputPrimitives ||
		    mesh.lds_size_dwords * sizeof(uint32_t) > limits.maxMeshSharedMemorySize) {
			EXIT("mesh shader exceeds host limits: threads=%" PRIu64 " vertices=%u primitives=%u LDS=%u\n",
			     host_threads, mesh.max_vertices, mesh.max_primitives, mesh.lds_size_dwords);
		}
	}
	ShaderParams pixel_params;
	if (pixel_active) {
		pixel_params      = PrepareProgram(pixel_regs, sh, target_export_mapping, pixel_info);
		pixel_info.rasterization_samples = rasterization_samples;
		EXIT_IF(!target_numeric_class.empty() && target_numeric_class.size() != 8);
		if (!target_numeric_class.empty()) {
			for (uint32_t index = 0; index < 8; ++index) {
				if (pixel_info.target_output_mode[index] == 0) continue;
				const auto slot = ShaderPixelExportTarget(pixel_info.target_shader_mask, index);
				if (slot >= 8) continue;
				const auto type = target_numeric_class[slot];
				EXIT_IF(type != Prospero::TextureNumericClass::Float &&
				        type != Prospero::TextureNumericClass::Uint &&
				        type != Prospero::TextureNumericClass::Sint);
				pixel_info.target_numeric_class[index] = type;
			}
		}
		pixel_info.mesh_barycentric_fallback = mesh_active && m_graphics.barycentric_fallback_enabled;
		pixel_info.object_primitive_id = object_primitive_id;
		for (uint32_t export_index = 0; export_index < 8u; export_index++) {
			const auto slot = ShaderPixelExportTarget(pixel_info.target_shader_mask, export_index);
			if (slot >= 8u || pixel_info.target_output_mode[export_index] == 0u) continue;
			const auto& rt = context.GetRenderTarget(slot);
			const auto target_mask = render_target_mask_slot(context.GetRenderTargetMask(), slot);
			if (rt.base.addr == 0 || target_mask == 0u) continue;
			const auto format = Prospero::ResolveRenderTargetFormat(rt.info.format, rt.info.channel_type);
			if (format.buffer_format != Prospero::BufferFormat::k11_11_10UNorm) continue;
			const auto mapping = pixel_info.target_export_mapping[export_index];
			const auto shader_mask = render_target_mask_slot(pixel_info.target_shader_mask, slot);
			const bool blend = context.GetBlendControl(slot).enable && !rt.info.blend_bypass;
			if (blend || (mapping.ApplyMask(target_mask) & 7u) != 7u ||
			    (mapping.ApplyMask(shader_mask) & 7u) != 7u ||
			    pixel_info.target_output_mode[export_index] != 9u) {
				EXIT("unsupported packed UNorm render-target export: slot=%u export=%u mode=%u "
				     "target_mask=0x%x shader_mask=0x%x mapping=0x%02x blend=%u\n",
				     slot, export_index, pixel_info.target_output_mode[export_index], target_mask,
				     shader_mask, mapping.packed, static_cast<uint32_t>(blend));
			}
			pixel_info.target_packed_unorm_mask |= 1u << export_index;
			pixel_info.target_numeric_class[export_index] = Prospero::TextureNumericClass::Uint;
			pixel_info.target_round_mode |= static_cast<uint8_t>(rt.info.round_mode) << export_index;
		}
		if (!mesh_active && !tess_active && Prospero::IsRectList(user_config.GetPrimType())) {
			pixel_info.parameter_mode = ShaderPixelParameterMode::Rectangle;
		} else if (context.GetModeControl().provoking_vtx_last) {
			pixel_info.parameter_mode = ShaderPixelParameterMode::LastVertex;
		} else {
			pixel_info.parameter_mode = ShaderPixelParameterMode::FirstVertex;
		}
		const auto& blend = context.GetBlendControl(0);
		pixel_info.dual_source_blending =
		    blend.enable && !context.GetRenderTarget(0).info.blend_bypass &&
		    (BlendFactorIsDualSource(blend.color_srcblend) ||
		     BlendFactorIsDualSource(blend.color_destblend) ||
		     (blend.separate_alpha_blend && (BlendFactorIsDualSource(blend.alpha_srcblend) ||
		                                     BlendFactorIsDualSource(blend.alpha_destblend))));
		if (pixel_info.dual_source_blending) {
			// MRT1 supplies the second blend source for target 0.
			pixel_info.target_output_mode[1]    = pixel_info.target_output_mode[0];
			pixel_info.target_numeric_class[1]  = pixel_info.target_numeric_class[0];
			pixel_info.target_export_mapping[1] = pixel_info.target_export_mapping[0];
		} else if (blend.enable && !context.GetRenderTarget(0).info.blend_bypass &&
		           pixel_info.target_output_mode[0] != 0 &&
		           pixel_info.target_numeric_class[0] == Prospero::TextureNumericClass::Float &&
		           std::all_of(std::begin(pixel_info.target_output_mode) + 1,
		                       std::end(pixel_info.target_output_mode),
		                       [](uint8_t mode) { return mode == 0; })) {
			switch (ClassifyBlendMapping(blend, pixel_info.target_export_mapping[0])) {
				case BlendMappingSupport::SourceAlpha:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlpha;
					break;
				case BlendMappingSupport::SourceAlphaOne:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlphaOne;
					break;
				case BlendMappingSupport::SourceAlphaZero:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlphaZero;
					break;
				default: break;
			}
			if (pixel_info.alpha_blend_source != ShaderAlphaBlendSource::None) {
				pixel_info.dual_source_blending     = true;
				pixel_info.target_output_mode[1]    = pixel_info.target_output_mode[0];
				pixel_info.target_numeric_class[1]  = pixel_info.target_numeric_class[0];
				pixel_info.target_export_mapping[1] = {};
			}
		}
	}
	if (context.GetClipControl().clip_disable) {
		const auto& viewport = context.GetScreenViewport().viewports[0];
		const auto& limits   = m_graphics.GetPhysicalDeviceProperties().limits;
		auto&       clip     = vertex_info[tess_active ? 2u : 0u].clip_space;
		clip.scale[0]        = viewport.xscale;
		clip.scale[1]        = viewport.yscale;
		clip.offset[0]       = viewport.xoffset;
		clip.offset[1]       = viewport.yoffset;
		clip.half_extent[0] =
		    static_cast<float>(std::min(limits.maxViewportDimensions[0], 16384u)) * 0.5f;
		clip.half_extent[1] =
		    static_cast<float>(std::min(limits.maxViewportDimensions[1], 16384u)) * 0.5f;
		clip.enabled = true;
	}
	uint32_t push_data_cursor = ShaderRecompiler::IR::PushData::GraphicsDrawDwords(
	    mesh_active, object_primitive_id);
	GraphicsPrograms  result;
	if (pixel_active) {
		result.pixel = m_program_cache->Get(pixel_params, pixel_info, push_data_cursor);
		if (mesh_active) {
			vertex_info[0].mesh.barycentric_fallback = result.pixel.mesh_barycentric_fallback;
		}
	}
	for (uint32_t i = 0; i < (tess_active ? 3u : 1u); i++) {
		result.vertex[i] = m_program_cache->Get(vertex_params[i], vertex_info[i], push_data_cursor);
	}
	return result;
}

ShaderProgram PipelineCache::GetComputeProgram(const HW::ComputeShaderInfo& regs,
                                               const HW::ShaderRegisters&   sh,
                                               ShaderComputeInputInfo&      input_info) {
	input_info.host_subgroup_size = SubgroupPolicy::ComputeHostWidth(
	    m_graphics.subgroup_size, m_graphics.SupportsComputeWave64());
	if (input_info.host_subgroup_size == 0u) {
		EXIT("PS5_COMPUTE_SUBGROUP_DENIED native_width=%u\n", m_graphics.subgroup_size);
	}
	const auto        params      = PrepareProgram(regs, sh, input_info);
	input_info.lds_storage = input_info.lds_size_dwords * 4u >
	    m_graphics.GetPhysicalDeviceProperties().limits.maxComputeSharedMemorySize;
	uint32_t          push_data_cursor = 0;
	const auto module = m_program_cache->Get(params, input_info, push_data_cursor);
	// A graphics queue module can also serve async compute unless it consumed HW_ID2.
	EXIT_NOT_IMPLEMENTED(module && input_info.async_compute && input_info.stage.program->info.reads_queue_id);
	return module;
}

bool PipelineStaticParameters::operator==(const PipelineStaticParameters& other) const noexcept {
	return std::memcmp(this, &other, sizeof(*this)) == 0;
}

PipelineCache::Pipeline& PipelineCache::GetGraphicsPipeline(
    std::span<const RenderColorInfo> colors, const RenderDepthInfo& depth,
    std::span<const ShaderVertexInputInfo> vertex_info, CommandBuffer& command,
    const ShaderPixelInputInfo* ps_input_info, vk::PrimitiveTopology topology,
    bool primitive_restart_enable, const GraphicsPrograms& programs) {
	const auto& vs_input_info  = vertex_info.front();
	const auto& vertex_program = programs.vertex[0];
	const auto& pixel_program  = programs.pixel;
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Gfx)", profiler::colors::DeepOrangeA200);

	EXIT_IF(colors.size() > RENDER_COLOR_ATTACHMENTS_MAX);
	EXIT_IF(!vertex_program);
	const bool ps_active = ps_input_info != nullptr;
	EXIT_IF(ps_active && !pixel_program);
	const auto color_count = static_cast<uint32_t>(colors.size());

	auto&             ctx = command.GetRegisters();

	const HW::ModeControl& mc = ctx.GetModeControl();

	const auto vs_id = vertex_program.id;
	const auto ps_id = ps_active ? pixel_program.id : 0;

	GraphicsPipelineKey key {};
	for (uint32_t i = 0; i < programs.vertex.size(); i++) {
		key.vertex_shader_ids[i] = programs.vertex[i].id;
	}
	key.ps_shader_id            = ps_id;
	auto& static_params         = key.static_params;
	auto& rendering             = key.rendering;
	rendering.color_count       = 0;
	uint32_t attachment_samples = 0;
	for (uint32_t i = 0; i < color_count; i++) {
		const auto slot = colors[i].target_slot;
		EXIT_IF(slot >= RENDER_COLOR_ATTACHMENTS_MAX);
		rendering.color_count = std::max(rendering.color_count, slot + 1);
		EXIT_IF(!colors[i].image_id || colors[i].desc.view_info.format == vk::Format::eUndefined);
		static_params.color_mask[slot] = colors[i].export_mapping.ApplyMask(
		    render_target_mask_slot(ctx.GetRenderTargetMask(), colors[i].target_slot));
		if (colors[i].desc.info.guest_format == Prospero::BufferFormat::k11_11_10UNorm) {
			static_params.color_mask[slot] = 1u;
		}
		rendering.color_formats[slot] = colors[i].desc.view_info.format;
		if (ps_input_info != nullptr) {
			const auto native_class = TextureRenderTargetNumericClass(rendering.color_formats[slot]);
			EXIT_IF(native_class == Prospero::TextureNumericClass::Unsupported);
			for (uint32_t index = 0; index < 8; ++index) {
				const auto target = ps_input_info->dual_source_blending && index == 1
				                        ? 0u : ShaderPixelExportTarget(ps_input_info->target_shader_mask, index);
				if (target == slot && ps_input_info->target_output_mode[index] != 0 &&
				    ps_input_info->target_numeric_class[index] != native_class) {
					EXIT("fragment export class does not match native color attachment %u\n", slot);
				}
			}
		}
		if (attachment_samples == 0) {
			attachment_samples = colors[i].desc.info.samples;
		} else if (attachment_samples != colors[i].desc.info.samples) {
			EXIT("mixed color attachment sample counts are unsupported: %u and %u\n",
			     attachment_samples, colors[i].desc.info.samples);
		}
		const auto& rt                        = ctx.GetRenderTarget(colors[i].target_slot);
		const auto& bc                        = ctx.GetBlendControl(colors[i].target_slot);
		auto alpha_source = ShaderAlphaBlendSource::None;
		if (slot == 0 && ps_input_info != nullptr) {
			alpha_source = ps_input_info->alpha_blend_source;
		}
		static_params.blend_enable[slot] = bc.enable && !rt.info.blend_bypass;
		if (static_params.blend_enable[slot] && alpha_source == ShaderAlphaBlendSource::None &&
		    ClassifyBlendMapping(bc, colors[i].export_mapping) != BlendMappingSupport::Direct) {
			static_params.blend_enable[slot] = false;
			static std::atomic_bool warned = false;
			if (!warned.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "Warning: blending disabled for unsupported color mapping "
				    "(slot={} mapping=0x{:02x} color={}/{} alpha={}/{} separate={}).\n",
				    slot, colors[i].export_mapping.packed, bc.color_srcblend, bc.color_destblend,
				    bc.alpha_srcblend, bc.alpha_destblend, bc.separate_alpha_blend ? 1 : 0));
			}
		}
		if (static_params.blend_enable[slot]) {
			auto blend = bc;
			switch (alpha_source) {
				case ShaderAlphaBlendSource::SourceAlpha:
					blend.color_srcblend  = RemapSourceAlphaFactor(blend.color_srcblend);
					blend.color_destblend = RemapSourceAlphaFactor(blend.color_destblend);
					blend.separate_alpha_blend = false;
					break;
				case ShaderAlphaBlendSource::SourceAlphaOne:
				case ShaderAlphaBlendSource::SourceAlphaZero:
					// The second source carries the mapped source factor; its alpha stays logical Sa.
					blend.color_srcblend = static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Color);
					blend.color_destblend =
					    static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Alpha);
					blend.separate_alpha_blend = false;
					break;
				case ShaderAlphaBlendSource::None: break;
			}
			static_params.color_srcblend[slot]       = blend.color_srcblend;
			static_params.color_comb_fcn[slot]       = blend.color_comb_fcn;
			static_params.color_destblend[slot]      = blend.color_destblend;
			static_params.separate_alpha_blend[slot] = blend.separate_alpha_blend;
			if (blend.separate_alpha_blend) {
				static_params.alpha_srcblend[slot]  = blend.alpha_srcblend;
				static_params.alpha_comb_fcn[slot]  = blend.alpha_comb_fcn;
				static_params.alpha_destblend[slot] = blend.alpha_destblend;
			}
		}
	}
	const bool with_depth =
	    depth.desc.view_info.format != vk::Format::eUndefined && static_cast<bool>(depth.image_id);
	if (with_depth) {
		const auto aspects       = ImageViewOps::DepthAspectMask(depth.desc.view_info.format);
		rendering.depth_format   = aspects & vk::ImageAspectFlagBits::eDepth
		                               ? depth.desc.view_info.format
		                               : vk::Format::eUndefined;
		rendering.stencil_format = aspects & vk::ImageAspectFlagBits::eStencil
		                               ? depth.desc.view_info.format
		                               : vk::Format::eUndefined;
		if (attachment_samples == 0) {
			attachment_samples = depth.desc.info.samples;
		} else if (attachment_samples != depth.desc.info.samples) {
			EXIT("mixed color/depth sample counts are unsupported: %u and %u\n", attachment_samples,
			     depth.desc.info.samples);
		}
	}
	if (color_count == 0 && !with_depth) {
		attachment_samples = render_sample_count(ctx.GetAaConfig().msaa_num_samples);
		EXIT_IF(!static_cast<bool>(
		    m_graphics.GetPhysicalDeviceProperties().limits.framebufferNoAttachmentsSampleCounts &
		    vulkan_sample_count(attachment_samples)));
	}
	EXIT_IF(attachment_samples == 0 ||
	        vulkan_sample_count(attachment_samples) == vk::SampleCountFlagBits {});

	if (ps_active && ps_input_info->rasterization_samples != 0 &&
	    ps_input_info->rasterization_samples != attachment_samples) {
		EXIT("fragment rasterization sample specialization disagrees with attachments: %u and %u\n",
		     ps_input_info->rasterization_samples, attachment_samples);
	}

	if (ps_active && depth.depth_test_enable && ps_input_info->ps_execute_on_noop) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 16) {
			LOGF("Pipeline: temporary: accepting EXEC_ON_NOOP with depth test enabled\n");
		}
	}

	const auto& clip_control               = ctx.GetClipControl();
	static_params.negative_one_to_one      = !clip_control.dx_clip_space;
	static_params.depth_clip_enable        = clip_control.IsZClipEnabled();
	static_params.topology                 = topology;
	static_params.primitive_restart_enable = primitive_restart_enable;
	static_params.samples                  = attachment_samples;
	static_params.sample_shading_enable =
	    ps_active && attachment_samples > 1 && ps_input_info->ps_sample_shading;
	if (static_params.sample_shading_enable && !m_graphics.sample_rate_shading_enabled) {
		EXIT("Pipeline: sample-rate shading is required but unsupported by the host\n");
	}
	const bool rect_list = Prospero::IsRectList(command.GetUserConfig().GetPrimType());
	static_params.provoking_vtx_last = mc.provoking_vtx_last;
	static_params.polygon_mode =
	    ResolvePolygonMode(mc, !rect_list && mc.cull_front, !rect_list && mc.cull_back);
	if (static_params.polygon_mode != vk::PolygonMode::eFill && !m_graphics.fill_mode_non_solid_enabled) {
		EXIT("Pipeline: non-solid polygon mode is required but unsupported by the host\n");
	}
	if (topology == vk::PrimitiveTopology::ePointList && !m_graphics.large_points_enabled &&
	    std::ranges::any_of(vs_input_info.stage.program->info.outputs, [](const auto& output) {
		    return output.kind == ShaderRecompiler::IR::StageOutputKind::PointSize;
	    })) {
		EXIT("Pipeline: programmable point size is required but unsupported by the host\n");
	}


	if (vs_input_info.stage.program->stage != ShaderType::Mesh) {
		EXIT_IF(vs_input_info.buffers_num < 0 ||
		        vs_input_info.buffers_num > ShaderVertexInputInfo::RES_MAX ||
		        vs_input_info.resources_num < 0 ||
		        vs_input_info.resources_num > ShaderVertexInputInfo::RES_MAX);
		key.vertex_input.binding_count   = static_cast<uint8_t>(vs_input_info.buffers_num);
		key.vertex_input.attribute_count = static_cast<uint8_t>(vs_input_info.resources_num);
		for (int binding = 0; binding < vs_input_info.buffers_num; binding++) {
			const auto& buffer = vs_input_info.buffers[binding];
			key.vertex_input.bindings[binding] = {.stride   = buffer.stride,
			                                      .instance = buffer.fetch_index != 0};
		}
		for (int attribute = 0; attribute < vs_input_info.resources_num; attribute++) {
			const auto binding = vs_input_info.resources_dst[attribute].buffer_index;
			EXIT_IF(binding < 0 || binding >= vs_input_info.buffers_num);
			key.vertex_input.attributes[attribute] = {
			    .format = vs_input_info.resources[attribute].RawFormat(),
			    .offset = static_cast<uint32_t>(vs_input_info.resources[attribute].Base48() -
			                                    vs_input_info.buffers[binding].addr),
			    .binding = static_cast<uint8_t>(binding),
			};
		}
	}

	if (auto iter = m_graphics_pipelines.find(key); iter != m_graphics_pipelines.end()) {
		return *iter->second;
	}

	if (Config::GetShaderLogDirection() == Config::LogDirection::File) {
		// One creation-state snapshot per unique pipeline, never a per-draw log.
		// Addresses/extents describe its first use; they are not part of the key.
		static std::atomic_uint capture_count {0};
		const auto capture_id = capture_count.fetch_add(1, std::memory_order_relaxed);
		constexpr uint32_t CaptureLimit = 4096;
		if (capture_id < CaptureLimit) {
			std::string text = fmt::format(
			    "PipelineCaptureV1 id={} vs_id={} vs_hash=0x{:016x} ps_id={} ps_hash=0x{:016x} "
			    "topology={} samples={} colors={} target_mask=0x{:08x} "
			    "restart={} provoking_last={}\n",
			    capture_id, vs_id, vs_input_info.stage.program->shader_hash, ps_id,
			    ps_active ? ps_input_info->stage.program->shader_hash : 0u,
			    static_cast<uint32_t>(topology), attachment_samples, color_count,
			    ctx.GetRenderTargetMask(), primitive_restart_enable, static_params.provoking_vtx_last);
			for (const auto& color: colors) {
				const auto slot = color.target_slot;
				const auto& rt = ctx.GetRenderTarget(slot);
				const auto& blend = ctx.GetBlendControl(slot);
				const auto& info = color.desc.info;
				text += fmt::format(
				    "color slot={} address=0x{:x} extent={}x{} guest_format={} host_format={} "
				    "mapping=0x{:02x} mask=0x{:x} guest_blend={} bypass={} src={} dst={} op={} "
				    "separate={} alpha_src={} alpha_dst={} alpha_op={} host_blend={} "
				    "host_src={} host_dst={} host_op={} host_separate={} "
				    "host_alpha_src={} host_alpha_dst={} host_alpha_op={}\n",
				    slot, info.data.address, info.extent.width, info.extent.height,
				    static_cast<uint32_t>(info.guest_format),
				    static_cast<uint32_t>(color.desc.view_info.format), color.export_mapping.packed,
				    static_params.color_mask[slot], blend.enable, rt.info.blend_bypass,
				    blend.color_srcblend, blend.color_destblend, blend.color_comb_fcn,
				    blend.separate_alpha_blend, blend.alpha_srcblend, blend.alpha_destblend,
				    blend.alpha_comb_fcn, static_params.blend_enable[slot],
				    static_params.color_srcblend[slot], static_params.color_destblend[slot],
				    static_params.color_comb_fcn[slot], static_params.separate_alpha_blend[slot],
				    static_params.alpha_srcblend[slot], static_params.alpha_destblend[slot],
				    static_params.alpha_comb_fcn[slot]);
			}
			WriteCaptureText(Config::GetShaderLogFolder() / "pipelines" /
			                     fmt::format("{:04d}.txt", capture_id), text);
			LOGF("PipelineCaptureV1 id=%u vs_id=%" PRIu64 " ps_id=%" PRIu64 "\n",
			     capture_id, vs_id, ps_id);
		} else if (capture_id == CaptureLimit) {
			LOGF("PipelineCaptureV1 limit=%u reached\n", CaptureLimit);
		}
	}

	if (graphics_debug_dump_enabled()) {
		ShaderDbgDumpInputInfo(vs_input_info);
		if (ps_active) {
			ShaderDbgDumpInputInfo(*ps_input_info);
		}
		LOGF("PipelineTrace: shader modules VS=%" PRIu64 " module=%p PS=%" PRIu64 " module=%p\n",
		     vs_id, static_cast<void*>(vertex_program.module), ps_id,
		     static_cast<void*>(pixel_program.module));
	}

	auto cached = std::make_unique<Pipeline>();
	LogPipelineTrace("CreatePipelineInternal begin", vs_id, ps_id);
	{
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::PipelinesCreated,
		                                         Common::DebugCounters::Counter::PipelineCreateNs,
		                                         Common::DebugCounters::Peak::PipelineCreateNs);
		std::unique_lock cache_lock(m_driver_cache_mutex, std::defer_lock);
		if (m_driver_cache_worker) {
			cache_lock.lock();
		}
		CreatePipelineInternal(m_graphics, *cached, rendering, key.vertex_input, vertex_info,
		                       ps_input_info, programs, static_params, m_driver_cache);
	}
	LogPipelineTrace("CreatePipelineInternal done", vs_id, ps_id);

	EXIT_NOT_IMPLEMENTED(cached->pipeline == nullptr);
	EXIT_NOT_IMPLEMENTED(cached->pipeline_layout == nullptr);

	auto [iter, inserted] = m_graphics_pipelines.emplace(std::move(key), std::move(cached));
	EXIT_IF(!inserted);
	CheckpointDriverCache();

	return *iter->second;
}

PipelineCache::Pipeline&
PipelineCache::GetComputePipeline(const ShaderComputeInputInfo& input_info,
                                  const ShaderProgram&          compute_program) {
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Compute)", profiler::colors::RedA100);

	EXIT_IF(!compute_program);

	if (auto iter = m_compute_pipelines.find(compute_program.id);
	    iter != m_compute_pipelines.end()) {
		return *iter->second;
	}

	if (graphics_debug_dump_enabled()) {
		ShaderDbgDumpInputInfo(input_info);
	}

	auto cached = std::make_unique<Pipeline>();
	{
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::PipelinesCreated,
		                                         Common::DebugCounters::Counter::PipelineCreateNs,
		                                         Common::DebugCounters::Peak::PipelineCreateNs);
		std::unique_lock cache_lock(m_driver_cache_mutex, std::defer_lock);
		if (m_driver_cache_worker) {
			cache_lock.lock();
		}
		CreatePipelineInternal(m_graphics, *cached, input_info, compute_program.module,
		                       m_driver_cache);
	}

	EXIT_NOT_IMPLEMENTED(cached->pipeline == nullptr);
	EXIT_NOT_IMPLEMENTED(cached->pipeline_layout == nullptr);

	auto [iter, inserted] = m_compute_pipelines.emplace(compute_program.id, std::move(cached));
	EXIT_IF(!inserted);
	CheckpointDriverCache();

	return *iter->second;
}
} // namespace Libs::Graphics
