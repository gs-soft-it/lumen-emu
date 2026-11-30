// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <xxhash.h>
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/texture_cache/texture_cache.h"

namespace VideoCore {

size_t SamplerKeyHash::operator()(const SamplerKey& key) const noexcept {
    static_assert(sizeof(key) == 2 * sizeof(u64) + sizeof(BorderColorWords));
    return XXH3_64bits(&key, sizeof(key));
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sampler,
                                     AmdGpu::BorderColorBuffer base, bool is_compare,
                                     vk::SamplerMipmapMode mip_mode) {
    auto border_color = Vulkan::LiverpoolToVK::BorderColor(sampler.border_color_type);
    SamplerKey key{sampler.raw0, sampler.raw1, {}};
    if (border_color == vk::BorderColor::eFloatCustomEXT) {
        // A sampler that cannot address its border never consumes the table.
        const auto uses_border = [](AmdGpu::ClampMode mode) {
            return mode >= AmdGpu::ClampMode::ClampHalfBorder;
        };
        if (!uses_border(sampler.clamp_x) && !uses_border(sampler.clamp_y) &&
            !uses_border(sampler.clamp_z)) {
            border_color = vk::BorderColor::eFloatTransparentBlack;
        } else if (!instance.IsCustomBorderColorSupported()) {
            border_color = vk::BorderColor::eFloatOpaqueBlack;
        } else {
            if (!base.base_addr) {
                return {};
            }
            const VAddr address =
                base.Address() + sampler.border_color_ptr.Value() * sizeof(key.border);
            auto* memory = Core::Memory::Instance();
            const auto generation = memory->MappingGeneration();
            const bool gpu_written = buffer_cache.IsRegionGpuModifiedExact(address, sizeof(key.border));
            if (gpu_written) {
                if (memory->GetMappedRangeSize(address, sizeof(key.border)) != sizeof(key.border) ||
                    !buffer_cache.ReadMemoryDirect(address, sizeof(key.border))) {
                    return {};
                }
            }
            if (!memory->TryReadGpuBacking(address, key.border.data(), sizeof(key.border)) ||
                (gpu_written && memory->MappingGeneration() != generation)) {
                return {};
            }
        }
    }
    const auto [it, inserted] = samplers[is_compare].try_emplace(
        key, instance, sampler, border_color, key.border, is_compare, mip_mode);
    return it->second.Handle();
}

Sampler::Sampler(const Vulkan::Instance& instance, const AmdGpu::Sampler& sampler,
                 vk::BorderColor border_color, const BorderColorWords& border, bool is_compare,
                 vk::SamplerMipmapMode mip_mode) {
    using namespace Vulkan;
    const bool anisotropy_enable = instance.IsAnisotropicFilteringSupported() &&
                                   (AmdGpu::IsAnisoFilter(sampler.xy_mag_filter) ||
                                    AmdGpu::IsAnisoFilter(sampler.xy_min_filter));
    const float max_anisotropy =
        anisotropy_enable ? std::clamp(sampler.MaxAniso(), 1.0f, instance.MaxSamplerAnisotropy())
                          : 1.0f;
    vk::SamplerCustomBorderColorCreateInfoEXT custom_color{
        .customBorderColor = vk::ClearColorValue{.float32 = std::bit_cast<std::array<float, 4>>(border)},
        .format = vk::Format::eR32G32B32A32Sfloat,
    };

    const vk::SamplerCreateInfo sampler_ci = {
        .pNext = border_color == vk::BorderColor::eFloatCustomEXT ? &custom_color : nullptr,
        .magFilter = LiverpoolToVK::Filter(sampler.xy_mag_filter),
        .minFilter = LiverpoolToVK::Filter(sampler.xy_min_filter),
        .mipmapMode = mip_mode,
        .addressModeU = LiverpoolToVK::ClampMode(sampler.clamp_x),
        .addressModeV = LiverpoolToVK::ClampMode(sampler.clamp_y),
        .addressModeW = LiverpoolToVK::ClampMode(sampler.clamp_z),
        .mipLodBias = std::clamp(sampler.LodBias(), -instance.MaxSamplerLodBias(),
                                 instance.MaxSamplerLodBias()),
        .anisotropyEnable = anisotropy_enable,
        .maxAnisotropy = max_anisotropy,
        .compareEnable = is_compare,
        .compareOp = LiverpoolToVK::DepthCompare(sampler.depth_compare_func),
        .minLod = sampler.MinLod(),
        .maxLod = sampler.MaxLod(),
        .borderColor = border_color,
        .unnormalizedCoordinates = false, // Handled in shader due to Vulkan limitations.
    };
    auto [sampler_result, smplr] = instance.GetDevice().createSamplerUnique(sampler_ci);
    ASSERT_MSG(sampler_result == vk::Result::eSuccess, "Failed to create sampler: {}",
               vk::to_string(sampler_result));
    handle = std::move(smplr);
}

Sampler::~Sampler() = default;

} // namespace VideoCore
