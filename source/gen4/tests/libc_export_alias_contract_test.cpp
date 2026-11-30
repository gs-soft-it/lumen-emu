// SPDX-FileCopyrightText: Copyright 2026 Lumen Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include "core/loader/libc_export_alias.h"
#ifdef LUMEN_GEN4_ENABLE_FEX_GUEST_CPU
#include "core/guest_cpu/hle_call_adapter.h"
#endif
#include <array>
#include <cstdio>
#include <cstdlib>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line=%d: %s\n", __LINE__, #x); std::abort(); } } while (0)

namespace {
using namespace Core::Loader;

SymbolResolver Requested() {
    return {.name = "sUP1hBaouOw", .nidName = "_Getpctype",
            .library = "libSceLibcInternal", .library_version = 1,
            .module = "libSceLibcInternal", .type = SymbolType::Function};
}

SymbolResolver Provider() {
    auto provider = Requested();
    provider.library = "libc";
    provider.module = "libc";
    return provider;
}

// This address identifies a real registered export. These resolver-only tests
// never invoke it or manufacture a response from the emulated interface.
alignas(16) const std::array<u8, 16> ExportIdentity{};
const u64 ExportAddress = reinterpret_cast<u64>(ExportIdentity.data());

void CheckExactProvider() {
    const auto request = Requested();
    const auto provider = Provider();
    SymbolsResolver exports;
    exports.AddSymbol(provider, ExportAddress);
    const auto* exact = exports.FindSymbol(provider);
    CHECK(exact != nullptr && exact->virtual_address == ExportAddress);
    CHECK(exact->name == SymbolsResolver::GenerateName(provider));
    CHECK(exact->nid_name == provider.nidName);
#ifdef LUMEN_GEN4_ENABLE_FEX_GUEST_CPU
    CHECK(exact->hle_adapter == nullptr && !exact->hle_fallback);
#endif
    CHECK(exports.FindSymbol(request) == nullptr);
    CHECK(FindLibcGuestExportAlias(exports, request) == exact);
    CHECK(exports.FindSymbol(request) == nullptr);
    CHECK(exports.FindSymbol(provider) == exact && exports.GetSize() == 1);
    CHECK(exact->virtual_address == ExportAddress && exact->nid_name == provider.nidName);

    // An ordinary exact registration remains exact, without requiring or
    // broadening the explicit compatibility alias path.
    SymbolsResolver direct;
    direct.AddSymbol(request, ExportAddress);
    CHECK(direct.FindSymbol(request) != nullptr);
    CHECK(FindLibcGuestExportAlias(direct, request) == nullptr);
}

void CheckAbsentAndNullProviders() {
    SymbolsResolver absent;
    CHECK(absent.FindSymbol(Requested()) == nullptr);
    CHECK(FindLibcGuestExportAlias(absent, Requested()) == nullptr);
    CHECK(absent.GetSize() == 0);

    SymbolsResolver nullProvider;
    nullProvider.AddSymbol(Provider(), 0);
    CHECK(nullProvider.FindSymbol(Provider()) != nullptr);
    CHECK(FindLibcGuestExportAlias(nullProvider, Requested()) == nullptr);
    CHECK(nullProvider.GetSize() == 1);
}

template <typename Reject>
void CheckIdentityVariants(const SymbolResolver& baseline, Reject reject) {
    auto changed = baseline;
    changed.name = "otherNid0000";
    reject(changed);
    changed = baseline;
    changed.library = baseline.library + "Other";
    reject(changed);
    changed = baseline;
    changed.module = baseline.module + "Other";
    reject(changed);
    for (const u16 version : {u16{0}, u16{2}}) {
        changed = baseline;
        changed.library_version = version;
        reject(changed);
    }
    for (const auto type : {SymbolType::Unknown, SymbolType::Object,
                            SymbolType::Tls, SymbolType::NoType}) {
        changed = baseline;
        changed.type = type;
        reject(changed);
    }
}

void CheckRequestedIdentity() {
    SymbolsResolver exports;
    exports.AddSymbol(Provider(), ExportAddress);
    CheckIdentityVariants(Requested(), [&](const SymbolResolver& request) {
        CHECK(exports.FindSymbol(request) == nullptr);
        CHECK(FindLibcGuestExportAlias(exports, request) == nullptr);
        CHECK(exports.GetSize() == 1);
    });
    // The alias is directional: requesting libc does not select the internal
    // library, nor can another symbol use this as a general library fallback.
    CHECK(FindLibcGuestExportAlias(exports, Provider()) == nullptr);
}

void CheckProviderIdentity() {
    CheckIdentityVariants(Provider(), [&](const SymbolResolver& provider) {
        SymbolsResolver exports;
        exports.AddSymbol(provider, ExportAddress);
        CHECK(exports.FindSymbol(provider) != nullptr);
        CHECK(exports.FindSymbol(Requested()) == nullptr);
        CHECK(FindLibcGuestExportAlias(exports, Requested()) == nullptr);
        CHECK(exports.GetSize() == 1);
    });
}

void CheckHleProviderRejected() {
#ifdef LUMEN_GEN4_ENABLE_FEX_GUEST_CPU
    SymbolsResolver exports;
    exports.AddFunction(Provider(), Core::GuestCpu::MakeUnsupportedHleCallAdapter());
    const auto* provider = exports.FindSymbol(Provider());
    CHECK(provider != nullptr && provider->hle_adapter != nullptr);
    CHECK(FindLibcGuestExportAlias(exports, Requested()) == nullptr);

    // A mixed record is still an HLE provider even if it carries a nonzero
    // address. Exercise that independent guard through the real stored record.
    auto* mixed = const_cast<SymbolRecord*>(provider);
    mixed->virtual_address = ExportAddress;
    CHECK(FindLibcGuestExportAlias(exports, Requested()) == nullptr);
    CHECK(exports.FindSymbol(Provider()) == provider && exports.GetSize() == 1);
#endif
}
} // namespace

int main() {
    CheckExactProvider();
    CheckAbsentAndNullProviders();
    CheckRequestedIdentity();
    CheckProviderIdentity();
    CheckHleProviderRejected();
    std::puts("Libc guest export alias contracts PASS: exact provider identity, narrow request identity, strict resolver unchanged and absent/null/HLE providers denied");
}
