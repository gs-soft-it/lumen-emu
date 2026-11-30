// SPDX-License-Identifier: GPL-2.0-only
#include "lumen/session.h"
#include "lumen/android_session_failure.h"
#include "lumen/succi_benchmark.h"
#include "video_core/renderer_vulkan/bounded_draw_diagnostics.h"
#include "video_core/renderer_vulkan/vk_startup_error.h"
#include "AndroidVulkanDriver.h"
#include <SDL3/SDL_system.h>
#include <SDL3/SDL_error.h>
#include <android/log.h>
#include <jni.h>
#include <mutex>
#include <charconv>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>
#include <stdexcept>

namespace Lumen::Gen4 {
namespace {
std::mutex failure_mutex;
char system_gpu[256]{};
}

void ObserveAndroidVulkanDevice(const char* gpu_name) {
    std::lock_guard lock(failure_mutex);
    std::snprintf(system_gpu, sizeof(system_gpu), "%s", gpu_name);
    // The Android driver matcher only consumes ASCII product identifiers.
    for (char& c : system_gpu) {
        if (c && (c < ' ' || c > '~')) c = ' ';
    }
}

[[noreturn]] void FailAndroidSession(const char* message, bool graphics) {
    // A session owns an isolated process and may have live FEX/GPU workers.
    // Deliver the first failure before retiring it, including on a guest thread.
    std::lock_guard lock(failure_mutex);
    __android_log_print(ANDROID_LOG_ERROR, "LumenGen4", "PS4 session stopped: %s", message);
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (env && activity && !env->ExceptionCheck()) {
        auto type = env->GetObjectClass(activity);
        auto callback = type ? env->GetMethodID(type, "onNativeSessionFailure",
            "([BZLjava/lang/String;)V") : nullptr;
        if (callback) {
            auto length = static_cast<jsize>(strnlen(message, 2048));
            auto bytes = env->NewByteArray(length);
            if (bytes) {
                env->SetByteArrayRegion(bytes, 0, length, reinterpret_cast<const jbyte*>(message));
                if (!env->ExceptionCheck()) {
                    auto name = env->NewStringUTF(system_gpu);
                    if (name) env->CallVoidMethod(activity, callback, bytes,
                                                  graphics ? JNI_TRUE : JNI_FALSE, name);
                }
            }
        }
    }
    if (env && env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    // As on normal Gen4 shutdown, never reuse process-lifetime guest state.
    // A failed worker may hold emulator locks, so do not run exit handlers on it.
    std::_Exit(EXIT_FAILURE);
}
}

extern "C" __attribute__((visibility("default"))) int LumenAndroidGen4MainV1(int argc, char** argv) {
    try {
        if ((argc != 10 && argc != 11 && argc != 12) || !argv)
            throw std::runtime_error("Invalid Android PS4 launch arguments");
        for (int i = 1; i < argc; ++i) if (!argv[i]) throw std::runtime_error("Missing Android PS4 launch argument");
        // Legacy benchmark callers append only the marker. New callers append
        // the explicit driver route, then the marker when running the benchmark.
        const bool legacy_benchmark = argc == 11 && std::strcmp(argv[10], "succi-demo-v2") == 0;
        const bool benchmark = legacy_benchmark || argc == 12;
        const char* loader = argc >= 11 && !legacy_benchmark ? argv[10] : "";
        if (argc == 12 && std::strcmp(argv[11], "succi-demo-v2") != 0)
            throw std::runtime_error("Invalid Android PS4 benchmark mode");
        Lumen::Gen4::SessionOptions options;
        options.root = argv[1]; options.data = argv[2];
        const auto dimension = [](const char* text, unsigned& number, unsigned minimum, unsigned maximum) {
            const auto length = std::strlen(text);
            const auto [end, error] = std::from_chars(text, text + length, number);
            return error == std::errc{} && end == text + length && number >= minimum && number <= maximum;
        };
        if (!dimension(argv[3], options.width, 320, 7680) || !dimension(argv[4], options.height, 240, 4320))
            throw std::runtime_error("Invalid Android PS4 dimensions");
        if ((std::strcmp(argv[5], "0") && std::strcmp(argv[5], "1")) || std::strcmp(argv[6], "0"))
            throw std::runtime_error("The new PS4 runtime does not support inherited experimental launch profiles");
        if (std::strcmp(argv[7], "eboot-only") && std::strcmp(argv[7], "known-system"))
            throw std::runtime_error("Invalid PS4 module policy");
        options.known_system = std::strcmp(argv[7], "known-system") == 0;
#ifdef NDEBUG
        constexpr bool diagnostics = false;
#else
        const bool diagnostics = std::strcmp(argv[5], "1") == 0;
#endif
        Vulkan::DrawDiagnostic::Configure(diagnostics);
        options.shader_dump = diagnostics;
        if (benchmark) {
            const char* storage = SDL_GetAndroidInternalStoragePath();
            Lumen::Gen4::SucciBenchmark::ValidateLaunch(options, storage ? storage : "");
        }
        std::string error;
        if (!Lumen::Gen4::ValidateContent(options, error)) throw std::runtime_error(error);
#ifndef NDEBUG
        if (const auto* enabled = std::getenv("LUMEN_HOST_CRASH_REGISTERS");
            enabled && std::strcmp(enabled, "1") == 0) {
            const auto path = options.data / "android-runtime-crash.log";
            const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd < 0) throw std::runtime_error("Cannot open runtime crash diagnostics");
            std::fflush(stdout);
            std::fflush(stderr);
            const bool redirected = dup2(fd, STDOUT_FILENO) >= 0 && dup2(fd, STDERR_FILENO) >= 0;
            close(fd);
            if (!redirected) throw std::runtime_error("Cannot redirect runtime crash diagnostics");
            std::setvbuf(stdout, nullptr, _IOLBF, 0);
            std::setvbuf(stderr, nullptr, _IONBF, 0);
            __android_log_print(ANDROID_LOG_INFO, "LumenGen4", "Crash diagnostics: %s", path.c_str());
        }
#endif
        const LumenAndroidVulkanHost host{SDL_GetAndroidInternalStoragePath, SDL_GetAndroidJNIEnv, SDL_GetAndroidActivity};
        if (!LumenAndroidConfigureVulkanDriver("PS4", argv[8], argv[9], host, loader))
            throw Vulkan::StartupError(std::string("The selected PS4 graphics driver could not be loaded (") +
                                       LumenAndroidVulkanDriverError() + ").");
        return Lumen::Gen4::RunSession(options);
    } catch (const Vulkan::StartupError& error) {
        Lumen::Gen4::FailAndroidSession(error.what(), true);
    } catch (const std::exception& error) {
        Lumen::Gen4::FailAndroidSession(error.what());
    }
}
extern "C" void* LumenGen4SDL_LoadObject(const char* path) {
    return LumenAndroidVulkanLoadObject(path);
}
extern "C" void* LumenGen4SDL_LoadFunction(void* object, const char* name) {
    return LumenAndroidVulkanLoadFunction(object, name);
}
extern "C" void LumenGen4SDL_UnloadObject(void* object) { LumenAndroidVulkanUnloadObject(object); }
