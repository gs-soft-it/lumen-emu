// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstring>
#include <stdexcept>

#include "shader_recompiler/frontend/instruction.h"

namespace Shader::Gcn {

struct InstFormat {
    InstClass inst_class = InstClass::Undefined;
    InstCategory inst_category = InstCategory::Undefined;
    u32 src_count = 0;
    u32 dst_count = 0;
    ScalarType src_type = ScalarType::Undefined;
    ScalarType dst_type = ScalarType::Undefined;
};

InstEncoding GetInstructionEncoding(u32 token);

u32 GetEncodingLength(InstEncoding encoding);

InstFormat InstructionFormat(InstEncoding encoding, u32 opcode);

Opcode DecodeOpcode(u32 token);

class GcnCodeSlice {
public:
    using ResolveRead = const void* (*)(void*, const u32*, size_t);
    GcnCodeSlice(const u32* ptr, const u32* end, ResolveRead resolve = nullptr,
                 void* owner = nullptr)
        : m_begin(ptr), m_ptr(ptr), m_end(end), m_resolve(resolve), m_owner(owner) {}
    GcnCodeSlice(const GcnCodeSlice& other) = default;
    ~GcnCodeSlice() = default;

    u32 at(u32 id) const {
        RequireWords(id, 1);
        return Load<u32>(m_ptr + id);
    }

    u32 readu32() {
        RequireWords(0, 1);
        const auto value = Load<u32>(m_ptr);
        ++m_ptr;
        return value;
    }

    u64 readu64() {
        RequireWords(0, 2);
        const auto value = Load<u64>(m_ptr);
        m_ptr += 2;
        return value;
    }

    bool atEnd() const {
        return m_ptr == m_end;
    }

    const u32* Begin() const { return m_begin; }
    const u32* Current() const { return m_ptr; }
    const u32* End() const { return m_end; }

private:
    template <typename T>
    T Load(const u32* address) const {
        const void* source = m_resolve ? m_resolve(m_owner, address, sizeof(T)) : address;
        T value;
        std::memcpy(&value, source, sizeof(value));
        return value;
    }

    void RequireWords(u64 offset, u64 count) const {
        // Compare addresses before pointer arithmetic: fetch routines can have
        // an open-ended source, while offline/main programs have exact spans.
        const auto begin = reinterpret_cast<uintptr_t>(m_begin);
        const auto current = reinterpret_cast<uintptr_t>(m_ptr);
        const auto end = reinterpret_cast<uintptr_t>(m_end);
        const u64 available = current <= end ? (end - current) / sizeof(u32) : 0;
        if (current < begin || current > end || offset > available ||
            count > available - offset) {
            throw std::runtime_error(fmt::format(
                "Truncated GCN code: base={:#x} current={:#x} offset={:#x} length={:#x} "
                "read_offset={:#x} read_size={:#x}",
                begin, current, current >= begin ? current - begin : 0,
                end >= begin ? end - begin : 0, offset * sizeof(u32), count * sizeof(u32)));
        }
    }

    const u32* m_begin{};
    const u32* m_ptr{};
    const u32* m_end{};
    ResolveRead m_resolve{};
    void* m_owner{};
};

class GcnDecodeContext {
public:
    GcnInst decodeInstruction(GcnCodeSlice& code);

private:
    uint32_t getEncodingLength(InstEncoding encoding);
    uint32_t getOpMapOffset(InstEncoding encoding);
    uint32_t mapEncodingOp(InstEncoding encoding, Opcode opcode);
    void updateInstructionMeta(InstEncoding encoding);
    uint32_t getMimgModifier(Opcode opcode);
    void repairOperandType();

    OperandField getOperandField(uint32_t code);

    void decodeInstruction32(InstEncoding encoding, GcnCodeSlice& code);
    void decodeInstruction64(InstEncoding encoding, GcnCodeSlice& code);
    void decodeLiteralConstant(InstEncoding encoding, GcnCodeSlice& code);
    void decodeSubDwordAddressing(InstEncoding encoding, GcnCodeSlice& code);
    void decodeDataParallelPrimitive(InstEncoding encoding, GcnCodeSlice& code);

    // 32 bits encodings
    void decodeInstructionSOP1(uint32_t hexInstruction);
    void decodeInstructionSOPP(uint32_t hexInstruction);
    void decodeInstructionSOPC(uint32_t hexInstruction);
    void decodeInstructionSOPK(uint32_t hexInstruction);
    void decodeInstructionSOP2(uint32_t hexInstruction);
    void decodeInstructionVOP1(uint32_t hexInstruction);
    void decodeInstructionVOPC(uint32_t hexInstruction);
    void decodeInstructionVOP2(uint32_t hexInstruction);
    void decodeInstructionSMRD(uint32_t hexInstruction);
    void decodeInstructionVINTRP(uint32_t hexInstruction);
    // 64 bits encodings
    void decodeInstructionVOP3(uint64_t hexInstruction);
    void decodeInstructionVOP3P(uint64_t hexInstruction);
    void decodeInstructionMUBUF(uint64_t hexInstruction);
    void decodeInstructionMTBUF(uint64_t hexInstruction);
    void decodeInstructionMIMG(uint64_t hexInstruction);
    void decodeInstructionDS(uint64_t hexInstruction);
    void decodeInstructionEXP(uint64_t hexInstruction);

private:
    GcnInst m_instruction;
};

} // namespace Shader::Gcn
