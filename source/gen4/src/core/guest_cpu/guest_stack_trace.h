// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>

namespace Core::GuestCpu {

struct X86StackFrame {
    std::uint64_t parent;
    std::uint64_t return_address;
};

// A guest can omit frame pointers or leave a damaged chain. Only follow aligned,
// ascending frames in the readable stack mapping containing the stopped RSP.
template <typename ReadFrame, typename Visit>
void VisitGuestCallers(std::uintptr_t rsp, std::uintptr_t rbp, std::uintptr_t stack_end,
                      ReadFrame read_frame, Visit visit) {
    for (std::size_t index = 0; index < 8; ++index) {
        if (!rbp || rbp % alignof(X86StackFrame) != 0 || rbp < rsp || rbp >= stack_end ||
            stack_end - rbp < sizeof(X86StackFrame)) {
            break;
        }
        X86StackFrame frame{};
        if (!read_frame(rbp, frame) || !frame.return_address) break;
        visit(frame.return_address);
        rsp = rbp + sizeof(frame);
        rbp = frame.parent;
    }
}

} // namespace Core::GuestCpu
