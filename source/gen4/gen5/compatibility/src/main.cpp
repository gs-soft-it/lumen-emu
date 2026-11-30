// This entry point is shared by the direct and compatibility builds. Resolve
// engine headers through the selected CMake include root, never this file's
// compatibility/src directory: RunOptions and ConfigOptions must match Run().
#include <common/archive.h>
#include <common/common.h>
#include <common/dateTime.h>
#include <common/debug.h>
#include <common/file.h>
#include <common/stringUtils.h>
#include <common/threads.h>
#include <common/virtualMemory.h>
#include <emulator.h>
#if defined(LUMEN_PS5_FEXCORE)
#include <GuestCpuRuntime.h>
#if !defined(LUMEN_PS5_DIRECT_FEX)
#include <loader/gameCache.h>
#endif
#include <loader/guestExecution.h>
#endif
#include <kytyGitVersion.h>

#include <charconv>
#include <cstdio>
#include <filesystem>
#include <string_view>
#include <vector>
#include <fmt/format.h>
#include <magic_enum.hpp>
#include "gen4/gen5/desktop/ManagedLaunch.h"

using namespace Common;
using namespace Emulator;

static std::string GetBuildString() {
	Date date = Date::FromMacros(std::string(__DATE__));

#if KYTY_BUILD == KYTY_BUILD_DEBUG
	std::string type = "Debug";
#elif KYTY_BUILD == KYTY_BUILD_RELEASE
	std::string type = "Release";
#else
	std::string type = "????";
#endif

	std::string compiler = Debug::GetCompiler() + "-" + Debug::GetLinker();

	std::string str =
	    fmt::format("{}, {}, ver = {}, git = {}, date = {}", type.c_str(), compiler.c_str(),
	                KYTY_VERSION, KYTY_GIT_VERSION, date.ToString().c_str());

	return str;
}

static void PrintUsage() {
	::printf("%s\n", GetBuildString().c_str());
#if defined(LUMEN_PS5_NATIVE_METAL)
	::printf("Graphics backend: native Metal.\n");
#endif
#if defined(LUMEN_PS5_DIRECT_FEX)
	::printf("kyty_emulator --game <extracted-root> [options]\n\n");
	::printf("Runtime data is relative to the working directory; use a separate directory for isolated runs.\n\n");
#else
	::printf("kyty_emulator --game <dir|elf|zar> [options]\n\n");
#endif
	::printf("Options:\n");
#if defined(LUMEN_PS5_DIRECT_FEX)
	::printf("  --cpu-translator fex                Direct FEX is the only CPU provider in this build.\n");
#elif defined(LUMEN_PS5_FEXCORE)
	::printf("  --cpu-translator <fex|qemu-tcg>       CPU provider for this session. Current: %s.\n",
	         Lumen::GuestCpu::ProviderName());
#endif
#if defined(LUMEN_PS5_DIRECT_FEX)
	::printf("  --game <extracted-root>             Extracted game directory containing eboot.bin.\n");
#else
	::printf("  --game <dir|elf|zar>                 Game directory, ELF, or ZArchive to load.\n");
#endif
	::printf("  --game-patch <json>                  ETAHen cheat file.\n");
	::printf("  --upstream-import-fallback           Use zero-return fallback for unresolved function imports.\n"
	         "                                       Explicit function/PLT imports only; default: strict.\n");
	::printf("  --screen-width <num>                 Window width. Default: 1280.\n");
	::printf("  --screen-height <num>                Window height. Default: 720.\n");
	::printf(
	    "  --user-name <name>                   Local user name (1-16 bytes). Default: Kyty.\n");
	::printf("  --user-id <num>                      Local user ID. Default: %d.\n",
	         Config::DEFAULT_USER_ID);
	::printf("  --mic <name>                        Capture from this microphone; omit for silence.\n");
	::printf("  --controller-color <#RRGGBB>        Override the controller lightbar color.\n");
	::printf(
	    "  --present-mode <value>               Fifo, Mailbox, or Immediate. Default: Mailbox.\n");
#if defined(LUMEN_PS5_NATIVE_METAL)
	::printf("  --gpu <index>                        Metal device index. Default: auto.\n");
#else
	::printf("  --gpu <index>                        Vulkan physical device index. Default: auto.\n");
#endif
	::printf("  --fullscreen                         Run in borderless desktop fullscreen.\n");
	::printf("  --vr                                 Enable the virtual VR headset.\n");
	::printf("  --amd-cpu                            Apply AMD CPU instruction patches.\n");
	::printf("  --vblank-frequency <num>             Virtual vblank frequency. Default: 60.\n");
	::printf("  --console-language <0-29>            Console language. Default: 1 (English US).\n");
#if !defined(LUMEN_PS5_NATIVE_METAL)
	::printf("  --vulkan-validation <true|false>     Enable Vulkan validation.\n");
	::printf("  --gpu-assisted-validation <t|f>      Bounds-check shader accesses on the GPU.\n"
	         "                                       Implies --vulkan-validation; very slow.\n");
#endif
	::printf("  --shader-validation <true|false>     Enable shader validation.\n");
	::printf("  --tessellation                      Draw tessellation patches; skipped by default.\n");
	::printf("  --shader-optimization-type <value>   None, Size, or Performance.\n");
	::printf("  --shader-log-direction <value>       Silent, Console, or File.\n");
	::printf("  --shader-log-folder <path>           Shader log output folder.\n");
	::printf("  --command-buffer-dump <true|false>   Enable command buffer dumps.\n");
	::printf("  --command-buffer-dump-folder <path>  Command buffer dump folder.\n");
	::printf("  --graphics-debug-dump <true|false>   Enable graphics debug dumps.\n");
	::printf("  --printf-direction <value>           Silent, Console, or File.\n");
	::printf("  --printf-output-file <path>          Guest printf output file.\n");
	::printf("  --profile                            Enable the Tracy profiler.\n");
	::printf("  --spirv-debug-printf <true|false>    Enable SPIR-V debug printf.\n");
	::printf(
	    "  --readback-linear-images <true|false> Read back writable linear images on submit.\n");
	::printf("  --playgo-hack                       Use the supplied PlayGo stub fallback.\n");
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	::printf("  --redzone                            Protect the guest SysV red zone.\n");
#endif
	::printf("  --keymap <Control=Input>             DualSense mapping; may be repeated.\n");
#if !defined(LUMEN_PS5_NATIVE_METAL)
	::printf("  --rd                                 Enable RenderDoc capture.\n");
#endif
}

static bool NextArg(int argc, char* argv[], int& index, std::string& out) {
	if (index + 1 >= argc) {
		return false;
	}

	index++;
	out = argv[index];
	return true;
}

static bool ParseBool(const std::string& value, bool& out) {
	if (Common::EqualNoCase(value, "true") || value == "1" || Common::EqualNoCase(value, "yes") ||
	    Common::EqualNoCase(value, "on")) {
		out = true;
		return true;
	}

	if (Common::EqualNoCase(value, "false") || value == "0" || Common::EqualNoCase(value, "no") ||
	    Common::EqualNoCase(value, "off")) {
		out = false;
		return true;
	}

	return false;
}

template <typename E>
static bool ParseEnum(const std::string& value, E& out) {
	auto enum_value = magic_enum::enum_cast<E>(value.c_str());
	if (!enum_value.has_value()) {
		return false;
	}

	out = enum_value.value();
	return true;
}

static bool ParseConsoleLanguage(const std::string& value, uint32_t& out) {
	uint32_t language = 0;
	auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), language);
	if (error != std::errc {} || end != value.data() + value.size() ||
	    language > Config::MAX_CONSOLE_LANGUAGE) {
		return false;
	}
	out = language;
	return true;
}

static bool ParseUint32(const std::string& value, uint32_t& out) {
	uint32_t number   = 0;
	auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
	if (error != std::errc {} || end != value.data() + value.size()) {
		return false;
	}
	out = number;
	return true;
}

static bool ParseControllerColor(const std::string& value, Config::ControllerColor& out) {
	if (value.size() != 7 || value[0] != '#') {
		return false;
	}
	uint32_t rgb = 0;
	auto [end, error] = std::from_chars(value.data() + 1, value.data() + value.size(), rgb, 16);
	if (error != std::errc {} || end != value.data() + value.size()) {
		return false;
	}
	out = {static_cast<uint8_t>(rgb >> 16), static_cast<uint8_t>(rgb >> 8),
	       static_cast<uint8_t>(rgb)};
	return true;
}

static bool ParseInt32(const std::string& value, int32_t& out) {
	int32_t number    = 0;
	auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
	if (error != std::errc {} || end != value.data() + value.size()) {
		return false;
	}
	out = number;
	return true;
}

static bool ParseUserId(const std::string& value, int32_t& out) {
	int32_t user_id   = 0;
	auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), user_id);
	if (error != std::errc {} || end != value.data() + value.size() ||
	    !Config::IsConfiguredUserIdValid(user_id)) {
		return false;
	}
	out = user_id;
	return true;
}

static bool ParseArgs(int argc, char* argv[], RunOptions& options, bool& show_help,
                      Lumen::Gen5::Desktop::Launch* managed = nullptr) {
	show_help = false;
#if defined(LUMEN_PS5_FEXCORE)
	bool cpu_translator_seen = false;
#endif

	for (int i = 1; i < argc; i++) {
		std::string arg = std::string(argv[i]);
		std::string value;

		if (arg == "--help" || arg == "-h") {
			show_help = true;
			continue;
		}

		if (arg == "--rd") {
#if defined(LUMEN_PS5_NATIVE_METAL)
			::printf("RenderDoc capture is unavailable with the native Metal backend.\n");
			return false;
#endif
			options.config.renderdoc_enabled = true;
			continue;
		}

		if (arg == "--fullscreen") {
			options.config.fullscreen_enabled = true;
			continue;
		}

		if (arg == "--vr") {
			options.config.vr_enabled = true;
			continue;
		}

		if (arg == "--amd-cpu") {
			options.config.amd_cpu_enabled = true;
			continue;
		}

		if (arg == "--playgo-hack") {
			options.config.playgo_hack_enabled = true;
			continue;
		}

		if (arg == "--upstream-import-fallback") {
			options.upstream_import_fallback = true;
			continue;
		}

		if (arg == "--tessellation") {
			options.config.tessellation_enabled = true;
			continue;
		}

		if (arg == "--profile") {
			options.config.profiler_enabled = true;
			continue;
		}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		if (arg == "--redzone") {
			options.config.red_zone_protection_enabled = true;
			continue;
		}
#endif

		if (!arg.starts_with("--")) {
			::printf("game input must be provided with --game\n");
			return false;
		}

		if (!NextArg(argc, argv, i, value)) {
			::printf("missing value for %s\n", arg.c_str());
			return false;
		}

#if defined(__APPLE__) && defined(LUMEN_PS5_DIRECT_FEX) && !defined(LUMEN_IOS_FEX_MODULE)
		if (arg == "--eboot-sha256" || arg == "--param-sha256" || arg == "--event-token") {
			if (managed == nullptr || !managed->Set(arg, value)) {
				std::printf("invalid or repeated managed launch option: %s\n", arg.c_str());
				return false;
			}
			continue;
		}
#endif
		if (arg == "--cpu-translator") {
#if defined(LUMEN_PS5_FEXCORE)
			if (cpu_translator_seen) {
				::printf("--cpu-translator can only be specified once\n");
				return false;
			}
			cpu_translator_seen = true;
			const auto selected = Lumen::GuestCpu::Select(value.c_str());
			if (selected != Lumen::GuestCpu::SelectionResult::Selected) {
				::printf("CPU translator selection rejected: %s (code=%u)\n", value.c_str(),
				         static_cast<unsigned>(selected));
				return false;
			}
#else
			::printf("CPU translator selection is unavailable in this native build\n");
			return false;
#endif
		} else if (arg == "--game") {
			if (!options.app0_dir.empty()) {
				::printf("--game can only be specified once\n");
				return false;
			}

			value           = Common::FixFilenameSlash(value);
			const auto path = Common::PathFromUtf8(value);

#if defined(LUMEN_PS5_DIRECT_FEX)
			std::error_code error;
			const auto root = std::filesystem::canonical(path, error);
			if (error || !std::filesystem::is_directory(root, error) || error ||
			    !std::filesystem::is_regular_file(root / "eboot.bin", error) || error) {
				::printf("--game must point to an extracted directory containing eboot.bin: %s\n",
				         value.c_str());
				return false;
			}
			options.app0_dir = root;
			options.elf = "/app0/eboot.bin";
#else
			if (Common::File::IsDirectoryExisting(path)) {
				options.app0_dir = path;
				options.elf      = "/app0/eboot.bin";
			} else if (Common::IsSupportedArchive(path) && Common::File::IsFileExisting(path)) {
				const auto root = Common::MakeArchivePath(path);
				if (!Common::File::IsFileExisting(root / "eboot.bin")) {
					::printf("Archive does not contain eboot.bin: %s\n", value.c_str());
					return false;
				}
				options.app0_dir = root;
				options.elf      = "/app0/eboot.bin";
			} else if (Common::File::IsFileExisting(path)) {
				options.app0_dir = path.parent_path();

				if (options.app0_dir.empty()) {
					options.app0_dir = ".";
				}

				options.elf = std::filesystem::path("/app0") / path.filename();
			} else {
				::printf("--game must point to an existing directory, ELF, or archive: %s\n",
				         value.c_str());
				return false;
			}
#endif
		} else if (arg == "--game-patch") {
			if (!options.game_patch.empty()) {
				::printf("--game-patch can only be specified once\n");
				return false;
			}
			value = Common::FixFilenameSlash(value);
			const auto path = Common::PathFromUtf8(value);

			if (!Common::File::IsFileExisting(path)) {
				::printf("--game-patch must point to an existing file: %s\n", value.c_str());
				return false;
			}
			options.game_patch = path;
		} else if (arg == "--screen-width") {
			if (!ParseUint32(value, options.config.screen_width) ||
			    options.config.screen_width == 0) {
				::printf("invalid screen width: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--screen-height") {
			if (!ParseUint32(value, options.config.screen_height) ||
			    options.config.screen_height == 0) {
				::printf("invalid screen height: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--user-name") {
			if (value.empty() || value.size() > Config::MAX_USER_NAME_LENGTH) {
				::printf("invalid user name: must contain 1-%zu bytes\n",
				         Config::MAX_USER_NAME_LENGTH);
				return false;
			}
			options.config.user_name = value;
		} else if (arg == "--user-id") {
			if (!ParseUserId(value, options.config.user_id)) {
				::printf("invalid user ID: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--mic") {
			options.config.audio_input_device = value;
		} else if (arg == "--controller-color") {
			Config::ControllerColor color {};
			if (!ParseControllerColor(value, color)) {
				::printf("invalid controller color (expected #RRGGBB): %s\n", value.c_str());
				return false;
			}
			options.config.controller_color = color;
		} else if (arg == "--present-mode") {
			if (!ParseEnum(value, options.config.present_mode)) {
				::printf("invalid present mode: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--gpu") {
			if (!ParseInt32(value, options.config.gpu_index)) {
				::printf("invalid gpu index: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--vblank-frequency") {
			if (!ParseUint32(value, options.config.vblank_frequency)) {
				::printf("invalid vblank frequency: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--console-language") {
			if (!ParseConsoleLanguage(value, options.config.console_language)) {
				::printf("invalid console language: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--vulkan-validation") {
			if (!ParseBool(value, options.config.vulkan_validation_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
#if defined(LUMEN_PS5_NATIVE_METAL)
			if (options.config.vulkan_validation_enabled) {
				::printf("Vulkan validation layers are unavailable with the native Metal backend.\n");
				return false;
			}
#endif
		} else if (arg == "--gpu-assisted-validation") {
			if (!ParseBool(value, options.config.gpu_assisted_validation_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
#if defined(LUMEN_PS5_NATIVE_METAL)
			if (options.config.gpu_assisted_validation_enabled) {
				::printf("Vulkan GPU-assisted validation is unavailable with the native Metal backend.\n");
				return false;
			}
#endif
		} else if (arg == "--shader-validation") {
			if (!ParseBool(value, options.config.shader_validation_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--shader-optimization-type") {
			if (!ParseEnum(value, options.config.shader_optimization_type)) {
				::printf("invalid shader optimization type: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--shader-log-direction") {
			if (!ParseEnum(value, options.config.shader_log_direction)) {
				::printf("invalid shader log direction: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--shader-log-folder") {
			options.config.shader_log_folder = Common::PathFromUtf8(value);
		} else if (arg == "--command-buffer-dump") {
			if (!ParseBool(value, options.config.command_buffer_dump_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--command-buffer-dump-folder") {
			options.config.command_buffer_dump_folder = Common::PathFromUtf8(value);
		} else if (arg == "--graphics-debug-dump") {
			if (!ParseBool(value, options.config.graphics_debug_dump_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--printf-direction") {
			if (!ParseEnum(value, options.config.printf_direction)) {
				::printf("invalid printf direction: %s\n", value.c_str());
				return false;
			}
		} else if (arg == "--printf-output-file") {
			options.config.printf_output_file = Common::PathFromUtf8(value);
		} else if (arg == "--spirv-debug-printf") {
			if (!ParseBool(value, options.config.spirv_debug_printf_enabled)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--readback-linear-images") {
			if (!ParseBool(value, options.config.readback_linear_images)) {
				::printf("invalid boolean for %s: %s\n", arg.c_str(), value.c_str());
				return false;
			}
		} else if (arg == "--keymap") {
			const auto split = value.find('=');
			if (split == std::string::npos || split == 0 || split + 1 == value.size()) {
				::printf("invalid keymap: %s\n", value.c_str());
				return false;
			}
			options.config.keymap.push_back(value);
		} else {
			::printf("unknown option: %s\n", arg.c_str());
			return false;
		}
	}

	if (options.config.gpu_assisted_validation_enabled) {
		options.config.vulkan_validation_enabled = true;
	}

	if (managed != nullptr && managed->Enabled() && !managed->Complete()) {
		std::printf("managed launch requires both SHA-256 digests and an event token\n");
		return false;
	}
	return show_help || (!options.app0_dir.empty() && !options.elf.empty());
}

static bool InitializeCpuHost() {
#if defined(LUMEN_PS5_FEXCORE)
	const auto provider = Lumen::GuestCpu::Selected();
	if (provider == Lumen::GuestCpu::Provider::Invalid || !Lumen::GuestCpu::Available(provider)) {
		std::fprintf(stderr, "PS5_CPU_TRANSLATOR_SELECTION selected=%s admitted=0\n",
		             Lumen::GuestCpu::ProviderName(provider));
		return false;
	}
	std::fprintf(stderr, "PS5_CPU_TRANSLATOR_SELECTION selected=%s\n",
	             Lumen::GuestCpu::ProviderName(provider));
#endif
	VirtualMemory::Init();
	InitializeThreads();
	return true;
}

static int Main(int argc, char* argv[]) {

#if defined(LUMEN_PS5_FEXCORE) && !defined(LUMEN_PS5_DIRECT_FEX)
	if (argc == 2 && std::string_view(argv[1]) == "--fex-runtime-self-test") {
		if (!InitializeCpuHost()) return 1;
		return Loader::GuestExecution::RuntimeSelfTest() ? 0 : 1;
	}
	if (argc == 2 && std::string_view(argv[1]) == "--fex-gpu-backing-self-test") {
		if (!InitializeCpuHost()) return 1;
		return Loader::GuestExecution::GpuBackingSelfTest() ? 0 : 1;
	}
#endif

	RunOptions options;
	Lumen::Gen5::Desktop::Launch managed;
	bool       show_help = false;

	if (argc < 2) {
		PrintUsage();
		return 0;
	}

	if (!ParseArgs(argc, argv, options, show_help, &managed)) {
		managed.Event("PREFLIGHT_FAILED");
		PrintUsage();
		return 1;
	}

	if (show_help) {
		PrintUsage();
		return 0;
	}

#if defined(LUMEN_PS5_FEXCORE) && !defined(LUMEN_PS5_DIRECT_FEX)
	if (Lumen::GuestCpu::Selected() == Lumen::GuestCpu::Provider::Fex) {
		std::string cache_error;
		if (!Loader::GameCache::Prepare(options.app0_dir, options.elf, &cache_error)) {
			std::fprintf(stderr, "PS5_FEX_GAME_CACHE admitted=0 reason=%s\n", cache_error.c_str());
			return 1;
		}
	}
#endif
	if (!managed.Validate(options.app0_dir)) return 1;
	if (!InitializeCpuHost()) {
		managed.Event("SCRIPT_ERROR");
		return 1;
	}
	managed.Event("STARTING");
	Run(options);
	managed.Event("FINISHED");

	return 0;
}

#if defined(LUMEN_IOS_FEX_MODULE)

int LumenIOSGen5Run(const char* root, uint32_t width, uint32_t height) {
	std::vector<std::string> args {"LumenPS5Runtime", "--game", root,
	    "--cpu-translator", "fex", "--upstream-import-fallback", "--present-mode", "Fifo",
	    "--screen-width", std::to_string(width), "--screen-height", std::to_string(height)};
	std::vector<char*> argv;
	for (auto& arg: args) argv.push_back(arg.data());
	return Main(static_cast<int>(argv.size()), argv.data());
}

#elif KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS

int wmain(int argc, wchar_t* argv[]) {
    std::vector<std::string> utf8_args;
    utf8_args.reserve(static_cast<size_t>(argc));

    for (int index = 0; index < argc; index++) {
        const std::wstring_view wide(argv[index]);
        const std::u16string utf16(wide.begin(), wide.end());

        utf8_args.push_back(Common::Utf16ToUtf8(utf16));
    }

    std::vector<char*> utf8_argv;
    utf8_argv.reserve(utf8_args.size());

    for (auto& argument: utf8_args) {
        utf8_argv.push_back(argument.data());
    }

    return Main(argc, utf8_argv.data());
}

#else

int main(int argc, char* argv[]) {
    return Main(argc, argv);
}

#endif
