// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include "video_core/amdgpu/regs_texture.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Instance;
}

namespace VideoCore {

using BorderColorWords = std::array<u32, 4>;

struct SamplerKey {
    u64 raw0;
    u64 raw1;
    BorderColorWords border;

    bool operator==(const SamplerKey&) const = default;
};

struct SamplerKeyHash {
    size_t operator()(const SamplerKey& key) const noexcept;
};

class Sampler {
public:
    explicit Sampler(const Vulkan::Instance& instance, const AmdGpu::Sampler& sampler,
                     vk::BorderColor border_color, const BorderColorWords& border,
                     bool is_compare, vk::SamplerMipmapMode mip_mode);
    ~Sampler();

    Sampler(const Sampler&) = delete;
    Sampler& operator=(const Sampler&) = delete;

    Sampler(Sampler&&) = default;
    Sampler& operator=(Sampler&&) = default;

    vk::Sampler Handle() const noexcept {
        return *handle;
    }

private:
    vk::UniqueSampler handle;
};

} // namespace VideoCore
