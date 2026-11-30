# SPDX-License-Identifier: GPL-2.0-only
# Call only for main executables that use the ARM64 macOS guest address space.
function(lumen_reserve_mac_guest_address_space target)
  target_sources(${target} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/MacGuestAddressSpace.S")
  target_link_options(${target} PRIVATE
    "LINKER:-segaddr,__LUMEN_GUEST,0x7000000000"
    "LINKER:-segprot,__LUMEN_GUEST,---,---")
endfunction()
