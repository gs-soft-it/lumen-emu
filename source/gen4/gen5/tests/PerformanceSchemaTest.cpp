// SPDX-FileCopyrightText: Copyright 2026 Lumen Emu performance fork
// SPDX-FileCopyrightText: Copyright 2026 GS-Soft / Lumen contributors
// SPDX-License-Identifier: GPL-2.0-only
// Derived selectively from the PerformanceSchemaTest.cpp fixture in
// Ziran123lst/lumen-emu, commit 63cae3e8e5281980bd15f98a111182db664f6b73.
// Modified 2026-11-11: explicit partial snapshots, file admission, selector
// precedence and real process-start latching; no presets or performance tests.
#include "../direct_fex/DirectPerformanceOptions.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace Schema = Lumen::Ps5::PerformanceSchema;
namespace Direct = Lumen::Ps5::DirectPerformance;

namespace {
void Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::abort();
    }
}

bool Equal(const Schema::Snapshot& lhs, const Schema::Snapshot& rhs) {
    return lhs.values == rhs.values && lhs.present == rhs.present;
}

std::array<const char*, Schema::kCount> selectors {};
const char* snapshot_json = nullptr;
const char* snapshot_file = nullptr;
const char* Lookup(const char* name) {
    if (std::strcmp(name, Schema::kSnapshotEnvironment) == 0) return snapshot_json;
    if (std::strcmp(name, Schema::kSnapshotFileEnvironment) == 0) return snapshot_file;
    for (std::size_t i = 0; i < Schema::kCount; ++i)
        if (std::strcmp(name, Schema::kSettings[i].environment) == 0) return selectors[i];
    std::abort();
}

#if !defined(_WIN32)
void Write(const std::string& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    file.close();
    Check(!file.fail(), "fixture file writes successfully");
}

void CheckStartup(const char* json, const char* file, bool valid,
                  bool fast, unsigned instructions, bool requested) {
    const auto child = fork();
    Check(child >= 0, "startup fixture forks");
    if (child == 0) {
        for (const auto& descriptor : Schema::kSettings)
            Check(unsetenv(descriptor.environment) == 0, "clear child selectors");
        Check(unsetenv(Schema::kSnapshotEnvironment) == 0, "clear child snapshot");
        Check(unsetenv(Schema::kSnapshotFileEnvironment) == 0, "clear child snapshot file");
        if (json != nullptr)
            Check(setenv(Schema::kSnapshotEnvironment, json, 1) == 0, "set child snapshot");
        if (file != nullptr)
            Check(setenv(Schema::kSnapshotFileEnvironment, file, 1) == 0, "set child file");
        const auto& first = Direct::Get();
        Check(first.valid == valid && first.fast_signal_check == fast &&
              first.fex_max_inst == instructions && first.fex_max_inst_requested == requested,
              "the first actual runtime Get consumes startup snapshot");
        Check(setenv(Schema::kSnapshotEnvironment,
            "{\"fast_signal_check\":1,\"fex_max_inst\":128}", 1) == 0,
            "replace snapshot after startup");
        Check(setenv(Schema::kSettings[Schema::kFastSignalCheck].environment, "1", 1) == 0,
              "replace selector after startup");
        Check(&Direct::Get() == &first && Direct::Get().valid == valid &&
              Direct::Get().fast_signal_check == fast &&
              Direct::Get().fex_max_inst == instructions &&
              Direct::Get().fex_max_inst_requested == requested,
              "runtime snapshot and admission stay latched until process exit");
        _exit(0);
    }
    int status = 0;
    Check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "startup fixture exits successfully");
}
#endif
} // namespace

int main() {
    Schema::Snapshot defaults;
    Check(Schema::kCount == 12, "only the twelve existing selectors are described");
    for (std::size_t i = 0; i < Schema::kCount; ++i) {
        Check(Schema::Validate(i, defaults.values[i]) && !defaults.present[i],
              "defaults are valid but never explicit overrides");
        Check(Schema::IndexOf(Schema::kSettings[i].key) == i, "descriptor keys are unique");
        for (std::size_t other = i + 1; other < Schema::kCount; ++other)
            Check(std::strcmp(Schema::kSettings[i].environment,
                              Schema::kSettings[other].environment) != 0,
                  "selector names are unique");
    }
    Check(defaults.values[Schema::kSrtExactReadback] == 0 &&
          defaults.values[Schema::kFexVeneerCache] == 0 &&
          defaults.values[Schema::kFexMaxInst] == 128, "experimental/default FEX values preserved");

    char buffer[Schema::kMaximumJsonBytes + 1];
    Check(Schema::SerializeJson(defaults, buffer, sizeof(buffer)) == 2 &&
          std::strcmp(buffer, "{}") == 0, "no explicit overrides serializes to empty object");
    Schema::Snapshot partial;
    Check(Schema::DeserializeJson(" { \"fex_max_inst\" : 5000, \"fast_signal_check\":0 } ", partial),
          "partial JSON accepts whitespace and actual max-instruction values");
    Check(partial.present[Schema::kFexMaxInst] && partial.values[Schema::kFexMaxInst] == 5000 &&
          partial.present[Schema::kFastSignalCheck] && partial.values[Schema::kFastSignalCheck] == 0 &&
          !partial.present[Schema::kSrtExactReadback], "only supplied keys become explicit");
    const char* canonical = "{\"fast_signal_check\":0,\"fex_max_inst\":5000}";
    Check(Schema::SerializeJson(partial, buffer, sizeof(buffer)) ==
              static_cast<int>(std::strlen(canonical)) && std::strcmp(buffer, canonical) == 0,
          "serialization is canonical and excludes missing values");
    Schema::Snapshot roundtrip;
    Check(Schema::DeserializeJson(buffer, roundtrip) && Equal(roundtrip, partial),
          "partial snapshot round-trips values and presence bits");
    Check(Schema::DeserializeJson("{\"srt_arm64\":0}", roundtrip) &&
          roundtrip.present[Schema::kSrtArm64] && roundtrip.values[Schema::kFexMaxInst] == 5000,
          "partial updates preserve existing overrides");
    const auto original = roundtrip;
    for (const char* invalid : {
        "", "[]", "null", "{", "{,}", "{\"unknown\":1}",
        "{\"fast_signal_check\":0,\"fast_signal_check\":1}",
        "{\"fast_signal_check\":1,\"unknown\":0}",
        "{\"fast_signal_check\":true}", "{\"fast_signal_check\":\"1\"}",
        "{\"fast_signal_check\":2}", "{\"fast_signal_check\":-1}",
        "{\"fast_signal_check\":-0}", "{\"fast_signal_check\":+1}",
        "{\"fast_signal_check\":01}", "{\"fast_signal_check\":1.0}",
        "{\"fast_signal_check\":1e0}", "{\"fast_signal_check\":2147483648}",
        "{\"fast_signal_check\":1,}", "{\"fast_signal_check\":1} trailing",
        "{\"fex_max_inst\":1}", "{\"fex_max_inst\":129}",
        "{\"fex_max_inst\":5001}", "{\"fex_max_inst\":05000}",
        "{\"fast_signal_\\u0063heck\":1}"
    }) {
        Check(!Schema::DeserializeJson(invalid, roundtrip), "malformed or out-of-schema JSON denied");
        Check(Equal(roundtrip, original), "failed parse is fully atomic");
    }
    const std::string embedded_nul("{}\0junk", 7);
    Check(!Schema::DeserializeJson(embedded_nul, roundtrip), "embedded NUL/trailing bytes denied");
    std::string bounded(Schema::kMaximumJsonBytes - 2, ' ');
    bounded += "{}";
    Check(Schema::DeserializeJson(bounded, roundtrip), "maximum JSON size accepted");
    bounded += ' ';
    Check(!Schema::DeserializeJson(bounded, roundtrip), "oversized JSON denied");
    std::strcpy(buffer, "unchanged");
    Check(Schema::SerializeJson(partial, buffer, std::strlen(canonical)) == -1 &&
          std::strcmp(buffer, "unchanged") == 0, "short serialization buffer stays unchanged");
    auto invalid_snapshot = partial;
    invalid_snapshot.values[Schema::kFexMaxInst] = 42;
    Check(Schema::SerializeJson(invalid_snapshot, buffer, sizeof(buffer)) == -1,
          "invalid explicit snapshot cannot be serialized");

    const auto absent = Direct::ReadOptions(Lookup);
    Check(absent.valid && absent.fast_signal_check && !absent.veneer_cache &&
          absent.fex_max_inst == 128 && !absent.fex_max_inst_requested,
          "absent snapshot keeps all original defaults and absent FEX override");
    snapshot_json = "{\"fast_signal_check\":0,\"fex_veneer_cache\":1,\"fex_max_inst\":5000}";
    const auto persisted = Direct::ReadOptions(Lookup);
    Check(persisted.valid && !persisted.fast_signal_check && persisted.veneer_cache &&
          persisted.fex_max_inst == 5000 && persisted.fex_max_inst_requested,
          "persisted snapshot supplies explicit options");
    selectors[Schema::kFastSignalCheck] = "1";
    selectors[Schema::kFexVeneerCache] = "0";
    selectors[Schema::kFexMaxInst] = "128";
    const auto explicit_values = Direct::ReadOptions(Lookup);
    Check(explicit_values.valid && explicit_values.fast_signal_check && !explicit_values.veneer_cache &&
          explicit_values.fex_max_inst == 128 && explicit_values.fex_max_inst_requested,
          "individual environment selectors override persisted settings");
    snapshot_json = "{\"unknown\":0}";
    Check(!Direct::ReadOptions(Lookup).valid, "environment selectors cannot hide invalid snapshot");
    snapshot_json = "{}";
    for (std::size_t i = 0; i < Schema::kCount; ++i) {
        selectors.fill(nullptr);
        for (const char* bad : {"", "true", "false", "01", " 1", "1 ", "-0", "2"}) {
            selectors[i] = bad;
            Check(!Direct::ReadOptions(Lookup).valid, "all individual selector spellings stay strict");
        }
    }
    selectors.fill(nullptr);
    snapshot_json = nullptr;

#if !defined(_WIN32)
#if defined(__ANDROID__)
    char directory[] = "/data/local/tmp/lumen-performance-schema-XXXXXX";
#else
    char directory[] = "/tmp/lumen-performance-schema-XXXXXX";
#endif
    Check(mkdtemp(directory) != nullptr, "create isolated settings fixture directory");
    const std::string path = std::string(directory) + "/settings.json";
    Schema::Snapshot file_snapshot = partial;
    Check(Schema::ReadSnapshotFile(path.c_str(), file_snapshot) && Equal(file_snapshot, partial),
          "missing optional file preserves overrides");
    Check(!Schema::ReadSnapshotFile(directory, file_snapshot), "I/O error is denied");
    Write(path, "{\"fast_signal_check\":0,\"fex_max_inst\":5000}");
    snapshot_file = path.c_str();
    const auto from_file = Direct::ReadOptions(Lookup);
    Check(from_file.valid && !from_file.fast_signal_check && from_file.fex_max_inst == 5000 &&
          from_file.fex_max_inst_requested, "settings file supplies startup options");
    snapshot_json = "{}";
    Check(Direct::ReadOptions(Lookup).fast_signal_check &&
          !Direct::ReadOptions(Lookup).fex_max_inst_requested,
          "inline snapshot takes priority over file");
    snapshot_json = "invalid";
    Check(!Direct::ReadOptions(Lookup).valid, "invalid inline snapshot never falls back to file");
    snapshot_json = nullptr;
    CheckStartup(nullptr, nullptr, true, true, 128, false);
    CheckStartup("{\"fast_signal_check\":0,\"fex_max_inst\":5000}", nullptr,
                 true, false, 5000, true);
    CheckStartup(nullptr, path.c_str(), true, false, 5000, true);
    CheckStartup("{}", path.c_str(), true, true, 128, false);
    CheckStartup("invalid", path.c_str(), false, true, 128, false);
    Write(path, "{\"fast_signal_check\":0,\"unknown\":1}");
    const auto before_file_error = file_snapshot;
    Check(!Schema::ReadSnapshotFile(path.c_str(), file_snapshot) &&
          Equal(file_snapshot, before_file_error), "invalid file is atomic");
    Check(!Direct::ReadOptions(Lookup).valid, "invalid file denies startup");
    Write(path, std::string(Schema::kMaximumJsonBytes + 1, ' '));
    Check(!Schema::ReadSnapshotFile(path.c_str(), file_snapshot) &&
          Equal(file_snapshot, before_file_error), "oversized file is denied atomically");
    Check(!Direct::ReadOptions(Lookup).valid, "oversized file denies startup");
    Check(std::remove(path.c_str()) == 0 && rmdir(directory) == 0, "remove isolated fixtures");
#endif
    std::puts("PASS: bounded atomic snapshots, canonical overrides, strict selector precedence and startup latch");
}
