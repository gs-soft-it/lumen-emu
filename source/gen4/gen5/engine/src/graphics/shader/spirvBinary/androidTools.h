// SPDX-FileCopyrightText: Copyright 2026 GS-Soft / Lumen contributors
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstdint>
#include <span>

namespace Libs::Graphics::SpirvBinary {

// Run the installed validator before passing rewritten shader code to Vulkan.
bool ValidateAndroidShader(std::span<const uint32_t> words, bool maintenance8,
                           const char* label, uint64_t shader_hash);

} // namespace Libs::Graphics::SpirvBinary
