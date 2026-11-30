// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <optional>
#include "video_core/amdgpu/regs_depth.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/types.h"

namespace Vulkan {

inline vk::ImageAspectFlags BoundDepthStencilAspects(const AmdGpu::DepthBuffer& buffer,
                                                   const AmdGpu::DepthControl& control) {
    const bool depth = buffer.DepthValid();
    const bool stencil = buffer.StencilValid();
    if (!(control.depth_enable && depth) && !(control.stencil_enable && stencil)) {
        return {};
    }
    // The rasterizer binds a single view containing all valid aspects when
    // either guest test uses it. The matching pipeline must declare both.
    vk::ImageAspectFlags aspects{};
    if (depth) aspects |= vk::ImageAspectFlagBits::eDepth;
    if (stencil) aspects |= vk::ImageAspectFlagBits::eStencil;
    return aspects;
}

inline bool DepthSubresourcesOverlap(const VideoCore::SubresourceRange& a,
                                    const VideoCore::SubresourceRange& b) {
    return u64(a.base.level) < u64(b.base.level) + b.extent.levels &&
           u64(b.base.level) < u64(a.base.level) + a.extent.levels &&
           u64(a.base.layer) < u64(b.base.layer) + b.extent.layers &&
           u64(b.base.layer) < u64(a.base.layer) + a.extent.layers;
}

struct DepthAttachmentSampling {
    vk::ImageLayout layout;
    vk::AccessFlags2 access;
    vk::AttachmentStoreOp depth_store = vk::AttachmentStoreOp::eStore;
    vk::AttachmentStoreOp stencil_store = vk::AttachmentStoreOp::eStore;
};

inline bool StencilCanWrite(const AmdGpu::DepthControl& control,
                            const AmdGpu::StencilControl& ops,
                            const AmdGpu::StencilRefMask& front,
                            const AmdGpu::StencilRefMask& back) {
    using enum AmdGpu::StencilFunc;
    const bool front_writes = front.stencil_write_mask &&
        (ops.stencil_fail_front != Keep || ops.stencil_zpass_front != Keep ||
         ops.stencil_zfail_front != Keep);
    const bool back_writes = control.backface_enable && back.stencil_write_mask &&
        (ops.stencil_fail_back != Keep || ops.stencil_zpass_back != Keep ||
         ops.stencil_zfail_back != Keep);
    return control.stencil_enable && (front_writes || back_writes);
}

// Keep adjacent read-only draws in one scope whether or not the current shader samples
// the attachment. The shader read bit describes a superset of the possible reads.
inline DepthAttachmentSampling ReadOnlyDepthAttachment(bool has_stencil) {
    return {
        .layout = has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                              : vk::ImageLayout::eDepthReadOnlyOptimal,
        .access = vk::AccessFlagBits2::eDepthStencilAttachmentRead | vk::AccessFlagBits2::eShaderRead,
        .depth_store = vk::AttachmentStoreOp::eNone,
        .stencil_store = vk::AttachmentStoreOp::eNone,
    };
}

// The sampled aspect must stay read-only for the entire pass, including its load and store.
// The other aspect may still be updated, including by a guest fast clear.
inline std::optional<DepthAttachmentSampling> SharedDepthAttachmentSampling(
    vk::ImageAspectFlags sampled, bool has_stencil, bool depth_write, bool stencil_write,
    bool separate_attachment_access) {
    using A = vk::ImageAspectFlagBits;
    // Without separate attachment access, storing or clearing the companion aspect may
    // perform a read-modify-write on samples read by the shader.
    if (!sampled || (sampled & ~(A::eDepth | A::eStencil)) ||
        ((depth_write || stencil_write) && !separate_attachment_access) ||
        ((sampled & A::eDepth) && depth_write) ||
        (!has_stencil && (stencil_write || (sampled & A::eStencil))) ||
        ((sampled & A::eStencil) && stencil_write)) {
        return {};
    }
    auto state = ReadOnlyDepthAttachment(has_stencil);
    if (depth_write || stencil_write) {
        state.layout = depth_write ? vk::ImageLayout::eDepthAttachmentStencilReadOnlyOptimal
                                   : vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal;
        state.access |= vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
        if (depth_write) state.depth_store = vk::AttachmentStoreOp::eStore;
        if (stencil_write) state.stencil_store = vk::AttachmentStoreOp::eStore;
    }
    return state;
}

} // namespace Vulkan
