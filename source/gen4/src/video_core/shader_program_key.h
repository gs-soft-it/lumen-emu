// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <string>
#include <fmt/format.h>
#include "common/hash.h"
#include "shader_recompiler/runtime_info.h"

namespace VideoCore {

// Identical guest code can serve different physical and logical stages. Its
// analysis, interfaces and independently numbered permutations belong to one
// complete role, both in memory and in persistent storage.
struct ShaderProgramKey {
    u64 code_hash{};
    Shader::Stage stage{};
    Shader::LogicalStage logical_stage{};

    bool operator==(const ShaderProgramKey&) const = default;

    u64 Hash() const noexcept {
        return HashCombine(HashCombine(code_hash, u64{u32(stage)}), u64{u32(logical_stage)});
    }

    u64 PermutationHash(size_t permutation) const noexcept {
        return HashCombine(Hash(), static_cast<u64>(permutation));
    }

    std::string BinaryName(size_t permutation) const {
        return fmt::format("{:#018x}_{}_{}_{}", code_hash, u32(stage), u32(logical_stage),
                            permutation);
    }
};

struct ShaderProgramKeyHash {
    size_t operator()(const ShaderProgramKey& key) const noexcept {
        return static_cast<size_t>(key.Hash());
    }
};

} // namespace VideoCore
