// SPDX-License-Identifier: GPL-2.0-only
#pragma once

// The desktop helper rechecks the content approved by its parent immediately
// before entering the CPU/engine. Reuse the existing attributed SHA-256 helper.
#include <algorithm>
#include "../../src/common/sha256.h"

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace Lumen::Gen5::Desktop {

struct Launch {
    std::string eboot_digest;
    std::string param_digest;
    std::string event_token;

    bool Enabled() const { return !eboot_digest.empty() || !param_digest.empty() || !event_token.empty(); }
    bool Complete() const { return !eboot_digest.empty() && !param_digest.empty() && !event_token.empty(); }

    static bool Digest(const std::string& value) {
        return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
    }
    static bool Token(const std::string& value) {
        return !value.empty() && value.size() <= 128 &&
            value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") == std::string::npos;
    }
    bool Set(const std::string& key, const std::string& value) {
        std::string* target = key == "--eboot-sha256" ? &eboot_digest :
            key == "--param-sha256" ? &param_digest : &event_token;
        if (!target->empty() || (target == &event_token ? !Token(value) : !Digest(value))) return false;
        *target = value;
        return true;
    }
    void Event(const char* state) const {
        if (event_token.empty()) return;
        std::printf("LUMEN_RUNTIME_EVENT token=%s state=%s\n", event_token.c_str(), state);
        std::fflush(stdout);
    }
    static void CheckFile(const std::filesystem::path& file, const std::string& expected) {
        namespace fs = std::filesystem;
        if (!fs::is_regular_file(fs::symlink_status(file)) || fs::file_size(file) == 0)
            throw std::runtime_error("Managed ROM content is missing or linked: " + file.filename().string());
        const auto size = fs::file_size(file);
        const auto stamp = fs::last_write_time(file);
        std::ifstream input(file, std::ios::binary);
        sha256::SHA256 hash;
        std::array<char, 65536> bytes;
        while (input.read(bytes.data(), bytes.size()) || input.gcount() > 0)
            hash.update(bytes.data(), static_cast<size_t>(input.gcount()));
        if (!input.eof() || !fs::is_regular_file(fs::symlink_status(file)) ||
            fs::file_size(file) != size || fs::last_write_time(file) != stamp ||
            sha256::SHA256::Hex(hash.final()) != expected)
            throw std::runtime_error("Managed ROM content changed: " + file.filename().string());
    }
    bool Validate(const std::filesystem::path& root) const {
        if (!Enabled()) return true;
        try {
            namespace fs = std::filesystem;
            if (!Complete() || !fs::is_directory(fs::symlink_status(root)) ||
                !fs::is_directory(fs::symlink_status(root / "sce_sys")) ||
                fs::exists(fs::symlink_status(root / "sce_sys/param.sfo")))
                throw std::runtime_error("Managed PS5 ROM identity is incomplete or ambiguous");
            CheckFile(root / "eboot.bin", eboot_digest);
            CheckFile(root / "sce_sys/param.json", param_digest);
            Event("PREFLIGHT_OK");
            return true;
        } catch (const std::exception& error) {
            std::fprintf(stderr, "PS5 desktop preflight failed: %s\n", error.what());
            Event("PREFLIGHT_FAILED");
            return false;
        }
    }
};

} // namespace Lumen::Gen5::Desktop
