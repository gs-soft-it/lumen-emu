// SPDX-License-Identifier: GPL-2.0-only
// The main image claims the high, identity-mapped part of the console user VA
// before dyld and malloc place native mappings. This segment takes no file data.
// From 0x7000000000 it leaves 4 GiB below the guest limit for ASLR and LINKEDIT.
.zerofill __LUMEN_GUEST,__arena,_lumen_mac_guest_va,0x8b00000000,14
.no_dead_strip _lumen_mac_guest_va
