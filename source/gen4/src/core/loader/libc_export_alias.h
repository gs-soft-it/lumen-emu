// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "core/loader/symbols_resolver.h"

namespace Core::Loader {

inline const SymbolRecord* FindLibcGuestExportAlias(const SymbolsResolver& exports,
                                                   const SymbolResolver& requested) {
    // Both CRT interfaces expose the same no-argument getter for the guest
    // uint16_t character-classification table. Reuse the loaded guest export
    // and its locale state; keep all other symbol identities exact.
    if (requested.name != "sUP1hBaouOw" || requested.library != "libSceLibcInternal" ||
        requested.library_version != 1 || requested.module != "libSceLibcInternal" ||
        requested.type != SymbolType::Function) {
        return nullptr;
    }
    auto target = requested;
    target.library = "libc";
    target.module = "libc";
    const auto* record = exports.FindSymbol(target);
    if (record == nullptr || record->virtual_address == 0) return nullptr;
#ifdef LUMEN_GEN4_ENABLE_FEX_GUEST_CPU
    if (record->hle_adapter != nullptr) return nullptr;
#endif
    return record;
}

} // namespace Core::Loader
