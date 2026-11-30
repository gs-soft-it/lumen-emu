// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>

#include "common/logging/log.h"
#include "core/emulator_settings.h"
#ifdef LUMEN_GEN4_ENABLE_FEX_GUEST_CPU
#include "core/guest_cpu/guest_callback_scratch.h"
#endif
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/np/np_guest_callback.h"
#include "core/libraries/np/np_manager.h"
#include "core/libraries/np/np_matching2.h"
#include "core/libraries/np/np_matching2_compat.h"
#include "core/libraries/np/np_types.h"
#include "core/libraries/system/userservice.h"

namespace Libraries::Np::NpMatching2 {

static Detail::MatchingLifecycle lifecycle;

struct NpMatching2LobbyEvent {
    OrbisNpMatching2ContextId contextId;
    OrbisNpMatching2LobbyId lobbyId;
    OrbisNpMatching2Event event;
    void* data;
};
struct NpMatching2RoomEvent {
    OrbisNpMatching2ContextId contextId;
    OrbisNpMatching2RoomId roomId;
    OrbisNpMatching2Event event;
    void* data;
};

int PS4_SYSV_ABI sceNpMatching2CreateContext(const OrbisNpMatching2CreateContextParameter* param,
                                             OrbisNpMatching2ContextId* ctxId) {
    return lifecycle.Create(param && param->size == sizeof(*param) && param->npId &&
        param->npCommunicationId && param->npPassphrase, ctxId);
}

int PS4_SYSV_ABI sceNpMatching2CreateContextA(const OrbisNpMatching2CreateContextParameterA* param,
                                              OrbisNpMatching2ContextId* ctxId) {
    return lifecycle.Create(param && param->size == sizeof(*param), ctxId);
}

int PS4_SYSV_ABI sceNpMatching2DestroyContext(OrbisNpMatching2ContextId ctxId) {
    return lifecycle.Destroy(ctxId);
}

struct OrbisNpMatching2CreateJoinRoomRequestA {
    u16 maxSlot;
    OrbisNpMatching2TeamId teamId;
    u8 pad[5];
    OrbisNpMatching2Flags flags;
    OrbisNpMatching2WorldId worldId;
    OrbisNpMatching2LobbyId lobbyId;
    void* roomPasswd;
    void* passwdSlotMask;
    void* groupConfig;
    u64 groupConfigs;
    void* joinGroupLabel;
    Libraries::Np::OrbisNpAccountId* allowedUser;
    u64 allowedUsers;
    Libraries::Np::OrbisNpAccountId* blockedUser;
    u64 blockedUsers;
    void* internalBinAttr;
    u64 internalBinAttrs;
    void* externalSearchIntAttr;
    u64 externalSearchIntAttrs;
    void* externalSearchBinAttr;
    u64 externalSearchBinAttrs;
    void* externalBinAttr;
    u64 externalBinAttrs;
    void* memberInternalBinAttr;
    u64 memberInternalBinAttrs;
    void* signalingParam;
};

static_assert(sizeof(OrbisNpMatching2CreateJoinRoomRequestA) == 184);

struct OrbisNpMatching2RoomDataInternal {
    u16 publicSlots;
    u16 privateSlots;
    u16 openPublicSlots;
    u16 openPrivateSlots;
    u16 maxSlot;
    OrbisNpMatching2ServerId serverId;
    OrbisNpMatching2WorldId worldId;
    OrbisNpMatching2LobbyId lobbyId;
    OrbisNpMatching2RoomId roomId;
    u64 passwdSlotMask;
    u64 joinedSlotMask;
    void* roomGroup;
    u64 roomGroups;
    OrbisNpMatching2Flags flags;
    u8 pad[4];
    void* internalBinAttr;
    u64 internalBinAttrs;
};

struct OrbisNpMatching2RoomMemberDataInternalA {
    OrbisNpMatching2RoomMemberDataInternalA* next;
    u64 joinDateTicks;
    Libraries::Np::OrbisNpPeerAddressA user;
    Libraries::Np::OrbisNpOnlineId onlineId;
    u8 pad[4];
    OrbisNpMatching2RoomMemberId memberId;
    OrbisNpMatching2TeamId teamId;
    OrbisNpMatching2NatType natType;
    OrbisNpMatching2Flags flags;
    void* roomGroup;
    void* roomMemberInternalBinAttr;
    u64 roomMemberInternalBinAttrs;
};

struct OrbisNpMatching2RoomMemberDataInternalListA {
    OrbisNpMatching2RoomMemberDataInternalA* members;
    u64 membersNum;
    OrbisNpMatching2RoomMemberDataInternalA* me;
    OrbisNpMatching2RoomMemberDataInternalA* owner;
};

struct OrbisNpMatching2CreateJoinRoomResponseA {
    OrbisNpMatching2RoomDataInternal* roomData;
    OrbisNpMatching2RoomMemberDataInternalListA members;
};

int PS4_SYSV_ABI sceNpMatching2CreateJoinRoomA(OrbisNpMatching2ContextId ctxId,
                                               OrbisNpMatching2CreateJoinRoomRequestA* request,
                                               OrbisNpMatching2RequestOptParam* requestOpt,
                                               OrbisNpMatching2RequestId* requestId) {
    LOG_DEBUG(Lib_NpMatching2, "called, ctxId = {}, requestOpt = {}", ctxId, fmt::ptr(requestOpt));

    if (const int error = lifecycle.Validate(ctxId)) return error;
    if (!request || !requestId) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    }

    LOG_DEBUG(Lib_NpMatching2,
              "maxSlot = {}, teamId = {}, worldId = {}, lobbyId = {}, groupConfig = {}, "
              "joinGroupLabel = {}",
              request->maxSlot, request->teamId, request->worldId, request->lobbyId,
              request->groupConfig, request->joinGroupLabel);

    static std::atomic<OrbisNpMatching2RequestId> id = 10;
    const auto admitted = lifecycle.AdmitRequest(ctxId, requestOpt);
    if (const auto* error = std::get_if<int>(&admitted)) return *error;
    const auto& admission = std::get<Detail::MatchingLifecycle::RequestAdmission>(admitted);
    const auto reqIdCopy = id.fetch_add(1, std::memory_order_relaxed);
    int queue_error = 0;

    if (auto optParam = admission.options; optParam) {
        LOG_DEBUG(Lib_NpMatching2, "optParam.timeout = {}, optParam.appId = {}", optParam->timeout,
                  optParam->appId);
        auto requestCopy = *request;
        queue_error = lifecycle.QueueResponse(ctxId, admission, [=]() {
            Libraries::Np::OrbisNpOnlineId onlineId{};
            if (NpManager::sceNpGetOnlineId(1, &onlineId) != ORBIS_OK) {
                return;
            }

            OrbisNpMatching2RoomMemberDataInternalA me{
                nullptr,
                0,
                {0xace104e, Libraries::Np::OrbisNpPlatformType::PS4},
                onlineId,
                {0, 0, 0, 0},
                1,
                requestCopy.teamId,
                1,
                0,
                nullptr,
                nullptr,
                0};
            OrbisNpMatching2RoomDataInternal room{requestCopy.maxSlot,
                                                  0,
                                                  static_cast<u16>(requestCopy.maxSlot - 1u),
                                                  0,
                                                  15,
                                                  0xac,
                                                  requestCopy.worldId,
                                                  requestCopy.lobbyId,
                                                  0x10,
                                                  0,
                                                  0,
                                                  nullptr,
                                                  0,
                                                  0,
                                                  {0, 0, 0, 0},
                                                  nullptr,
                                                  0};
            OrbisNpMatching2CreateJoinRoomResponseA resp{&room, {&me, 1, &me, &me}};
#ifdef LUMEN_GEN4_ENABLE_FEX_GUEST_CPU
            if (optParam->callback != nullptr) {
                Core::GuestCpu::GuestCallbackScratch guest_me{me};
                Core::GuestCpu::GuestCallbackScratch guest_room{room};
                ASSERT_MSG(guest_me.Data() && guest_room.Data(),
                           "Unable to map NP matching room callback data");
                resp = {guest_room.Data(),
                        {guest_me.Data(), 1, guest_me.Data(), guest_me.Data()}};
                Core::GuestCpu::GuestCallbackScratch guest_response{resp};
                ASSERT_MSG(guest_response.Data(), "Unable to map NP matching response");
                InvokeNpCallback(optParam->callback, "NP matching request", ctxId, reqIdCopy,
                                 ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A, 0,
                                 guest_response.Data(), optParam->arg);
                return;
            }
#endif
            InvokeNpCallback(optParam->callback, "NP matching request", ctxId, reqIdCopy,
                             ORBIS_NP_MATCHING2_REQUEST_EVENT_CREATE_JOIN_ROOM_A, 0, &resp,
                             optParam->arg);
        });
    } else {
        queue_error = lifecycle.QueueResponse(ctxId, admission, {});
    }
    if (queue_error) return queue_error;
    *requestId = reqIdCopy;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpMatching2RegisterContextCallback(OrbisNpMatching2ContextCallback callback,
                                                       void* userdata) {
    if (!callback) return lifecycle.RegisterContextHandler({});
    return lifecycle.RegisterContextHandler([callback, userdata](const Detail::ContextEvent& event) {
        InvokeNpCallback(callback, "NP matching context", event.contextId, event.event,
                         event.cause, event.errorCode, userdata);
    });
}

using OrbisNpMatching2LobbyEventCallback =
    PS4_SYSV_ABI void (*)(OrbisNpMatching2ContextId contextId, OrbisNpMatching2LobbyId lobbyId,
                          OrbisNpMatching2Event event, void* data, void* userdata);

int PS4_SYSV_ABI sceNpMatching2RegisterLobbyEventCallback(
    OrbisNpMatching2ContextId ctxId, OrbisNpMatching2LobbyEventCallback callback, void* userdata) {
    if (!callback) return lifecycle.RegisterScopedHandler(ctxId,
        Detail::MatchingLifecycle::CallbackSlot::Lobby, {});
    return lifecycle.RegisterScopedHandler(ctxId,
        Detail::MatchingLifecycle::CallbackSlot::Lobby,
        [callback, userdata](const void* value) {
            const auto* arg = static_cast<const NpMatching2LobbyEvent*>(value);
        InvokeNpCallback(callback, "NP matching lobby", arg->contextId, arg->lobbyId, arg->event,
                         arg->data, userdata);
        });
}

using OrbisNpMatching2RoomEventCallback = PS4_SYSV_ABI void (*)(OrbisNpMatching2ContextId contextId,
                                                                OrbisNpMatching2RoomId roomId,
                                                                OrbisNpMatching2Event event,
                                                                void* data, void* userdata);

int PS4_SYSV_ABI sceNpMatching2RegisterRoomEventCallback(OrbisNpMatching2ContextId ctxId,
                                                         OrbisNpMatching2RoomEventCallback callback,
                                                         void* userdata) {
    if (!callback) return lifecycle.RegisterScopedHandler(ctxId,
        Detail::MatchingLifecycle::CallbackSlot::Room, {});
    return lifecycle.RegisterScopedHandler(ctxId,
        Detail::MatchingLifecycle::CallbackSlot::Room,
        [callback, userdata](const void* value) {
            const auto* arg = static_cast<const NpMatching2RoomEvent*>(value);
        InvokeNpCallback(callback, "NP matching room", arg->contextId, arg->roomId, arg->event,
                         arg->data, userdata);
        });
}

struct OrbisNpMatching2SignalingEvent {
    OrbisNpMatching2ContextId contextId;
    OrbisNpMatching2RoomId roomId;
    OrbisNpMatching2RoomMemberId roomMemberId;
    OrbisNpMatching2Event event;
    int errorCode;
};

using OrbisNpMatching2SignalingCallback =
    PS4_SYSV_ABI void (*)(OrbisNpMatching2ContextId contextId, OrbisNpMatching2RoomId roomId,
                          OrbisNpMatching2RoomMemberId roomMemberId, OrbisNpMatching2Event event,
                          int errorCode, void* userdata);

int PS4_SYSV_ABI sceNpMatching2RegisterSignalingCallback(OrbisNpMatching2ContextId ctxId,
                                                         OrbisNpMatching2SignalingCallback callback,
                                                         void* userdata) {
    if (!callback) return lifecycle.RegisterScopedHandler(ctxId,
        Detail::MatchingLifecycle::CallbackSlot::Signaling, {});
    return lifecycle.RegisterScopedHandler(ctxId,
        Detail::MatchingLifecycle::CallbackSlot::Signaling,
        [callback, userdata](const void* value) {
            const auto* arg = static_cast<const OrbisNpMatching2SignalingEvent*>(value);
        InvokeNpCallback(callback, "NP matching signaling", arg->contextId, arg->roomId,
                         arg->roomMemberId, arg->event, arg->errorCode, userdata);
        });
}

int PS4_SYSV_ABI sceNpMatching2ContextStart(OrbisNpMatching2ContextId ctxId, u64 timeout) {
    LOG_DEBUG(Lib_NpMatching2, "called, ctxId = {}, timeout = {}", ctxId, timeout);
    return lifecycle.Start(ctxId,
        EmulatorSettings.IsConnectedToNetwork() && EmulatorSettings.IsShadNetEnabled());
}

int PS4_SYSV_ABI sceNpMatching2ContextStop(OrbisNpMatching2ContextId ctxId) {
    return lifecycle.Stop(ctxId);
}

void ProcessEvents() { lifecycle.ProcessEvents(); }

int PS4_SYSV_ABI sceNpMatching2Initialize(OrbisNpMatching2InitializeParameter* param) {
    return lifecycle.Initialize([] {
        Libraries::Np::NpManager::RegisterNpCallback("NpMatching2", ProcessEvents);
    });
}

int PS4_SYSV_ABI sceNpMatching2Terminate() {
    return lifecycle.Terminate([] {
        Libraries::Np::NpManager::DeregisterNpCallback("NpMatching2");
    });
}

int PS4_SYSV_ABI sceNpMatching2SetDefaultRequestOptParam(
    OrbisNpMatching2ContextId ctxId, OrbisNpMatching2RequestOptParam* requestOpt) {
    return lifecycle.SetDefaultOptions(ctxId, requestOpt);
}

int PS4_SYSV_ABI sceNpMatching2GetServerId(OrbisNpMatching2ContextId ctxId,
                                           OrbisNpMatching2ServerId* serverId) {
    LOG_DEBUG(Lib_NpMatching2, "called, ctxId = {}", ctxId);

    if (const int error = lifecycle.Validate(ctxId)) return error;
    if (!serverId) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    }

    *serverId = 0xac;

    return ORBIS_OK;
}

struct OrbisNpMatching2World {
    OrbisNpMatching2World* next;
    OrbisNpMatching2WorldId worldId;
    u32 lobbiesNum;
    u32 maxLobbyMembersNum;
    u32 lobbyMembersNum;
    u32 roomsNum;
    u32 roomMembersNum;
    u8 pad[3];
};

struct OrbisNpMatching2GetWorldInfoListResponse {
    OrbisNpMatching2World* world;
    u64 worldNum;
};

int PS4_SYSV_ABI sceNpMatching2GetWorldInfoList(OrbisNpMatching2ContextId ctxId,
                                                OrbisNpMatching2GetWorldInfoListRequest* request,
                                                OrbisNpMatching2RequestOptParam* requestOpt,
                                                OrbisNpMatching2RequestId* requestId) {
    LOG_DEBUG(Lib_NpMatching2, "called, ctxId = {}, request.serverId = {}, requestOpt = {}", ctxId,
              request ? request->serverId : 0xFFFF, fmt::ptr(requestOpt));

    if (const int error = lifecycle.Validate(ctxId)) return error;
    if (!request || !requestId) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    }

    static std::atomic<OrbisNpMatching2RequestId> id = 1;
    const auto admitted = lifecycle.AdmitRequest(ctxId, requestOpt);
    if (const auto* error = std::get_if<int>(&admitted)) return *error;
    const auto& admission = std::get<Detail::MatchingLifecycle::RequestAdmission>(admitted);
    const auto reqIdCopy = id.fetch_add(1, std::memory_order_relaxed);
    int queue_error = 0;

    if (auto optParam = admission.options; optParam) {
        LOG_DEBUG(Lib_NpMatching2, "optParam.timeout = {}, optParam.appId = {}", optParam->timeout,
                  optParam->appId);
        queue_error = lifecycle.QueueResponse(ctxId, admission, [=]() {
            OrbisNpMatching2World w{nullptr, 1, 10, 0, 10, 0, {}};
            OrbisNpMatching2GetWorldInfoListResponse resp{&w, 1};
#ifdef LUMEN_GEN4_ENABLE_FEX_GUEST_CPU
            if (optParam->callback != nullptr) {
                Core::GuestCpu::GuestCallbackScratch guest_world{w};
                ASSERT_MSG(guest_world.Data(), "Unable to map NP matching world callback data");
                resp.world = guest_world.Data();
                Core::GuestCpu::GuestCallbackScratch guest_response{resp};
                ASSERT_MSG(guest_response.Data(), "Unable to map NP matching response");
                InvokeNpCallback(optParam->callback, "NP matching request", ctxId, reqIdCopy,
                                 ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST, 0,
                                 guest_response.Data(), optParam->arg);
                return;
            }
#endif
            InvokeNpCallback(optParam->callback, "NP matching request", ctxId, reqIdCopy,
                             ORBIS_NP_MATCHING2_REQUEST_EVENT_GET_WORLD_INFO_LIST, 0, &resp,
                             optParam->arg);
        });
    } else {
        queue_error = lifecycle.QueueResponse(ctxId, admission, {});
    }
    if (queue_error) return queue_error;
    *requestId = reqIdCopy;
    return ORBIS_OK;
}

struct OrbisNpMatching2PresenceOptionData {
    u8 data[16];
    u64 len;
};

struct OrbisNpMatching2LeaveRoomRequest {
    OrbisNpMatching2RoomId roomId;
    OrbisNpMatching2PresenceOptionData optData;
};

int PS4_SYSV_ABI sceNpMatching2LeaveRoom(OrbisNpMatching2ContextId ctxId,
                                         OrbisNpMatching2LeaveRoomRequest* request,
                                         OrbisNpMatching2RequestOptParam* requestOpt,
                                         OrbisNpMatching2RequestId* requestId) {
    LOG_DEBUG(Lib_NpMatching2, "called, ctxId = {}, requestOpt = {}", ctxId, fmt::ptr(requestOpt));

    if (const int error = lifecycle.Validate(ctxId)) return error;
    if (!request || !requestId) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    }

    static std::atomic<OrbisNpMatching2RequestId> id = 500;
    const auto admitted = lifecycle.AdmitRequest(ctxId, requestOpt);
    if (const auto* error = std::get_if<int>(&admitted)) return *error;
    const auto& admission = std::get<Detail::MatchingLifecycle::RequestAdmission>(admitted);
    const auto reqIdCopy = id.fetch_add(1, std::memory_order_relaxed);
    int queue_error = 0;

    if (auto optParam = admission.options; optParam) {
        LOG_DEBUG(Lib_NpMatching2, "optParam.timeout = {}, optParam.appId = {}", optParam->timeout,
                  optParam->appId);
        queue_error = lifecycle.QueueResponse(ctxId, admission, [=]() {
            InvokeNpCallback(optParam->callback, "NP matching request", ctxId, reqIdCopy,
                             ORBIS_NP_MATCHING2_REQUEST_EVENT_LEAVE_ROOM, 0, nullptr, optParam->arg);
        });
    } else {
        queue_error = lifecycle.QueueResponse(ctxId, admission, {});
    }
    if (queue_error) return queue_error;
    *requestId = reqIdCopy;
    return ORBIS_OK;
}

struct OrbisNpMatching2RangeFilter {
    u32 start;
    u32 max;
};

struct OrbisNpMatching2SearchRoomRequest {
    int option;
    OrbisNpMatching2WorldId worldId;
    OrbisNpMatching2LobbyId lobbyId;
    OrbisNpMatching2RangeFilter rangeFilter;
    OrbisNpMatching2Flags flags1;
    OrbisNpMatching2Flags flags2;
    void* intFilter;
    u64 intFilters;
    void* binFilter;
    u64 binFilters;
    OrbisNpMatching2AttributeId* attr;
    u64 attrs;
};

struct OrbisNpMatching2Range {
    u32 start;
    u32 total;
    u32 results;
    u8 pad[4];
};

struct OrbisNpMatching2SearchRoomResponseA {
    OrbisNpMatching2Range range;
    void* roomDataExt;
};

int PS4_SYSV_ABI sceNpMatching2SearchRoom(OrbisNpMatching2ContextId ctxId,
                                          OrbisNpMatching2SearchRoomRequest* request,
                                          OrbisNpMatching2RequestOptParam* requestOpt,
                                          OrbisNpMatching2RequestId* requestId) {
    LOG_DEBUG(Lib_NpMatching2, "called, ctxId = {}, requestOpt = {}", ctxId, fmt::ptr(requestOpt));

    if (const int error = lifecycle.Validate(ctxId)) return error;
    if (!request || !requestId) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    }

    static std::atomic<OrbisNpMatching2RequestId> id = 1;
    const auto admitted = lifecycle.AdmitRequest(ctxId, requestOpt);
    if (const auto* error = std::get_if<int>(&admitted)) return *error;
    const auto& admission = std::get<Detail::MatchingLifecycle::RequestAdmission>(admitted);
    const auto reqIdCopy = id.fetch_add(1, std::memory_order_relaxed);
    int queue_error = 0;

    if (auto optParam = admission.options; optParam) {
        LOG_DEBUG(Lib_NpMatching2, "optParam.timeout = {}, optParam.appId = {}", optParam->timeout,
                  optParam->appId);
        auto requestCopy = *request;
        queue_error = lifecycle.QueueResponse(ctxId, admission, [=]() {
            OrbisNpMatching2SearchRoomResponseA resp{{0, 0, 0, {}}, nullptr};
#ifdef LUMEN_GEN4_ENABLE_FEX_GUEST_CPU
            if (optParam->callback != nullptr) {
                Core::GuestCpu::GuestCallbackScratch guest_response{resp};
                ASSERT_MSG(guest_response.Data(), "Unable to map NP matching response");
                InvokeNpCallback(optParam->callback, "NP matching request", ctxId, reqIdCopy,
                                 ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM_A, 0,
                                 guest_response.Data(), optParam->arg);
                return;
            }
#endif
            InvokeNpCallback(optParam->callback, "NP matching request", ctxId, reqIdCopy,
                             ORBIS_NP_MATCHING2_REQUEST_EVENT_SEARCH_ROOM_A, 0, &resp, optParam->arg);
        });
    } else {
        queue_error = lifecycle.QueueResponse(ctxId, admission, {});
    }
    if (queue_error) return queue_error;
    *requestId = reqIdCopy;
    return ORBIS_OK;
}

struct OrbisNpMatching2SetUserInfoRequest {
    OrbisNpMatching2ServerId serverId;
    u8 padding[6];
    void* userBinAttr;
    u64 userBinAttrs;
};

int PS4_SYSV_ABI sceNpMatching2SetUserInfo(OrbisNpMatching2ContextId ctxId,
                                           OrbisNpMatching2SetUserInfoRequest* request,
                                           OrbisNpMatching2RequestOptParam* requestOpt,
                                           OrbisNpMatching2RequestId* requestId) {
    LOG_DEBUG(Lib_NpMatching2, "called, ctxId = {}, requestOpt = {}", ctxId, fmt::ptr(requestOpt));

    if (const int error = lifecycle.Validate(ctxId)) return error;
    if (!request || !requestId) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    }

    static std::atomic<OrbisNpMatching2RequestId> id = 100;
    const auto admitted = lifecycle.AdmitRequest(ctxId, requestOpt);
    if (const auto* error = std::get_if<int>(&admitted)) return *error;
    const auto& admission = std::get<Detail::MatchingLifecycle::RequestAdmission>(admitted);
    const auto reqIdCopy = id.fetch_add(1, std::memory_order_relaxed);
    int queue_error = 0;

    if (auto optParam = admission.options; optParam) {
        LOG_DEBUG(Lib_NpMatching2, "optParam.timeout = {}, optParam.appId = {}", optParam->timeout,
                  optParam->appId);
        queue_error = lifecycle.QueueResponse(ctxId, admission, [=]() {
            InvokeNpCallback(optParam->callback, "NP matching request", ctxId, reqIdCopy,
                             ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_USER_INFO, 0, nullptr,
                             optParam->arg);
        });
    } else {
        queue_error = lifecycle.QueueResponse(ctxId, admission, {});
    }
    if (queue_error) return queue_error;
    *requestId = reqIdCopy;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpMatching2SendRoomMessage(OrbisNpMatching2ContextId ctxId, void* request,
                                               OrbisNpMatching2RequestOptParam* requestOpt,
                                               OrbisNpMatching2RequestId* requestId) {
    LOG_DEBUG(Lib_NpMatching2, "called, ctxId = {}, requestOpt = {}", ctxId, fmt::ptr(requestOpt));

    if (const int error = lifecycle.Validate(ctxId)) return error;
    if (!request || !requestId) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    }

    static std::atomic<OrbisNpMatching2RequestId> id = 1000;
    const auto admitted = lifecycle.AdmitRequest(ctxId, requestOpt);
    if (const auto* error = std::get_if<int>(&admitted)) return *error;
    const auto& admission = std::get<Detail::MatchingLifecycle::RequestAdmission>(admitted);
    const auto reqIdCopy = id.fetch_add(1, std::memory_order_relaxed);
    int queue_error = 0;

    if (auto optParam = admission.options; optParam) {
        LOG_DEBUG(Lib_NpMatching2, "optParam.timeout = {}, optParam.appId = {}", optParam->timeout,
                  optParam->appId);
        queue_error = lifecycle.QueueResponse(ctxId, admission, [=]() {
            InvokeNpCallback(optParam->callback, "NP matching request", ctxId, reqIdCopy,
                             ORBIS_NP_MATCHING2_REQUEST_EVENT_SEND_ROOM_MESSAGE, 0, nullptr,
                             optParam->arg);
        });
    } else {
        queue_error = lifecycle.QueueResponse(ctxId, admission, {});
    }
    if (queue_error) return queue_error;
    *requestId = reqIdCopy;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpMatching2SetRoomDataExternal(OrbisNpMatching2ContextId ctxId, void* request,
                                                   OrbisNpMatching2RequestOptParam* requestOpt,
                                                   OrbisNpMatching2RequestId* requestId) {
    LOG_DEBUG(Lib_NpMatching2, "called, ctxId = {}, requestOpt = {}", ctxId, fmt::ptr(requestOpt));

    if (const int error = lifecycle.Validate(ctxId)) return error;
    if (!request || !requestId) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    }

    static std::atomic<OrbisNpMatching2RequestId> id = 800;
    const auto admitted = lifecycle.AdmitRequest(ctxId, requestOpt);
    if (const auto* error = std::get_if<int>(&admitted)) return *error;
    const auto& admission = std::get<Detail::MatchingLifecycle::RequestAdmission>(admitted);
    const auto reqIdCopy = id.fetch_add(1, std::memory_order_relaxed);
    int queue_error = 0;

    if (auto optParam = admission.options; optParam) {
        LOG_DEBUG(Lib_NpMatching2, "optParam.timeout = {}, optParam.appId = {}", optParam->timeout,
                  optParam->appId);
        queue_error = lifecycle.QueueResponse(ctxId, admission, [=]() {
            InvokeNpCallback(optParam->callback, "NP matching request", ctxId, reqIdCopy,
                             ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_EXTERNAL, 0, nullptr,
                             optParam->arg);
        });
    } else {
        queue_error = lifecycle.QueueResponse(ctxId, admission, {});
    }
    if (queue_error) return queue_error;
    *requestId = reqIdCopy;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpMatching2SetRoomDataInternal(OrbisNpMatching2ContextId ctxId, void* request,
                                                   OrbisNpMatching2RequestOptParam* requestOpt,
                                                   OrbisNpMatching2RequestId* requestId) {
    LOG_DEBUG(Lib_NpMatching2, "called, ctxId = {}, requestOpt = {}", ctxId, fmt::ptr(requestOpt));

    if (const int error = lifecycle.Validate(ctxId)) return error;
    if (!request || !requestId) {
        return ORBIS_NP_MATCHING2_ERROR_INVALID_ARGUMENT;
    }

    static std::atomic<OrbisNpMatching2RequestId> id = 200;
    const auto admitted = lifecycle.AdmitRequest(ctxId, requestOpt);
    if (const auto* error = std::get_if<int>(&admitted)) return *error;
    const auto& admission = std::get<Detail::MatchingLifecycle::RequestAdmission>(admitted);
    const auto reqIdCopy = id.fetch_add(1, std::memory_order_relaxed);
    int queue_error = 0;

    if (auto optParam = admission.options; optParam) {
        LOG_DEBUG(Lib_NpMatching2, "optParam.timeout = {}, optParam.appId = {}", optParam->timeout,
                  optParam->appId);
        queue_error = lifecycle.QueueResponse(ctxId, admission, [=]() {
            InvokeNpCallback(optParam->callback, "NP matching request", ctxId, reqIdCopy,
                             ORBIS_NP_MATCHING2_REQUEST_EVENT_SET_ROOM_DATA_INTERNAL, 0, nullptr,
                             optParam->arg);
        });
    } else {
        queue_error = lifecycle.QueueResponse(ctxId, admission, {});
    }
    if (queue_error) return queue_error;
    *requestId = reqIdCopy;
    return ORBIS_OK;
}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("5lhvOqheFBA", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2GetRoomMemberDataInternal);
    LIB_FUNCTION("HoqTrkS9c5Q", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2SetRoomMemberDataInternal);
    LIB_FUNCTION("380EWm2DrVg", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2SignalingGetLocalNetInfo);
    LIB_FUNCTION("opDpl74pi2E", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2SendRoomChatMessage);

    LIB_FUNCTION("10t3e5+JPnU", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2Initialize);
    LIB_FUNCTION("Mqp3lJ+sjy4", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2Terminate);
    LIB_FUNCTION("YfmpW719rMo", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2CreateContext);
    LIB_FUNCTION("ajvzc8e2upo", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2CreateContextA);
    LIB_FUNCTION("V6KSpKv9XJE", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2CreateJoinRoomA);
    LIB_FUNCTION("fQQfP87I7hs", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2RegisterContextCallback);
    LIB_FUNCTION("4Nj7u5B5yCA", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2RegisterLobbyEventCallback);
    LIB_FUNCTION("p+2EnxmaAMM", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2RegisterRoomEventCallback);
    LIB_FUNCTION("0UMeWRGnZKA", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2RegisterSignalingCallback);
    LIB_FUNCTION("Nz-ZE7ur32I", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2DestroyContext);
    LIB_FUNCTION("-f6M4caNe8k", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2ContextStop);
    LIB_FUNCTION("7vjNQ6Z1op0", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2ContextStart);
    LIB_FUNCTION("LhCPctIICxQ", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2GetServerId);
    LIB_FUNCTION("rJNPJqDCpiI", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2GetWorldInfoList);
    LIB_FUNCTION("BD6kfx442Do", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2LeaveRoom);
    LIB_FUNCTION("+8e7wXLmjds", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2SetDefaultRequestOptParam);
    LIB_FUNCTION("VqZX7POg2Mk", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2SearchRoom);
    LIB_FUNCTION("Iw2h0Jrrb5U", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2SendRoomMessage);
    LIB_FUNCTION("meEjIdbjAA0", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2SetUserInfo);
    LIB_FUNCTION("q7GK98-nYSE", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2SetRoomDataExternal);
    LIB_FUNCTION("S9D8JSYIrjE", "libSceNpMatching2", 1, "libSceNpMatching2",
                 sceNpMatching2SetRoomDataInternal);
};

} // namespace Libraries::Np::NpMatching2
