// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include "common/types.h"

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

namespace VideoCore {

// Mobile GPUs share a constrained memory budget with the guest and host CPU.
// Keep the reusable upload ring small; oversized transfers use the existing
// tracked-buffer path instead of requiring a permanently large allocation.
#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
inline constexpr std::size_t StagingBufferSize = 64_MB;
#else
inline constexpr std::size_t StagingBufferSize = 512_MB;
#endif

} // namespace VideoCore
