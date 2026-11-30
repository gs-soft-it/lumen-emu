// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include "shader_recompiler/frontend/decode.h"

namespace {
using Shader::Gcn::GcnCodeSlice;
using Shader::Gcn::GcnDecodeContext;
using Shader::Gcn::Opcode;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename Operation>
void ExpectTruncated(Operation&& operation, const char* offset, const char* length) {
    try {
        operation();
    } catch (const std::runtime_error& error) {
        const std::string message{error.what()};
        Require(message.starts_with("Truncated GCN code:"), "Unexpected rejection reason");
        Require(message.find("base=0x") != std::string::npos, "Missing source base");
        Require(message.find("current=0x") != std::string::npos, "Missing source cursor");
        Require(message.find(offset) != std::string::npos, "Incorrect source offset");
        Require(message.find(length) != std::string::npos, "Incorrect source length");
        return;
    }
    throw std::runtime_error("Truncated GCN read was accepted");
}

const void* CountRead(void* owner, const u32* address, size_t) {
    ++*static_cast<unsigned*>(owner);
    return address;
}
} // namespace

int main() {
    try {
        // Every excluded word is backed by real storage. An unguarded read is
        // observable without relying on a segfault or on allocator padding.
        const std::array<u32, 3> words{0xd2000000, 0, 0xbf810000}; // 64-bit VOP3; endpgm
        unsigned reads{};
        GcnCodeSlice empty(words.data(), words.data(), CountRead, &reads);
        GcnDecodeContext decoder;
        Require(empty.atEnd(), "Empty code must be at end");
        ExpectTruncated([&] { decoder.decodeInstruction(empty); }, "offset=0x0", "length=0x0");
        Require(reads == 0, "Empty decode published out-of-span bytes");

        GcnCodeSlice partial64(words.data(), words.data() + 1, CountRead, &reads);
        ExpectTruncated([&] { decoder.decodeInstruction(partial64); }, "offset=0x0", "length=0x4");
        Require(reads == 1, "Truncated 64-bit instruction published beyond span");
        Require(partial64.Current() == words.data(), "Failed 64-bit read advanced cursor");

        const std::array<u32, 3> literal{0xbeeb03ff, 0x11223344, 0xbf810000};
        reads = 0;
        GcnCodeSlice partial_literal(literal.data(), literal.data() + 1, CountRead, &reads);
        ExpectTruncated([&] { decoder.decodeInstruction(partial_literal); }, "offset=0x4", "length=0x4");
        Require(reads == 2 && partial_literal.atEnd(), "Truncated literal escaped its span");

        reads = 0;
        GcnCodeSlice indexed(words.data(), words.data() + 1, CountRead, &reads);
        ExpectTruncated([&] { indexed.at(1); }, "offset=0x0", "length=0x4");
        ExpectTruncated([&] { indexed.at(std::numeric_limits<u32>::max()); }, "offset=0x0", "length=0x4");
        Require(reads == 0, "Out-of-range index invoked source reader");
        Require(indexed.at(0) == words[0] && reads == 1, "Valid indexed read changed");
        (void)indexed.readu32();
        ExpectTruncated([&] { indexed.readu32(); }, "offset=0x4", "length=0x4");
        Require(indexed.atEnd(), "Rejected read moved cursor past end");

        GcnCodeSlice valid_literal(literal.data(), literal.data() + literal.size());
        const auto move = decoder.decodeInstruction(valid_literal);
        Require(move.opcode == Opcode::S_MOV_B32 && move.length == 8 &&
                    move.src[0].code == literal[1], "Complete literal decoded incorrectly");
        Require(decoder.decodeInstruction(valid_literal).opcode == Opcode::S_ENDPGM &&
                    valid_literal.atEnd(), "Decode lost instruction alignment after literal");

        GcnCodeSlice valid64(words.data(), words.data() + words.size());
        Require(decoder.decodeInstruction(valid64).length == 8, "Complete 64-bit instruction changed");
        Require(decoder.decodeInstruction(valid64).opcode == Opcode::S_ENDPGM && valid64.atEnd(),
                "Decode lost instruction alignment after 64-bit encoding");

        // GCN instructions are only DWORD-aligned, including 64-bit encodings.
        alignas(8) const std::array<u32, 3> unaligned{0, 0x89abcdef, 0x01234567};
        GcnCodeSlice unaligned64(unaligned.data() + 1, unaligned.data() + 3);
        Require(unaligned64.readu64() == 0x0123456789abcdefULL && unaligned64.atEnd(),
                "DWORD-aligned 64-bit read changed bytes");
        std::puts("PASS shader decoder bounds: empty, truncated64/literal, indexed, cursor, valid64/literal, alignment");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL shader decoder bounds: %s\n", error.what());
        return 1;
    }
}
