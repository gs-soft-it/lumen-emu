// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <span>
#include "common/logging/log.h"
#include "shader_recompiler/info.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"

namespace Vulkan {

using ResolvedSamplers = boost::container::small_vector<vk::Sampler, Shader::NUM_SAMPLERS>;

// Resolve current shader data once, before buffer writes or image transitions are recorded.
// Empty handles reserve the shader's original binding number for an unused declaration.
template <typename GetSampler>
bool ResolveSamplerBindings(std::span<const Shader::Info* const> stages, ResolvedSamplers& handles,
                            GetSampler&& get_sampler) {
    handles.clear();
    for (const auto* stage : stages) {
        if (!stage) {
            continue;
        }
        for (size_t slot = 0; slot < stage->samplers.size(); ++slot) {
            if (!stage->IsSamplerUsed(slot)) {
                handles.emplace_back();
                continue;
            }
            const auto& resource = stage->samplers[slot];
            const auto sharp = resource.GetSharp(*stage);
            const auto mip_mode = LiverpoolToVK::MipFilter(sharp.mip_filter);
            const auto handle = mip_mode ? get_sampler(sharp, resource.is_compare, *mip_mode)
                                         : vk::Sampler{};
            if (!handle) {
                static std::atomic_flag reported_mip{};
                static std::atomic_flag reported_color{};
                auto& reported = mip_mode ? reported_color : reported_mip;
                if (!reported.test_and_set(std::memory_order_relaxed)) {
                    const char* reason = mip_mode ? "unreadable sampler border color"
                                                  : "unsupported sampler mip filter";
                    LOG_WARNING(Render_Vulkan,
                                "Skipping GPU command with {}: "
                                "stage={} shader={:#x} slot={} raw0={:#018x} raw1={:#018x}",
                                reason, stage->stage, stage->pgm_hash, slot, sharp.raw0, sharp.raw1);
                }
                handles.clear();
                return false;
            }
            handles.push_back(handle);
        }
    }
    return true;
}

} // namespace Vulkan
