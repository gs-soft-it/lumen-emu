// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "core/emulator_settings.h"
#include "mobileVideoMode.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

inline bool UseMobile720p() {
#if defined(__ANDROID__) || defined(LUMEN_IOS_FEX_MODULE)
    const auto settings = EmulatorSettingsImpl::GetInstance();
    return MobileVideoMode::Is720p(settings->GetWindowWidth(), settings->GetWindowHeight());
#else
    return false;
#endif
}

void ScaleMobileViewportScissors(Viewports& viewports, Scissors& scissors, float scale);

} // namespace Vulkan
