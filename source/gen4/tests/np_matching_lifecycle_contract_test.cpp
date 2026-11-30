// SPDX-FileCopyrightText: Copyright 2026 Lumen Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <vector>
#include "core/libraries/np/np_matching2.h"
#include "core/loader/symbols_resolver.h"

namespace Matching = Libraries::Np::NpMatching2;
using State = Matching::Detail::MatchingLifecycle;
using Event = Matching::Detail::ContextEvent;
using Id = Matching::OrbisNpMatching2ContextId;

static void Check(bool value) {
    if (!value) throw std::runtime_error("NP matching lifecycle contract failed");
}

static void CheckErrorsAndOwnership() {
    State state;
    Id first = 0xa5a5, second{};
    Check(state.Create(true, &first) == Matching::ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED);
    Check(first == 0xa5a5);
    Check(state.Destroy(1) == Matching::ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED);
    Check(state.Start(1, false) == Matching::ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED);
    Check(state.Stop(1) == Matching::ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED);
    Check(state.Initialize() == 0);
    Check(state.Initialize() == Matching::ORBIS_NP_MATCHING2_ERROR_ALREADY_INITIALIZED);
    Check(state.Create(false, &first) == Matching::ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    Check(first == 0xa5a5);
    Check(state.Create(true, nullptr) == Matching::ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    Check(state.Destroy(0) == Matching::ORBIS_NP_MATCHING2_ERROR_INVALID_CONTEXT_ID);
    Check(state.Destroy(0xffff) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND);
    Check(state.Create(true, &first) == 0 && first != 0);
    Check(state.Create(true, &second) == 0 && second != first && second != 0);

    int marker{};
    Matching::OrbisNpMatching2RequestOptParam options{nullptr, &marker, 1000, 7, {}};
    Check(state.SetDefaultOptions(first, &options) == 0);
    Check(std::get<State::RequestAdmission>(state.AdmitRequest(first, nullptr)).options->arg == &marker);
    Check(!std::get<State::RequestAdmission>(state.AdmitRequest(second, nullptr)).options);
    auto resource = std::make_shared<int>(1);
    std::weak_ptr<int> owned = resource;
    Check(state.RegisterScopedHandler(first, State::CallbackSlot::Lobby,
        [resource](const void*) {}) == 0);
    resource.reset();
    Check(!owned.expired());
    int stale_responses{};
    Check(state.QueueResponse(first, [&] { ++stale_responses; }) == 0);
    Check(state.Destroy(first) == 0);
    Check(owned.expired());
    Check(state.Destroy(first) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND);
    Check(state.SetDefaultOptions(first, &options) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND);
    state.ProcessEvents();
    Check(stale_responses == 0);
    Check(state.Validate(second) == 0);
    Check(state.Terminate() == 0);
    Check(state.Validate(second) == Matching::ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED);
    Check(state.Terminate() == Matching::ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED);
    Check(state.Initialize() == 0);
    Check(state.Validate(second) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND);
    Check(state.Terminate() == 0);
}

static void CheckRequestAdmissionRetirement() {
    State state;
    Check(std::get<int>(state.AdmitRequest(1, nullptr)) == Matching::ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED);
    Check(state.Initialize() == 0);
    Id context{};
    Check(state.Create(true, &context) == 0);
    const auto without_options = std::get<State::RequestAdmission>(state.AdmitRequest(context, nullptr));
    Check(!without_options.options);
    Check(state.QueueResponse(context, without_options, {}) == 0);
    Check(state.Start(context, true) == 0);
    Check(state.Stop(context) == 0);
    // The same context still exists after stop; even a no-callback request must
    // fail its commit when its admission belongs to the previous generation.
    Check(state.QueueResponse(context, without_options, {}) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_STOPPED);
    Check(state.Start(context, true) == 0);
    Check(state.QueueResponse(context, without_options, [] { Check(false); }) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_STOPPED);
    const auto before_destroy = std::get<State::RequestAdmission>(state.AdmitRequest(context, nullptr));
    Check(state.Destroy(context) == 0);
    Check(state.QueueResponse(context, before_destroy, {}) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND);
    Check(std::get<int>(state.AdmitRequest(context, nullptr)) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND);
    // Force numeric ID reuse without a test-only registry hook. An old request
    // must never attach to that replacement context's callback queue.
    Id replacement{};
    for (u32 i = 0; i < std::numeric_limits<Id>::max(); ++i) {
        Check(state.Create(true, &replacement) == 0);
        if (replacement == context) break;
        Check(state.Destroy(replacement) == 0);
    }
    Check(replacement == context);
    Check(state.QueueResponse(replacement, before_destroy, [] { Check(false); }) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_STOPPED);
    const auto before_terminate = std::get<State::RequestAdmission>(state.AdmitRequest(replacement, nullptr));
    Check(state.Terminate() == 0);
    Check(state.QueueResponse(replacement, before_terminate, {}) == Matching::ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED);
    Check(state.Initialize() == 0);
    Check(state.QueueResponse(replacement, before_terminate, {}) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND);
    state.ProcessEvents();
    Check(state.Terminate() == 0);
}

static void CheckStopAndOfflineStart() {
    State state;
    Check(state.Initialize() == 0);
    Id context{};
    Check(state.Create(true, &context) == 0);
    Check(state.Stop(context) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_STARTED);
    std::vector<Event> events;
    Check(state.RegisterContextHandler([&](const Event& event) { events.push_back(event); }) == 0);
    Check(state.Start(context, false) == 0);
    Check(state.Start(context, false) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_ALREADY_STARTED);
    auto queued_resource = std::make_shared<int>(1);
    std::weak_ptr<int> queued = queued_resource;
    Check(state.QueueResponse(context, [queued_resource] { Check(false); }) == 0);
    queued_resource.reset();
    Check(state.Stop(context) == 0);
    Check(queued.expired());
    state.ProcessEvents();
    Check(events.size() == 1 && events[0].event == Matching::ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED);
    Check(events[0].cause == Matching::ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ACTION && events[0].errorCode == 0);
    Check(state.Stop(context) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_STARTED);
    Check(state.Start(context, false) == 0);
    state.ProcessEvents();
    Check(events.size() == 2 && events[1].event == Matching::ORBIS_NP_MATCHING2_CONTEXT_EVENT_START_OVER);
    Check(events[1].cause == Matching::ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ERROR);
    Check(events[1].errorCode == static_cast<int>(0x804101e2));
    Check(state.Stop(context) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_STARTED);
    Check(state.Destroy(context) == 0);
    Check(state.Terminate() == 0);
}

static void CheckCallbackReentryAndSnapshotRetirement() {
    State state;
    Check(state.Initialize() == 0);
    Id context{}, replacement{};
    Check(state.Create(true, &context) == 0);
    int calls{}, stale{}, fresh{};
    Check(state.RegisterContextHandler([&](const Event& event) {
        Check(event.contextId == context);
        ++calls;
        // Exercise the production queue's lock boundary. Destroy must invalidate
        // the response already in this ProcessEvents snapshot, and replacing a
        // handler/creating a context may enqueue work for the next check.
        Check(state.Destroy(context) == 0);
        Check(state.RegisterContextHandler({}) == 0);
        Check(state.Create(true, &replacement) == 0);
        Check(state.QueueResponse(replacement, [&] { ++fresh; }) == 0);
    }) == 0);
    Check(state.Start(context, false) == 0);
    Check(state.QueueResponse(context, [&] { ++stale; }) == 0);
    state.ProcessEvents();
    Check(calls == 1 && stale == 0 && fresh == 0);
    state.ProcessEvents();
    Check(fresh == 1);

    // Termination inside a callback also retires work in a detached snapshot.
    Check(state.QueueResponse(replacement, [&] { Check(state.Terminate() == 0); }) == 0);
    Check(state.QueueResponse(replacement, [&] { ++stale; }) == 0);
    state.ProcessEvents();
    Check(stale == 0);
    Check(state.Initialize() == 0);
    state.ProcessEvents();
    Check(stale == 0 && fresh == 1);
    Check(state.Terminate() == 0);
}

static void CheckProductionExportsAndErrors() {
    static_assert(std::is_same_v<decltype(&Matching::sceNpMatching2DestroyContext),
        int (PS4_SYSV_ABI *)(Id)>);
    static_assert(std::is_same_v<decltype(&Matching::sceNpMatching2ContextStop),
        int (PS4_SYSV_ABI *)(Id)>);
    static_assert(Matching::ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED == static_cast<int>(0x80550c03));
    static_assert(Matching::ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT == static_cast<int>(0x80550c0a));
    Core::Loader::SymbolsResolver symbols;
    Matching::RegisterLib(&symbols);
    for (const auto* nid : {"Nz-ZE7ur32I", "-f6M4caNe8k"}) {
        Core::Loader::SymbolResolver key{.name = nid, .library = "libSceNpMatching2",
            .library_version = 1, .module = "libSceNpMatching2",
            .type = Core::Loader::SymbolType::Function};
        const auto* registered = symbols.FindSymbol(key);
        Check(registered != nullptr);
#ifdef LUMEN_GEN4_ENABLE_FEX_GUEST_CPU
        Check(registered->hle_adapter && !registered->hle_fallback);
#endif
        key.library_version = 2;
        Check(symbols.FindSymbol(key) == nullptr);
    }
    Check(Matching::sceNpMatching2DestroyContext(1) == Matching::ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED);
    Check(Matching::sceNpMatching2Initialize(nullptr) == 0);
    Id context{0xa5a5};
    Check(Matching::sceNpMatching2CreateContextA(nullptr, &context) == Matching::ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT);
    Check(context == 0xa5a5);
    Matching::OrbisNpMatching2CreateContextParameterA parameter{1, 0, 0x10};
    Check(Matching::sceNpMatching2CreateContextA(&parameter, &context) == 0);
    Check(Matching::sceNpMatching2ContextStop(context) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_STARTED);
    Check(Matching::sceNpMatching2DestroyContext(context) == 0);
    Check(Matching::sceNpMatching2DestroyContext(context) == Matching::ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND);
    Check(Matching::sceNpMatching2Terminate() == 0);
}

int main() {
    CheckErrorsAndOwnership();
    CheckRequestAdmissionRetirement();
    CheckStopAndOfflineStart();
    CheckCallbackReentryAndSnapshotRetirement();
    CheckProductionExportsAndErrors();
    std::puts("NP matching context ownership, stop/destroy cleanup, offline event and reentrant dispatch contracts PASS");
}
