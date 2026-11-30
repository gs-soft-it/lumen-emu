// SPDX-FileCopyrightText: Copyright 2026 Lumen Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdio>
#include <initializer_list>
#include "video_core/renderer_vulkan/vk_swapchain_policy.h"
using namespace Vulkan::SwapchainPolicy;
int main() {
    constexpr auto color = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    constexpr auto read = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    constexpr auto write = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    static_assert(PresentationUsage(color) == color);
    static_assert(PresentationUsage(color | write) == color);
    static_assert(PresentationUsage(color | read | write) == (color | read));
    static_assert(PresentationUsage(read | write) == 0);
    constexpr auto sdr = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    constexpr auto hdr = VK_COLOR_SPACE_HDR10_ST2084_EXT;
    static_assert(SdrFormatPriority(VK_FORMAT_B8G8R8A8_UNORM, sdr) <
                  SdrFormatPriority(VK_FORMAT_A2B10G10R10_UNORM_PACK32, sdr));
    static_assert(SdrFormatPriority(VK_FORMAT_A2R10G10B10_UNORM_PACK32, sdr) <
                  SdrFormatPriority(VK_FORMAT_A2R10G10B10_UNORM_PACK32, hdr));
    static_assert(IsTransientSurfaceResult(VK_NOT_READY) && IsTransientSurfaceResult(VK_ERROR_SURFACE_LOST_KHR));
    static_assert(IsTransientSurfaceResult(VK_ERROR_OUT_OF_DATE_KHR) && IsTransientSurfaceResult(VK_ERROR_NATIVE_WINDOW_IN_USE_KHR));
    static_assert(!IsTransientSurfaceResult(VK_ERROR_FORMAT_NOT_SUPPORTED) && !IsTransientSurfaceResult(VK_ERROR_DEVICE_LOST));
    // Persistent suboptimal on either acquire or present must not churn the
    // Android swapchain, while an actual invalidation still requests recovery.
    for(unsigned frame=0;frame<128;++frame) {
        if(MustRecreate(true,Outcome::Suboptimal)||MustRecreate(true,Outcome::Success))return 1;
    }
    for(bool android:{false,true}) {
        if(MustRecreate(android,Outcome::Success)||!MustRecreate(android,Outcome::OutOfDate)||
            !MustRecreate(android,Outcome::SurfaceLost)||!MustRecreate(android,Outcome::DeviceLost))return 2;
    }
    if(!MustRecreate(false,Outcome::Suboptimal))return 3;
    std::puts("Swapchain format, usage, startup retry and presentation policies passed");
    return 0;
}
