// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <variant>
#include "common/types.h"
#include "core/libraries/np/np_types.h"

namespace Core::Loader {
class SymbolsResolver;
}

namespace Libraries::Np::NpMatching2 {

using OrbisNpMatching2AttributeId = u16;
using OrbisNpMatching2ContextId = u16;
using OrbisNpMatching2Event = u16;
using OrbisNpMatching2EventCause = u8;
using OrbisNpMatching2Flags = u32;
using OrbisNpMatching2LobbyId = u64;
using OrbisNpMatching2NatType = u8;
using OrbisNpMatching2RequestId = u32;
using OrbisNpMatching2RoomId = u64;
using OrbisNpMatching2RoomMemberId = u16;
using OrbisNpMatching2ServerId = u16;
using OrbisNpMatching2TeamId = u8;
using OrbisNpMatching2WorldId = u32;

using OrbisNpMatching2RequestCallback = PS4_SYSV_ABI void (*)(OrbisNpMatching2ContextId,
                                                              OrbisNpMatching2RequestId,
                                                              OrbisNpMatching2Event, int, void*,
                                                              void*);

using OrbisNpMatching2ContextCallback = PS4_SYSV_ABI void (*)(OrbisNpMatching2ContextId,
    OrbisNpMatching2Event, OrbisNpMatching2EventCause, int, void*);

struct OrbisNpMatching2CreateContextParameter {
    OrbisNpId* npId;
    void* npCommunicationId;
    void* npPassphrase;
    OrbisNpServiceLabel serviceLabel;
    u64 size;
};
struct OrbisNpMatching2CreateContextParameterA {
    s32 userId;
    OrbisNpServiceLabel serviceLabel;
    u64 size;
};
struct OrbisNpMatching2RequestOptParam {
    OrbisNpMatching2RequestCallback callback;
    void* arg;
    u32 timeout;
    u16 appId;
    u8 dummy[2];
};
struct OrbisNpMatching2InitializeParameter { u64 poolSize; };
static_assert(sizeof(OrbisNpMatching2CreateContextParameter) == 0x28);
static_assert(sizeof(OrbisNpMatching2CreateContextParameterA) == 0x10);

struct OrbisNpMatching2GetWorldInfoListRequest {
    OrbisNpMatching2ServerId serverId;
};

constexpr int ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED = 0x80550c03;
constexpr int ORBIS_NP_MATCHING2_ERROR_ALREADY_INITIALIZED = 0x80550c02;
constexpr int ORBIS_NP_MATCHING2_ERROR_CONTEXT_MAX = 0x80550c04;
constexpr int ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND = 0x80550c06;
constexpr int ORBIS_NP_MATCHING2_ERROR_CONTEXT_ALREADY_STARTED = 0x80550c07;
constexpr int ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_STARTED = 0x80550c08;
constexpr int ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT = 0x80550c0a;
constexpr int ORBIS_NP_MATCHING2_ERROR_INVALID_CONTEXT_ID = 0x80550c0b;
constexpr int ORBIS_NP_MATCHING2_ERROR_CONTEXT_STOPPED = 0x80550c2d;

constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM = 0x0101;
constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A = 0x7101;
constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST = 0x0002;
constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM_A = 0x7106;
constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_REQUEST_EVENT_LEAVE_ROOM = 0x0103;
constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_REQUEST_EVENT_SEND_ROOM_MESSAGE = 0x0108;
constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_EXTERNAL = 0x0004;
constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_INTERNAL = 0x1106;
constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_USER_INFO = 0x0007;
constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_CONTEXT_EVENT_START_OVER = 0x6F01;
constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED = 0x6F02;
constexpr OrbisNpMatching2Event ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED = 0x6F03;

constexpr OrbisNpMatching2EventCause ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ERROR = 10;
constexpr OrbisNpMatching2EventCause ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ACTION = 11;

namespace Detail {
struct ContextEvent {
    OrbisNpMatching2ContextId contextId;
    OrbisNpMatching2Event event;
    OrbisNpMatching2EventCause cause;
    int errorCode;
};

// The production dispatcher owns every context and queued completion. A token
// changes on stop/destroy/recreation so snapshots already taken by CheckCallback
// cannot deliver an old completion to a new context with the same numeric ID.
class MatchingLifecycle {
public:
    using ContextHandler = std::function<void(const ContextEvent&)>;
    using ScopedHandler = std::function<void(const void*)>;
    enum class CallbackSlot : size_t { Lobby, Room, Signaling };
    struct RequestAdmission {
        u64 generation;
        std::optional<OrbisNpMatching2RequestOptParam> options;
    };

    int Initialize(const std::function<void()>& register_dispatch = {}) {
        std::scoped_lock lock{mutex};
        if (initialized) return ORBIS_NP_MATCHING2_ERROR_ALREADY_INITIALIZED;
        initialized = true;
        if (register_dispatch) register_dispatch();
        return 0;
    }
    int Terminate(const std::function<void()>& unregister_dispatch = {}) {
        std::scoped_lock lock{mutex};
        if (!initialized) return ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED;
        initialized = false;
        pending.clear();
        contexts.clear();
        context_handler = {};
        if (unregister_dispatch) unregister_dispatch();
        return 0;
    }
    int Create(bool valid_parameters, OrbisNpMatching2ContextId* output) {
        std::scoped_lock lock{mutex};
        if (!initialized) return ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED;
        if (!valid_parameters || !output) return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
        for (u32 i = 0; i < std::numeric_limits<OrbisNpMatching2ContextId>::max(); ++i) {
            const auto id = next_id;
            if (++next_id == 0) next_id = 1;
            if (contexts.contains(id)) continue;
            contexts.emplace(id, Context{.generation = ++generation});
            *output = id;
            return 0;
        }
        return ORBIS_NP_MATCHING2_ERROR_CONTEXT_MAX;
    }
    int Validate(OrbisNpMatching2ContextId id) {
        std::scoped_lock lock{mutex};
        return ValidateLocked(id);
    }
    int Destroy(OrbisNpMatching2ContextId id) {
        std::scoped_lock lock{mutex};
        if (const int error = ValidateLocked(id)) return error;
        CancelLocked(id);
        contexts.erase(id);
        return 0;
    }
    int Start(OrbisNpMatching2ContextId id, bool online) {
        std::scoped_lock lock{mutex};
        if (const int error = ValidateLocked(id)) return error;
        auto& context = contexts.at(id);
        if (context.active) return ORBIS_NP_MATCHING2_ERROR_CONTEXT_ALREADY_STARTED;
        context.active = true;
        constexpr int ResolverTimedOut = 0x804101e2;
        pending.push_back({id, context.generation,
            ContextEvent{id, online ? ORBIS_NP_MATCHING2_CONTEXT_EVENT_STARTED
                                    : ORBIS_NP_MATCHING2_CONTEXT_EVENT_START_OVER,
                online ? ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ACTION
                       : ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ERROR,
                online ? 0 : ResolverTimedOut}, {}});
        return 0;
    }
    int Stop(OrbisNpMatching2ContextId id) {
        std::scoped_lock lock{mutex};
        if (const int error = ValidateLocked(id)) return error;
        auto& context = contexts.at(id);
        if (!context.active) return ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_STARTED;
        CancelLocked(id);
        context.active = false;
        context.generation = ++generation;
        pending.push_back({id, context.generation,
            ContextEvent{id, ORBIS_NP_MATCHING2_CONTEXT_EVENT_STOPPED,
                ORBIS_NP_MATCHING2_EVENT_CAUSE_CONTEXT_ACTION, 0}, {}});
        return 0;
    }
    int RegisterContextHandler(ContextHandler handler) {
        std::scoped_lock lock{mutex};
        if (!initialized) return ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED;
        context_handler = std::move(handler);
        return 0;
    }
    int RegisterScopedHandler(OrbisNpMatching2ContextId id, CallbackSlot slot, ScopedHandler handler) {
        std::scoped_lock lock{mutex};
        if (const int error = ValidateLocked(id)) return error;
        contexts.at(id).handlers[static_cast<size_t>(slot)] = std::move(handler);
        return 0;
    }
    int SetDefaultOptions(OrbisNpMatching2ContextId id, const OrbisNpMatching2RequestOptParam* options) {
        std::scoped_lock lock{mutex};
        if (const int error = ValidateLocked(id)) return error;
        if (!options) return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
        contexts.at(id).options = *options;
        return 0;
    }
    std::variant<int, RequestAdmission> AdmitRequest(OrbisNpMatching2ContextId id,
        const OrbisNpMatching2RequestOptParam* options) {
        std::scoped_lock lock{mutex};
        if (const int error = ValidateLocked(id)) return error;
        const auto& context = contexts.at(id);
        return RequestAdmission{context.generation,
            options ? std::optional{*options} : context.options};
    }
    int QueueResponse(OrbisNpMatching2ContextId id, const RequestAdmission& admission,
        std::function<void()> response) {
        std::scoped_lock lock{mutex};
        if (const int error = ValidateLocked(id)) return error;
        if (contexts.at(id).generation != admission.generation)
            return ORBIS_NP_MATCHING2_ERROR_CONTEXT_STOPPED;
        // A request without a callback still commits against the same context
        // lifetime; absent options must not hide concurrent stop or destruction.
        if (response) pending.push_back({id, admission.generation, {}, std::move(response)});
        return 0;
    }
    int QueueResponse(OrbisNpMatching2ContextId id, std::function<void()> response) {
        std::scoped_lock lock{mutex};
        if (const int error = ValidateLocked(id)) return error;
        pending.push_back({id, contexts.at(id).generation, {}, std::move(response)});
        return 0;
    }
    void ProcessEvents() {
        std::deque<Pending> snapshot;
        {
            std::scoped_lock lock{mutex};
            if (!initialized) return;
            snapshot.swap(pending);
        }
        // Preserve the original dispatch order: context transitions precede
        // request completions from the same CheckCallback snapshot.
        std::stable_partition(snapshot.begin(), snapshot.end(),
            [](const Pending& event) { return event.context_event.has_value(); });
        for (auto& event : snapshot) {
            std::function<void()> invoke;
            {
                std::scoped_lock lock{mutex};
                const auto context = contexts.find(event.id);
                if (!initialized || context == contexts.end() ||
                    context->second.generation != event.generation) continue;
                if (event.context_event) {
                    if (!context_handler) {
                        pending.push_back(std::move(event));
                        continue;
                    }
                    if (event.context_event->event == ORBIS_NP_MATCHING2_CONTEXT_EVENT_START_OVER)
                        context->second.active = false;
                    invoke = [handler = context_handler, value = *event.context_event] { handler(value); };
                } else invoke = std::move(event.response);
            }
            // This invocation is now in flight. Destruction/stop/termination
            // retire queued snapshots, but do not join a callback admitted on
            // another thread. Never retain a registry lock across guest HLE.
            if (invoke) invoke();
        }
    }
private:
    struct Context {
        u64 generation;
        bool active{};
        std::optional<OrbisNpMatching2RequestOptParam> options;
        std::array<ScopedHandler, 3> handlers;
    };
    struct Pending {
        OrbisNpMatching2ContextId id;
        u64 generation;
        std::optional<ContextEvent> context_event;
        std::function<void()> response;
    };
    int ValidateLocked(OrbisNpMatching2ContextId id) const {
        if (!initialized) return ORBIS_NP_MATCHING2_ERROR_NOT_INITIALIZED;
        if (id == 0) return ORBIS_NP_MATCHING2_ERROR_INVALID_CONTEXT_ID;
        return contexts.contains(id) ? 0 : ORBIS_NP_MATCHING2_ERROR_CONTEXT_NOT_FOUND;
    }
    void CancelLocked(OrbisNpMatching2ContextId id) {
        std::erase_if(pending, [id](const auto& event) { return event.id == id; });
    }
    std::mutex mutex;
    bool initialized{};
    OrbisNpMatching2ContextId next_id{1};
    u64 generation{};
    std::map<OrbisNpMatching2ContextId, Context> contexts;
    ContextHandler context_handler;
    std::deque<Pending> pending;
};
} // namespace Detail

int PS4_SYSV_ABI sceNpMatching2Initialize(OrbisNpMatching2InitializeParameter* param);
int PS4_SYSV_ABI sceNpMatching2Terminate();
int PS4_SYSV_ABI sceNpMatching2CreateContext(const OrbisNpMatching2CreateContextParameter* param,
    OrbisNpMatching2ContextId* context);
int PS4_SYSV_ABI sceNpMatching2CreateContextA(const OrbisNpMatching2CreateContextParameterA* param,
    OrbisNpMatching2ContextId* context);
int PS4_SYSV_ABI sceNpMatching2DestroyContext(OrbisNpMatching2ContextId context);
int PS4_SYSV_ABI sceNpMatching2ContextStart(OrbisNpMatching2ContextId context, u64 timeout);
int PS4_SYSV_ABI sceNpMatching2ContextStop(OrbisNpMatching2ContextId context);
int PS4_SYSV_ABI sceNpMatching2RegisterContextCallback(OrbisNpMatching2ContextCallback callback,
    void* userdata);

void RegisterLib(Core::Loader::SymbolsResolver* sym);
} // namespace Libraries::Np::NpMatching2
