// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

#include "common/read_self_memory.h"
#include "core/guest_cpu/guest_stack_trace.h"

namespace {

void Require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}

} // namespace

int main() {
    using Core::GuestCpu::VisitGuestCallers;
    using Core::GuestCpu::X86StackFrame;
    std::array<X86StackFrame, 10> stack{};
    const auto base = reinterpret_cast<std::uintptr_t>(stack.data());
    const auto end = base + sizeof(stack);
    for (std::size_t index = 0; index < stack.size(); ++index) {
        stack[index] = {base + (index + 1) * sizeof(X86StackFrame), 0x2000 + index};
    }
    unsigned reads = 0;
    const auto read = [&](std::uintptr_t address, X86StackFrame& frame) {
        ++reads;
        int error{};
        return Common::ReadSelfMemory(address, &frame, sizeof(frame), error) == sizeof(frame);
    };
    std::vector<std::uint64_t> callers;
    const auto walk = [&](std::uintptr_t rsp, std::uintptr_t rbp, std::uintptr_t limit) {
        callers.clear();
        reads = 0;
        VisitGuestCallers(rsp, rbp, limit, read,
                          [&](std::uint64_t address) { callers.push_back(address); });
    };
    walk(base, base, end);
    Require(reads == 8 && callers.size() == 8 && callers.front() == 0x2000 &&
                callers.back() == 0x2007, "Frame at RSP and bounded callers");
    stack[1].parent = base;
    walk(base, base, end);
    Require(reads == 2 && callers.size() == 2, "Cyclic frame chain");
    stack[0].return_address = 0;
    walk(base, base, end);
    Require(reads == 1 && callers.empty(), "Missing return address");
    walk(base, base + 1, end);
    Require(!reads, "Unaligned frame");
    walk(base + 8, base, end);
    Require(!reads, "Frame below stopped RSP");
    walk(base, end - 8, end);
    Require(!reads, "Truncated frame at mapping boundary");
    walk(base, UINTPTR_MAX - 7, UINTPTR_MAX);
    Require(!reads, "Frame at overflowing address");
    walk(8, 8, 32);
    Require(reads == 1 && callers.empty(), "Inaccessible frame must not fault the host");
}
