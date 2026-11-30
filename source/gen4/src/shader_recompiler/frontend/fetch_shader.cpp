// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <memory>
#include "common/assert.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/frontend/fetch_shader.h"

namespace Shader::Gcn {

/**
 * s_load_dwordx4 s[8:11], s[2:3], 0x00
 * s_load_dwordx4 s[12:15], s[2:3], 0x04
 * s_load_dwordx4 s[16:19], s[2:3], 0x08
 * s_waitcnt     lgkmcnt(0)
 * buffer_load_format_xyzw v[4:7], v0, s[8:11], 0 idxen
 * buffer_load_format_xyz v[8:10], v0, s[12:15], 0 idxen
 * buffer_load_format_xy v[12:13], v0, s[16:19], 0 idxen
 * s_waitcnt     0
 * s_setpc_b64   s[0:1]

 * s_load_dwordx4  s[4:7], s[2:3], 0x0
 * s_waitcnt       lgkmcnt(0)
 * buffer_load_format_xyzw v[4:7], v0, s[4:7], 0 idxen
 * s_load_dwordx4  s[4:7], s[2:3], 0x8
 * s_waitcnt       lgkmcnt(0)
 * buffer_load_format_xyzw v[8:11], v0, s[4:7], 0 idxen
 * s_waitcnt       vmcnt(0) & expcnt(0) & lgkmcnt(0)
 * s_setpc_b64     s[0:1]

 * A normal fetch shader looks like the above, the instructions are generated
 * using input semantics on cpu side. Load instructions can either be separate or interleaved
 * We take the reverse way, extract the original input semantics from these instructions.
 **/

static bool IsTypedBufferLoad(const Gcn::GcnInst& inst) {
    return inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_X ||
           inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_XY ||
           inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_XYZ ||
           inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_XYZW;
}

const u32* GetFetchShaderCode(const Info& info, u32 sgpr_base) {
    const u32* code;
    if (sgpr_base >= info.user_data.size() || info.user_data.size() - sgpr_base < 2)
        throw std::runtime_error("Fetch shader pointer exceeds user data");
    std::memcpy(&code, &info.user_data[sgpr_base], sizeof(code));
    info.RequireGuestSource(reinterpret_cast<VAddr>(code), sizeof(u32));
    return code;
}

namespace {
constexpr size_t MaxCachedWords = 256;

// The decoder peeks at an opcode before consuming it. Return the same captured
// bytes for both reads, even if publishing a subsequent page changes an earlier one.
struct FetchSource {
    const Info& info;
    const u32* base;
    std::array<u32, MaxCachedWords> words;
    size_t copied{};

    static const void* Read(void* context, const u32* address, size_t size) {
        auto& source = *static_cast<FetchSource*>(context);
        source.info.RequireGuestSource(reinterpret_cast<VAddr>(address), size);
        const size_t offset = (reinterpret_cast<VAddr>(address) -
                               reinterpret_cast<VAddr>(source.base)) / sizeof(u32);
        const size_t end = offset + size / sizeof(u32);
        if (end > MaxCachedWords) return address;
        if (end > source.copied) {
            std::memcpy(source.words.data() + source.copied, source.base + source.copied,
                        (end - source.copied) * sizeof(u32));
            source.copied = end;
        }
        return source.words.data() + offset;
    }
};

struct FetchCacheEntry {
    VAddr address{};
    std::vector<u32> words;
    FetchShaderData parsed;

    bool Matches(const Info& info, VAddr base) const {
        if (address != base) return false;
        // A shorter replacement can return before an old continuation page.
        // Publish and compare each page before asking for the next one.
        auto expected = std::as_bytes(std::span{words});
        while (!expected.empty()) {
            const size_t chunk = std::min(expected.size(), Info::GuestSourcePageSize -
                                         (base % Info::GuestSourcePageSize));
            info.RequireGuestSource(base, chunk);
            if (std::memcmp(reinterpret_cast<const void*>(base), expected.data(), chunk) != 0)
                return false;
            expected = expected.subspan(chunk);
            base += chunk;
        }
        return true;
    }
};
} // namespace

std::optional<FetchShaderData> ParseFetchShader(const Shader::Info& info) {
    if (!info.has_fetch_shader) return std::nullopt;

    const auto* code = GetFetchShaderCode(info, info.fetch_shader_sgpr_base);
    const VAddr address = reinterpret_cast<VAddr>(code);
    // No host or guest pointers are dereferenced from the cache. The VM reader
    // validates the current mapping and publishes dirty bytes for every query.
    static thread_local std::array<std::shared_ptr<const FetchCacheEntry>, 32> cache;
    auto& slot = cache[((address >> 2) ^ (address >> 7) ^ (address >> 12)) % cache.size()];
    // Publication may run callbacks. Keep this snapshot alive across them.
    if (const auto entry = slot; info.guest_source_reader && entry && entry->Matches(info, address)) {
        return entry->parsed;
    }

    FetchSource source{.info = info, .base = code};
    GcnCodeSlice code_slice(code, code + std::numeric_limits<u32>::max(),
                            info.guest_source_reader ? FetchSource::Read : nullptr, &source);
    FetchShaderData data{};
    GcnDecodeContext decoder;

    struct VsharpLoad {
        u32 dword_offset{};
        u32 base_sgpr{};
    };
    std::array<VsharpLoad, 104> loads{};

    u32 semantic_index = 0;
    while (!code_slice.atEnd()) {
        const auto inst = decoder.decodeInstruction(code_slice);
        data.size += inst.length;

        if (inst.opcode == Opcode::S_SETPC_B64) {
            const auto consumed = reinterpret_cast<VAddr>(code_slice.Current()) - address;
            if (info.guest_source_reader && consumed == source.copied * sizeof(u32)) {
                std::vector<u32> words(source.words.begin(), source.words.begin() + source.copied);
                slot = std::make_shared<FetchCacheEntry>(address, std::move(words), data);
            }
            break;
        }

        if (inst.inst_class == InstClass::ScalarMemRd) {
            loads[inst.dst[0].code] = VsharpLoad{inst.control.smrd.offset, inst.src[0].code * 2};
            continue;
        }

        if (inst.opcode == Opcode::V_ADD_I32) {
            const auto vgpr = inst.dst[0].code;
            const auto sgpr = s8(inst.src[0].code);
            switch (vgpr) {
            case 0: // V0 is always the vertex offset
                data.vertex_offset_sgpr = sgpr;
                break;
            case 3: // V3 is always the instance offset
                data.instance_offset_sgpr = sgpr;
                break;
            default:
                UNREACHABLE();
            }
        }

        if (inst.inst_class == InstClass::VectorMemBufFmt) {
            // SRSRC is in units of 4 SPGRs while SBASE is in pairs of SGPRs
            const u32 base_sgpr = inst.src[2].code * 4;
            auto& attrib = data.attributes.emplace_back();
            attrib.semantic = semantic_index++;
            attrib.dest_vgpr = inst.src[1].code;
            attrib.num_elements = inst.control.mubuf.count;
            attrib.sgpr_base = loads[base_sgpr].base_sgpr;
            attrib.dword_offset = loads[base_sgpr].dword_offset;
            attrib.inst_offset = inst.control.mtbuf.offset;
            attrib.instance_data = inst.src[0].code;
            if (IsTypedBufferLoad(inst)) {
                attrib.data_format = inst.control.mtbuf.dfmt;
                attrib.num_format = inst.control.mtbuf.nfmt;
            }
        }
    }

    return data;
}

} // namespace Shader::Gcn
