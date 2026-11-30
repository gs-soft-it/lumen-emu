// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "PerformanceSchema.h"

#include <cstdlib>

namespace Lumen::Ps5::DirectPerformance {

struct Options {
    bool valid = true;
    bool fast_signal_check = PerformanceSchema::DefaultValue(PerformanceSchema::kFastSignalCheck) != 0;
    bool srt_arm64 = PerformanceSchema::DefaultValue(PerformanceSchema::kSrtArm64) != 0;
    bool hle_indexed_dispatch = PerformanceSchema::DefaultValue(PerformanceSchema::kHleIndexedDispatch) != 0;
    bool async_pipeline_cache = PerformanceSchema::DefaultValue(PerformanceSchema::kAsyncPipelineCache) != 0;
    bool barycentric_fallback = PerformanceSchema::DefaultValue(PerformanceSchema::kBarycentricFallback) != 0;
    bool filesystem_case_cache = PerformanceSchema::DefaultValue(PerformanceSchema::kFilesystemCaseCache) != 0;
    bool release_mem_batch = PerformanceSchema::DefaultValue(PerformanceSchema::kReleaseMemBatch) != 0;
    bool uniform_metadata = PerformanceSchema::DefaultValue(PerformanceSchema::kUniformMetadata) != 0;
    bool vm_access_query = PerformanceSchema::DefaultValue(PerformanceSchema::kVmAccessQuery) != 0;
    bool srt_exact_readback = PerformanceSchema::DefaultValue(PerformanceSchema::kSrtExactReadback) != 0;
    bool veneer_cache = PerformanceSchema::DefaultValue(PerformanceSchema::kFexVeneerCache) != 0;
    unsigned fex_max_inst = PerformanceSchema::DefaultValue(PerformanceSchema::kFexMaxInst);
    bool fex_max_inst_requested = false;
};

// Read before native runtime initialization. Approved direct features are ON;
// an explicit 0 restores the previous path individually.
// The shared filesystem case cache, release batching and uniform metadata are ON.
// Barycentric fallback is ON for every title; the renderer uses it only when
// native barycentrics are unavailable and the required GPU features exist.
// Allocation-free VM access validation is shared by every direct host/title.
// Exact ordinary SRT readback and its eligible checked ARM64 walker are
// experimental and OFF for every direct host/title; explicit 1 enables them.
// Malformed values deny startup instead of silently changing the selection.
inline Options ReadOptions(const char* (*lookup)(const char*)) {
    namespace Schema = PerformanceSchema;
    Schema::Snapshot snapshot;
    Options result;
    if (const auto* json = lookup(Schema::kSnapshotEnvironment)) {
        std::size_t size = 0;
        while (size <= Schema::kMaximumJsonBytes && json[size] != '\0') ++size;
        result.valid = size <= Schema::kMaximumJsonBytes &&
            Schema::DeserializeJson(std::string_view(json, size), snapshot);
    } else if (const auto* path = lookup(Schema::kSnapshotFileEnvironment)) {
        result.valid = Schema::ReadSnapshotFile(path, snapshot);
    }
    // Explicit process selectors override persisted values. An invalid snapshot
    // remains invalid even if all individual selectors are otherwise valid.
    for (std::size_t i = 0; i < Schema::kCount; ++i) {
        const char* value = lookup(Schema::kSettings[i].environment);
        if (value == nullptr) continue;
        snapshot.present[i] = true;
        if (!Schema::ParseEnvironmentValue(i, value, snapshot.values[i])) result.valid = false;
    }
    result.fast_signal_check = snapshot.values[Schema::kFastSignalCheck] != 0;
    result.srt_arm64 = snapshot.values[Schema::kSrtArm64] != 0;
    result.hle_indexed_dispatch = snapshot.values[Schema::kHleIndexedDispatch] != 0;
    result.async_pipeline_cache = snapshot.values[Schema::kAsyncPipelineCache] != 0;
    result.barycentric_fallback = snapshot.values[Schema::kBarycentricFallback] != 0;
    result.filesystem_case_cache = snapshot.values[Schema::kFilesystemCaseCache] != 0;
    result.release_mem_batch = snapshot.values[Schema::kReleaseMemBatch] != 0;
    result.uniform_metadata = snapshot.values[Schema::kUniformMetadata] != 0;
    result.vm_access_query = snapshot.values[Schema::kVmAccessQuery] != 0;
    result.srt_exact_readback = snapshot.values[Schema::kSrtExactReadback] != 0;
    result.veneer_cache = snapshot.values[Schema::kFexVeneerCache] != 0;
    result.fex_max_inst = static_cast<unsigned>(snapshot.values[Schema::kFexMaxInst]);
    result.fex_max_inst_requested = snapshot.present[Schema::kFexMaxInst];
    return result;
}

// Keep the one-time environment parser out of the hot accessor so callers can
// inline its initialized guard and option load. Initialization and publication
// still belong to the function-local static in Get().
#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
inline Options ReadEnvironmentOptions() noexcept {
    return ReadOptions([](const char* name) -> const char* {
        return std::getenv(name);
    });
}

inline const Options& Get() {
    static const Options options = ReadEnvironmentOptions();
    return options;
}

} // namespace Lumen::Ps5::DirectPerformance
