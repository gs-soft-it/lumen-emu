// SPDX-FileCopyrightText: Copyright 2026 Lumen Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <vulkan/vulkan_core.h>

namespace Vulkan::SwapchainPolicy {
constexpr VkImageUsageFlags PresentationUsage(VkImageUsageFlags supported) {
    if (!(supported & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return 0;
    // Only screenshots with overlays read from the presentation image.
    return supported & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
}

enum class SdrPreference { Standard8, Standard10, Other8, Unsupported };
constexpr SdrPreference SdrFormatPriority(VkFormat format, VkColorSpaceKHR space) {
    if (format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_B8G8R8A8_UNORM) {
        return space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR ? SdrPreference::Standard8
                                                          : SdrPreference::Other8;
    }
    // The post-process shader supplies SDR gamma. These packed UNORM formats
    // accept its encoded output and are also supported by PNG readback.
    if (space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
        (format == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ||
         format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)) return SdrPreference::Standard10;
    return SdrPreference::Unsupported;
}

constexpr bool IsTransientSurfaceResult(VkResult result) {
    return result == VK_NOT_READY || result == VK_TIMEOUT || result == VK_ERROR_OUT_OF_DATE_KHR ||
           result == VK_ERROR_SURFACE_LOST_KHR || result == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR;
}

enum class Outcome { Success, Suboptimal, OutOfDate, SurfaceLost, DeviceLost };
constexpr bool MustRecreate(bool android, Outcome result) {
    switch(result) {
    case Outcome::Success:return false;
    // Android may return this persistently with the same extent/image count.
    // The image is still acquired/presented. Explicit resize and out-of-date
    // handling remain responsible for a real swapchain replacement.
    case Outcome::Suboptimal:return !android;
    case Outcome::OutOfDate:
    case Outcome::SurfaceLost:
    case Outcome::DeviceLost:return true;
    }
    return true;
}
}
