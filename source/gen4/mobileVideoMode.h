// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstdint>

namespace MobileVideoMode {

inline constexpr uint32_t Width720p = 1280;
inline constexpr uint32_t Height720p = 720;

inline constexpr bool Is720p(uint32_t width, uint32_t height) {
#if defined(__ANDROID__) || defined(LUMEN_IOS_FEX_MODULE)
	return width == Width720p && height == Height720p;
#else
	return false;
#endif
}

} // namespace MobileVideoMode
