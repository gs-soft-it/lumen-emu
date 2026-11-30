// SPDX-FileCopyrightText: Copyright 2026 GS-Soft / Lumen contributors
// SPDX-License-Identifier: GPL-2.0-only
#include "androidTools.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <android/log.h>

extern char** environ;

namespace Libs::Graphics::SpirvBinary {
namespace {

struct Result {
    bool success = false;
    std::string text;
};

std::filesystem::path ToolDirectory() {
    Dl_info self{};
    if (!dladdr(reinterpret_cast<const void*>(&ValidateAndroidShader), &self) || !self.dli_fname) return {};
    std::filesystem::path file(self.dli_fname);
    if (!file.is_absolute() || file.string().find("!/") != std::string::npos) return {};
    return file.parent_path();
}

struct SocketPair {
    int fd[2]{-1, -1};
    ~SocketPair() { for (int n : fd) if (n >= 0) close(n); }
};

Result Run(const char* tool, const char* const args[], std::span<const uint32_t> words) {
    static const auto directory = ToolDirectory();
    if (directory.empty()) return {false, "Cannot locate the installed shader tools"};
    const auto path = directory / tool;
    SocketPair channel;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, channel.fd) < 0)
        return {false, std::strerror(errno)};

    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error != 0) return {false, std::strerror(error)};
    // Keep only the child's end as its conventional input and output. The original
    // descriptors carry CLOEXEC; dup2 also clears CLOEXEC if a descriptor equals its target.
    for (int target : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}) {
        if (error == 0) error = posix_spawn_file_actions_adddup2(&actions, channel.fd[1], target);
    }
    pid_t child = -1;
    if (error == 0)
        error = posix_spawn(&child, path.c_str(), &actions, nullptr, const_cast<char* const*>(args), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (error != 0) return {false, "Cannot start " + std::string(tool) + ": " + std::strerror(error)};

    close(channel.fd[1]);
    channel.fd[1] = -1;
    const int fd = channel.fd[0];
    auto input = std::as_bytes(words);
    bool writing = true;
    bool reading = true;
    int status = 0;
    bool reaped = false;
    Result result;
    constexpr std::size_t MaxDiagnostic = 128 * 1024;
    bool truncated = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!reaped) {
            const auto waited = waitpid(child, &status, WNOHANG);
            if (waited < 0 && errno != EINTR) return {false, "Cannot wait for shader tool: " + std::string(std::strerror(errno))};
            reaped = waited == child;
        }
        if (!reading && reaped) {
            result.success = input.empty() && WIFEXITED(status) && WEXITSTATUS(status) == 0;
            if (truncated) result.text += "\n(shader tool output truncated)\n";
            if (!result.success && result.text.empty()) result.text = "Shader tool exited unsuccessfully";
            return result;
        }
        if (writing && input.empty()) {
            shutdown(fd, SHUT_WR);
            writing = false;
        }
        pollfd pending{reading || writing ? fd : -1,
                       static_cast<short>((reading ? POLLIN : 0) | (writing ? POLLOUT : 0)), 0};
        const int events = poll(&pending, 1, reading ? 250 : 10);
        if (events < 0 && errno == EINTR) continue;
        if (events < 0 || (pending.revents & POLLNVAL)) break;
        if (pending.revents & (POLLIN | POLLHUP | POLLERR)) {
            std::array<char, 4096> buffer;
            const auto received = recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT);
            if (received > 0) {
                const auto keep = std::min<std::size_t>(received, MaxDiagnostic - result.text.size());
                result.text.append(buffer.data(), keep);
                truncated |= keep < static_cast<std::size_t>(received);
            } else if (received == 0) {
                reading = writing = false;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) break;
        }
        if (writing && (pending.revents & POLLOUT)) {
            const auto sent = send(fd, input.data(), input.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
            if (sent > 0) input = input.subspan(static_cast<std::size_t>(sent));
            else if (sent < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                shutdown(fd, SHUT_WR);
                writing = false;
            }
        }
    }
    if (!reaped) {
        kill(child, SIGKILL);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    }
    result.text += " (shader tool communication failed or timed out)";
    return result;
}

} // namespace

bool ValidateAndroidShader(std::span<const uint32_t> words, bool maintenance8, const char* label,
                           uint64_t shader_hash) {
    constexpr char validator[] = "liblumen_spirv_val.so";
    const char* val[] = {validator, "--target-env", "vulkan1.3", "-", nullptr, nullptr};
    if (maintenance8) {
        val[3] = "--allow-offset-texture-operand";
        val[4] = "-";
    }
    Result result = Run(validator, val, words);
    if (result.success) return true;
    __android_log_print(ANDROID_LOG_ERROR, "LumenGen5", "%s SPIR-V validation failed hash=%016llx: %s",
                        label, static_cast<unsigned long long>(shader_hash), result.text.c_str());
    constexpr char disassembler[] = "liblumen_spirv_dis.so";
    const char* dis[] = {disassembler, "--no-header", "--comment", "--color", "-", nullptr};
    Result dump = Run(disassembler, dis, words);
    // Android log entries are individually limited; retain the diagnostic for larger modules.
    for (std::size_t i = 0; i < dump.text.size(); i += 3000)
        __android_log_print(ANDROID_LOG_ERROR, "LumenGen5", "%.*s",
                            static_cast<int>(std::min<std::size_t>(3000, dump.text.size() - i)), dump.text.data() + i);
    return false;
}

} // namespace Libs::Graphics::SpirvBinary
