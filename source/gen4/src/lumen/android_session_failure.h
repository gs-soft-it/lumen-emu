// SPDX-License-Identifier: GPL-2.0-only
#pragma once

namespace Lumen::Gen4 {
void ObserveAndroidVulkanDevice(const char* gpu_name);
[[noreturn]] void FailAndroidSession(const char* message, bool graphics = false);
}
