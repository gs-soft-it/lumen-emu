// SPDX-FileCopyrightText: Copyright 2026 Lumen Emu performance fork
// SPDX-FileCopyrightText: Copyright 2026 GS-Soft / Lumen contributors
// SPDX-License-Identifier: GPL-2.0-only
//
// Derived selectively from Ziran123lst/lumen-emu, commit
// 63cae3e8e5281980bd15f98a111182db664f6b73 (PerformanceSchema.h).
// Modified 2026-11-11: retain only the twelve existing direct-runtime selectors;
// use explicit override snapshots, bounded atomic JSON, and no mutable host state,
// presets, cache interval, environment injection or frontend API.
#pragma once

#include <array>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace Lumen::Ps5::PerformanceSchema {

inline constexpr const char* kSnapshotEnvironment = "LUMEN_PS5_PERFORMANCE_SETTINGS";
inline constexpr const char* kSnapshotFileEnvironment = "LUMEN_PS5_PERFORMANCE_SETTINGS_FILE";
inline constexpr std::size_t kMaximumJsonBytes = 4096;

enum class ValueType { Bool, MaxInstructions };
enum Index : std::size_t {
    kFastSignalCheck,
    kSrtArm64,
    kHleIndexedDispatch,
    kAsyncPipelineCache,
    kBarycentricFallback,
    kFilesystemCaseCache,
    kReleaseMemBatch,
    kUniformMetadata,
    kVmAccessQuery,
    kSrtExactReadback,
    kFexVeneerCache,
    kFexMaxInst,
    kCount,
};
inline constexpr std::size_t kDirectOptionCount = kFexVeneerCache;

struct Descriptor {
    const char* key;
    const char* environment;
    ValueType type;
    int default_value;
    bool experimental;
    const char* description;
};

inline constexpr std::array<Descriptor, kCount> kSettings {{
    {"fast_signal_check", "LUMEN_PS5_FAST_SIGNAL_CHECK", ValueType::Bool, 1, false,
     "Fast signal check on the direct PS5 signal path."},
    {"srt_arm64", "LUMEN_PS5_SRT_ARM64", ValueType::Bool, 1, false,
     "ARM64 shader resource table walker when the host supports it."},
    {"hle_indexed_dispatch", "LUMEN_PS5_HLE_INDEXED_DISPATCH", ValueType::Bool, 1, false,
     "Dense indexed HLE host-call dispatch."},
    {"async_pipeline_cache", "LUMEN_PS5_ASYNC_PIPELINE_CACHE", ValueType::Bool, 1, false,
     "Asynchronous Vulkan driver pipeline-cache checkpoints on Android."},
    {"barycentric_fallback", "LUMEN_PS5_BARYCENTRIC_FALLBACK", ValueType::Bool, 1, false,
     "Use the compatible GPU fallback when native barycentrics are unavailable."},
    {"filesystem_case_cache", "LUMEN_PS5_FILESYSTEM_CASE_CACHE", ValueType::Bool, 1, false,
     "Cache case-insensitive guest filesystem lookups."},
    {"release_mem_batch", "LUMEN_PS5_RELEASE_MEM_BATCH", ValueType::Bool, 1, false,
     "Batch eligible release-memory operations."},
    {"uniform_metadata", "LUMEN_PS5_UNIFORM_METADATA", ValueType::Bool, 1, false,
     "Reuse uniform metadata across compatible submissions."},
    {"vm_access_query", "LUMEN_PS5_VM_ACCESS_QUERY", ValueType::Bool, 1, false,
     "Validate guest virtual-memory access without allocations."},
    {"srt_exact_readback", "LUMEN_PS5_SRT_EXACT_READBACK", ValueType::Bool, 0, true,
     "Experimental exact SRT readback; disabled by default after loading regressions."},
    {"fex_veneer_cache", "LUMEN_PS5_FEX_VENEER_CACHE", ValueType::Bool, 0, true,
     "Experimental FEX return-stub lookup cache; ignored with indexed HLE dispatch."},
    {"fex_max_inst", "LUMEN_FEX_MAX_INST", ValueType::MaxInstructions, 128, false,
     "Maximum translated instructions per FEX block: 128 or the explicit 5000 rollback."},
}};

constexpr int DefaultValue(Index index) noexcept {
    return kSettings[index].default_value;
}

constexpr bool Validate(std::size_t index, int value) noexcept {
    return index < kCount &&
        (kSettings[index].type == ValueType::Bool ? value == 0 || value == 1
                                                : value == 128 || value == 5000);
}

constexpr std::size_t IndexOf(std::string_view key) noexcept {
    for (std::size_t i = 0; i < kCount; ++i)
        if (key == kSettings[i].key) return i;
    return kCount;
}

struct Snapshot {
    std::array<int, kCount> values {};
    std::array<bool, kCount> present {};

    constexpr Snapshot() noexcept {
        for (std::size_t i = 0; i < kCount; ++i)
            values[i] = kSettings[i].default_value;
    }
};

// Environment selectors retain their exact existing spelling and admission
// rules. An absent selector preserves the value supplied by the snapshot.
inline bool ParseEnvironmentValue(std::size_t index, const char* text, int& value) noexcept {
    if (index >= kCount) return false;
    if (text == nullptr) return true;
    if (kSettings[index].type == ValueType::Bool) {
        if (std::strcmp(text, "0") == 0) { value = 0; return true; }
        if (std::strcmp(text, "1") == 0) { value = 1; return true; }
    } else {
        if (std::strcmp(text, "128") == 0) { value = 128; return true; }
        if (std::strcmp(text, "5000") == 0) { value = 5000; return true; }
    }
    return false;
}

// A flat object of known keys and integer values. Missing keys preserve the
// caller's snapshot; a failure leaves every value and presence bit unchanged.
// Bool values are exactly 0/1; max instructions is the actual 128/5000 value.
inline bool DeserializeJson(std::string_view text, Snapshot& out) noexcept {
    if (text.size() > kMaximumJsonBytes) return false;
    std::size_t pos = 0;
    const auto whitespace = [&] {
        while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' ||
               text[pos] == '\r' || text[pos] == '\n')) ++pos;
    };
    whitespace();
    if (pos >= text.size() || text[pos++] != '{') return false;
    Snapshot next = out;
    std::array<bool, kCount> seen {};
    whitespace();
    if (pos < text.size() && text[pos] == '}') {
        ++pos;
        whitespace();
        if (pos != text.size()) return false;
        out = next;
        return true;
    }
    for (;;) {
        whitespace();
        if (pos >= text.size() || text[pos++] != '"') return false;
        const std::size_t key_start = pos;
        while (pos < text.size() && text[pos] != '"') {
            const char c = text[pos++];
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
                return false;
        }
        if (pos >= text.size()) return false;
        const std::size_t index = IndexOf(text.substr(key_start, pos - key_start));
        if (index >= kCount || seen[index]) return false;
        ++pos;
        whitespace();
        if (pos >= text.size() || text[pos++] != ':') return false;
        whitespace();
        if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') return false;
        if (text[pos] == '0' && pos + 1 < text.size() &&
            text[pos + 1] >= '0' && text[pos + 1] <= '9') return false;
        int value = 0;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            const int digit = text[pos++] - '0';
            if (value > (INT_MAX - digit) / 10) return false;
            value = value * 10 + digit;
        }
        if (!Validate(index, value)) return false;
        next.values[index] = value;
        next.present[index] = true;
        seen[index] = true;
        whitespace();
        if (pos >= text.size()) return false;
        if (text[pos] == '}') {
            ++pos;
            whitespace();
            if (pos != text.size()) return false;
            out = next;
            return true;
        }
        if (text[pos++] != ',') return false;
    }
}

// Canonical descriptor order, explicit keys only. Failure does not write a
// partial JSON object. The result excludes the terminating NUL.
inline int SerializeJson(const Snapshot& snapshot, char* buffer, std::size_t capacity) noexcept {
    if (buffer == nullptr || capacity == 0) return -1;
    std::size_t required = 2;
    std::size_t count = 0;
    const auto value_text = [&](std::size_t index) -> const char* {
        if (kSettings[index].type == ValueType::Bool)
            return snapshot.values[index] == 0 ? "0" : "1";
        return snapshot.values[index] == 128 ? "128" : "5000";
    };
    for (std::size_t i = 0; i < kCount; ++i) {
        if (!snapshot.present[i]) continue;
        if (!Validate(i, snapshot.values[i])) return -1;
        required += std::strlen(kSettings[i].key) + std::strlen(value_text(i)) + 3;
        if (count++ != 0) ++required;
    }
    if (required >= capacity || required > kMaximumJsonBytes) return -1;
    char* cursor = buffer;
    *cursor++ = '{';
    count = 0;
    for (std::size_t i = 0; i < kCount; ++i) {
        if (!snapshot.present[i]) continue;
        if (count++ != 0) *cursor++ = ',';
        *cursor++ = '"';
        const auto key_size = std::strlen(kSettings[i].key);
        std::memcpy(cursor, kSettings[i].key, key_size);
        cursor += key_size;
        *cursor++ = '"';
        *cursor++ = ':';
        const char* value = value_text(i);
        const auto value_size = std::strlen(value);
        std::memcpy(cursor, value, value_size);
        cursor += value_size;
    }
    *cursor++ = '}';
    *cursor = '\0';
    return static_cast<int>(required);
}

// The global settings file is optional. A missing file leaves the snapshot
// untouched; an unreadable, oversized or malformed file denies admission.
inline bool ReadSnapshotFile(const char* path, Snapshot& out) noexcept {
    if (path == nullptr || *path == '\0') return false;
    errno = 0;
    auto* file = std::fopen(path, "rb");
    if (file == nullptr) return errno == ENOENT;
    char text[kMaximumJsonBytes + 1];
    const auto size = std::fread(text, 1, sizeof(text), file);
    const bool read_error = std::ferror(file) != 0;
    const bool close_error = std::fclose(file) != 0;
    if (read_error || close_error || size > kMaximumJsonBytes) return false;
    return DeserializeJson(std::string_view(text, size), out);
}

} // namespace Lumen::Ps5::PerformanceSchema
