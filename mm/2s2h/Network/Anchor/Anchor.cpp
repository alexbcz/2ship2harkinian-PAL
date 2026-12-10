#include "Anchor.h"

#ifdef ENABLE_MULTIPLAYER

#include <libultraship/bridge/consolevariablebridge.h>
#include <libultraship/libultraship.h>
#include <spdlog/spdlog.h>

#include "2s2h/GameInteractor/GameInteractor.h"
#include "2s2h/NameTag/NameTag.h"
#include "2s2h/ShipInit.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <queue>

using json = nlohmann::json;

extern "C" {
#include "functions.h"
#include "macros.h"
#include "regs.h"
#include "variables.h"
extern PlayState* gPlayState;
extern PlayerAgeProperties sPlayerAgeProperties[PLAYER_FORM_MAX];
extern FlexSkeletonHeader* gPlayerSkeletons[PLAYER_FORM_MAX];
void Player_DrawGameplay(PlayState* play, Player* player, s32 lod, Gfx* cullDList,
                        OverrideLimbDrawFlex overrideLimbDraw);
PlayerAnimationHeader* Player_GetIdleAnim(Player* player);
void Player_Anim_PlayOnceMorph(PlayState* play, Player* player, PlayerAnimationHeader* animation);
}

namespace {
constexpr uint32_t MAX_ROOM_MEMBERS = 100;
constexpr size_t MAX_VISIBLE_PLAYERS = 16;
constexpr auto PLAYER_UPDATE_INTERVAL = std::chrono::milliseconds(100);
constexpr auto CLOCK_UPDATE_INTERVAL = std::chrono::milliseconds(500);
constexpr auto PLAYER_STALE_INTERVAL = std::chrono::seconds(3);
constexpr auto CYCLE_RESET_COUNTDOWN = std::chrono::seconds(3);
constexpr const char* RELAY_HOST_DEFAULT = "192.168.1.24";
constexpr const char* ROOM_ID_DEFAULT = "carotte";
constexpr uint16_t RELAY_PORT_DEFAULT = 43383;
constexpr const char* PROTOCOL_VERSION = "2s2h-pal-coop-1";

json MakePosition(const PosRot& posRot) {
    return { { "pos", { { "x", posRot.pos.x }, { "y", posRot.pos.y }, { "z", posRot.pos.z } } },
             { "rot", { { "x", posRot.rot.x }, { "y", posRot.rot.y }, { "z", posRot.rot.z } } } };
}

PosRot ReadPosition(const json& value) {
    PosRot result{};
    if (value.contains("pos")) {
        const auto& pos = value["pos"];
        result.pos.x = pos.value("x", 0.0f);
        result.pos.y = pos.value("y", 0.0f);
        result.pos.z = pos.value("z", 0.0f);
    }
    if (value.contains("rot")) {
        const auto& rot = value["rot"];
        result.rot.x = rot.value("x", static_cast<s16>(0));
        result.rot.y = rot.value("y", static_cast<s16>(0));
        result.rot.z = rot.value("z", static_cast<s16>(0));
    }
    return result;
}

void ReadJointArray(const json& payload, const char* key, std::array<u8, PLAYER_LIMB_BUF_SIZE>& target) {
    if (!payload.contains(key) || !payload[key].is_array()) {
        return;
    }
    const auto& source = payload[key];
    const size_t count = std::min(source.size(), target.size());
    for (size_t i = 0; i < count; ++i) {
        target[i] = source[i].get<u8>();
    }
}

json MakeJointArray(const u8* source, size_t count) {
    json result = json::array();
    for (size_t i = 0; i < count; ++i) {
        result.push_back(source[i]);
    }
    return result;
}

uint32_t ReadClientId(const json& payload) {
    return payload.value("clientId", static_cast<uint32_t>(0));
}

bool IsSupportedDay(s16 day) {
    return day >= 1 && day <= 3;
}
}

static Anchor sAnchor;
Anchor* Anchor::Instance = &sAnchor;

void Anchor::RegisterHooks() {
    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnGameStateMainStart>([]() {
        Anchor::Instance->TickMainThread();
    });

    GameInteractor::Instance->RegisterGameHookForID<GameInteractor::OnActorUpdate>(ACTOR_PLAYER, [](Actor* actor) {
        if (actor == &GET_PLAYER(gPlayState)->actor) {
            Anchor::Instance->TickGameplay();
        }
    });

    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnSaveLoad>([](s16) {
        if (Anchor::Instance->isConnected) {
            Anchor::Instance->clientStateDirty = true;
            Anchor::Instance->SendLateJoinRequest();
        }
    });

    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnSceneInit>([](s8, s8) {
        if (Anchor::Instance->isConnected) {
            Anchor::Instance->clientStateDirty = true;
            Anchor::Instance->shouldRefreshActors = true;
        }
    });

    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnRoomInit>([](s8, s8) {
        if (Anchor::Instance->isConnected) {
            Anchor::Instance->clientStateDirty = true;
            Anchor::Instance->shouldRefreshActors = true;
        }
    });

    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnPlayDestroy>([]() {
        Anchor::Instance->shouldRefreshActors = true;
        Anchor::Instance->hasTimeSample = false;
    });

    GameInteractor::Instance->RegisterGameHookForID<GameInteractor::ShouldActorInit>(ACTOR_PLAYER,
        [](Actor* actor, bool*) {
            Anchor* anchor = Anchor::Instance;
            if (!anchor->isConnected || !anchor->refreshingActors) {
                return;
            }

            Actor_ChangeCategory(gPlayState, &gPlayState->actorCtx, actor, ACTORCAT_NPC);
            actor->id = ACTOR_ITEM_INBOX;
            actor->category = ACTORCAT_NPC;
            actor->init = DummyPlayer_Init;
            actor->update = DummyPlayer_Update;
            actor->draw = DummyPlayer_Draw;
            actor->destroy = DummyPlayer_Destroy;
        });
}

bool Anchor::EnableRoom() {
    if (isEnabled) {
        return true;
    }

    const std::string roomId = CVarGetString("gNetwork.Anchor.RoomId", ROOM_ID_DEFAULT);
    if (roomId.empty()) {
        status = "Enter a room ID first";
        return false;
    }

    const std::string host = CVarGetString("gNetwork.Anchor.Host", RELAY_HOST_DEFAULT);
    const int portValue = CVarGetInteger("gNetwork.Anchor.Port", RELAY_PORT_DEFAULT);
    const auto port = static_cast<uint16_t>(std::clamp(portValue, 1, 65535));
    ownClientId = static_cast<uint32_t>(CVarGetInteger("gNetwork.Anchor.LastClientId", 0));
    roomStatePublic.ownerClientId = 0;
    timelineOwnerKnown = false;
    if (!Network::Enable(host.c_str(), port)) {
        status = "Could not start the Anchor connection";
        return false;
    }

    status = "Connecting...";
    return true;
}

void Anchor::DisableRoom() {
    Network::Disable();
    clients.clear();
    ownClientId = 0;
    roomStatePublic.ownerClientId = 0;
    timelineOwnerKnown = false;
    cycleCountdownActive = false;
    cycleRequestSent = false;
    cycleResetAuthorized = false;
    shouldRefreshActors = true;
    wasConnected = false;
    lateJoinInfoReceived = false;
    hasTimeSample = false;
    nextLateJoinRequest = std::chrono::steady_clock::time_point{};
    lastPresenceTeam.clear();
    if (gPlayState != nullptr) {
        R_TIME_SPEED = gPlayState->envCtx.sceneTimeSpeed;
    }
    status = "Disconnected";
}

void Anchor::OnConnected() {
    handshakePending = true;
}

void Anchor::OnDisconnected() {
}

void Anchor::QueueAnchorPacket(json packet) {
    if (!isConnected) {
        return;
    }
    packet["clientId"] = ownClientId;
    Network::QueueOutgoingPacket(std::move(packet));
}

json Anchor::PrepRoomState() {
    return { { "ownerClientId", timelineOwnerKnown ? roomStatePublic.ownerClientId : ownClientId } };
}

std::string Anchor::GetPresenceTeam() const {
    if (!IsSaveLoaded()) {
        return "presence:lobby";
    }
    return "presence:" + std::to_string(gPlayState->sceneId) + ":" +
           std::to_string(gPlayState->roomCtx.curRoom.num);
}

json Anchor::PrepClientState() {
    const std::string configuredName = CVarGetString("gNetwork.Anchor.Name", "Player");
    json state = {
        { "name", configuredName.empty() ? "Player" : configuredName },
        { "clientVersion", PROTOCOL_VERSION },
        { "teamId", GetPresenceTeam() },
        { "online", true },
        { "isSaveLoaded", IsSaveLoaded() },
        { "sceneId", IsSaveLoaded() ? gPlayState->sceneId : static_cast<s16>(SCENE_MAX) },
        { "roomIndex", IsSaveLoaded() ? gPlayState->roomCtx.curRoom.num : static_cast<s8>(-1) },
        { "entrance", IsSaveLoaded() ? gSaveContext.save.entrance : 0 },
    };
    return state;
}

void Anchor::SendHandshake() {
    json packet = {
        { "type", "HANDSHAKE" },
        { "roomId", CVarGetString("gNetwork.Anchor.RoomId", ROOM_ID_DEFAULT) },
        { "roomState", PrepRoomState() },
        { "clientState", PrepClientState() },
    };
    QueueAnchorPacket(std::move(packet));
    status = "Connected; joining room...";
}

void Anchor::SendClientState() {
    if (!isConnected) {
        return;
    }
    QueueAnchorPacket({ { "type", "UPDATE_CLIENT_STATE" }, { "state", PrepClientState() } });
    lastPresenceTeam = GetPresenceTeam();
    clientStateDirty = false;
}

void Anchor::ProcessAllClientState(const json& payload) {
    if (!payload.contains("state") || !payload["state"].is_array()) {
        return;
    }

    std::map<uint32_t, AnchorClient> nextClients;
    for (const auto& entry : payload["state"]) {
        AnchorClient client;
        client.clientId = entry.value("clientId", static_cast<uint32_t>(0));
        client.name = entry.value("name", std::string("Player"));
        client.clientVersion = entry.value("clientVersion", std::string{});
        client.teamId = entry.value("teamId", std::string{});
        client.online = entry.value("online", false);
        client.self = entry.value("self", false);
        client.isSaveLoaded = entry.value("isSaveLoaded", false);
        client.sceneId = entry.value("sceneId", static_cast<s16>(SCENE_MAX));
        client.roomIndex = entry.value("roomIndex", static_cast<s8>(-1));
        client.entrance = entry.value("entrance", static_cast<s32>(0));

        const auto existing = clients.find(client.clientId);
        if (existing != clients.end()) {
            const AnchorClient& previous = existing->second;
            client.roomIndex = previous.roomIndex;
            client.transformation = previous.transformation;
            client.posRot = previous.posRot;
            client.jointTable = previous.jointTable;
            client.upperJointTable = previous.upperJointTable;
            client.currentMask = previous.currentMask;
            client.rightHandType = previous.rightHandType;
            client.leftHandType = previous.leftHandType;
            client.currentShield = previous.currentShield;
            client.sheathType = previous.sheathType;
            client.heldItemAction = previous.heldItemAction;
            client.heldItemId = previous.heldItemId;
            client.itemAction = previous.itemAction;
            client.stateFlags1 = previous.stateFlags1;
            client.stateFlags2 = previous.stateFlags2;
            client.stateFlags3 = previous.stateFlags3;
            client.unk_B0C = previous.unk_B0C;
            client.unk_B28 = previous.unk_B28;
            client.unk_ACC = previous.unk_ACC;
            client.invincibilityTimer = previous.invincibilityTimer;
            client.player = previous.player;
            client.lastUpdate = previous.lastUpdate;
        }

        if (client.self) {
            ownClientId = client.clientId;
            CVarSetInteger("gNetwork.Anchor.LastClientId", static_cast<int32_t>(ownClientId));
            Ship::Context::GetRawInstance()->GetWindow()->GetGui()->SaveConsoleVariablesNextFrame();
        }
        nextClients[client.clientId] = std::move(client);
    }

    clients.swap(nextClients);
    UpdateTimelineOwner();
    clientStateDirty = true;
    if (GetOnlineMemberCount() > MAX_ROOM_MEMBERS) {
        DisableRoom();
        status = "Room is full (maximum 100 players)";
        return;
    }

    if (IsSaveLoaded()) {
        SendLateJoinRequest();
    }
    shouldRefreshActors = true;
    status = "Connected";
}

void Anchor::ProcessClientState(const json& payload) {
    const uint32_t clientId = ReadClientId(payload);
    if (!clients.contains(clientId) || !payload.contains("state") || !payload["state"].is_object()) {
        return;
    }

    const json& state = payload["state"];
    AnchorClient& client = clients[clientId];
    client.name = state.value("name", client.name);
    client.clientVersion = state.value("clientVersion", client.clientVersion);
    client.teamId = state.value("teamId", client.teamId);
    client.online = state.value("online", client.online);
    client.isSaveLoaded = state.value("isSaveLoaded", client.isSaveLoaded);
    client.sceneId = state.value("sceneId", client.sceneId);
    client.roomIndex = state.value("roomIndex", client.roomIndex);
    client.entrance = state.value("entrance", client.entrance);
    shouldRefreshActors = true;
    UpdateTimelineOwner();
    if (client.isSaveLoaded) {
        SendLateJoinRequest();
    }
}

void Anchor::ProcessPlayerUpdate(const json& payload) {
    const uint32_t clientId = ReadClientId(payload);
    if (clientId == ownClientId || !clients.contains(clientId)) {
        return;
    }

    AnchorClient& client = clients[clientId];
    const s16 newScene = payload.value("sceneId", static_cast<s16>(SCENE_MAX));
    const s8 newRoom = payload.value("roomIndex", static_cast<s8>(-1));
    const uint8_t newTransformation = payload.value("transformation", static_cast<uint8_t>(PLAYER_FORM_HUMAN));
    if (client.lastUpdate.time_since_epoch().count() == 0 || client.sceneId != newScene ||
        client.roomIndex != newRoom || client.transformation != newTransformation) {
        shouldRefreshActors = true;
    }

    client.sceneId = newScene;
    client.roomIndex = newRoom;
    client.entrance = payload.value("entrance", client.entrance);
    client.transformation = newTransformation;
    if (payload.contains("posRot") && payload["posRot"].is_object()) {
        client.posRot = ReadPosition(payload["posRot"]);
    }
    ReadJointArray(payload, "jointTable", client.jointTable);
    ReadJointArray(payload, "upperJointTable", client.upperJointTable);
    client.currentMask = payload.value("currentMask", client.currentMask);
    client.rightHandType = payload.value("rightHandType", client.rightHandType);
    client.leftHandType = payload.value("leftHandType", client.leftHandType);
    client.currentShield = payload.value("currentShield", client.currentShield);
    client.sheathType = payload.value("sheathType", client.sheathType);
    client.heldItemAction = payload.value("heldItemAction", client.heldItemAction);
    client.heldItemId = payload.value("heldItemId", client.heldItemId);
    client.itemAction = payload.value("itemAction", client.itemAction);
    client.stateFlags1 = payload.value("stateFlags1", client.stateFlags1);
    client.stateFlags2 = payload.value("stateFlags2", client.stateFlags2);
    client.stateFlags3 = payload.value("stateFlags3", client.stateFlags3);
    client.unk_B0C = payload.value("unk_B0C", client.unk_B0C);
    client.unk_B28 = payload.value("unk_B28", client.unk_B28);
    client.unk_ACC = payload.value("unk_ACC", client.unk_ACC);
    client.invincibilityTimer = payload.value("invincibilityTimer", client.invincibilityTimer);
    client.isSaveLoaded = true;
    client.lastUpdate = std::chrono::steady_clock::now();
}

void Anchor::ProcessTimeSync(const json& payload) {
    if (!IsSaveLoaded() || IsTimelineOwner()) {
        return;
    }
    const uint32_t sender = ReadClientId(payload);
    if (sender != roomStatePublic.ownerClientId) {
        return;
    }

    const s16 day = payload.value("day", gSaveContext.save.day);
    if (!IsSupportedDay(day)) {
        return;
    }
    gSaveContext.save.day = day;
    const u16 synchronizedTime = payload.value("time", gSaveContext.save.time);
    const int16_t timeDifference = static_cast<int16_t>(synchronizedTime - gSaveContext.save.time);
    if (std::abs(static_cast<int>(timeDifference)) > 4) {
        gSaveContext.save.time = synchronizedTime;
        gSaveContext.skyboxTime = synchronizedTime;
    }
    gSaveContext.save.timeSpeedOffset = payload.value("timeSpeedOffset", gSaveContext.save.timeSpeedOffset);
    if (payload.contains("baseSpeed")) {
        R_TIME_SPEED = payload["baseSpeed"].get<s16>();
    }
    lastObservedTime = gSaveContext.save.time;
    lastObservedTimeSpeedOffset = gSaveContext.save.timeSpeedOffset;
    hasTimeSample = true;
}

void Anchor::ProcessTimeRequest(const json& payload) {
    if (!IsTimelineOwner() || !IsSaveLoaded()) {
        return;
    }
    const uint32_t sender = ReadClientId(payload);
    if (!clients.contains(sender) || !clients[sender].online) {
        return;
    }
    if (payload.value("syncOnly", false)) {
        nextClockUpdate = std::chrono::steady_clock::time_point{};
        return;
    }
    const s16 day = payload.value("day", gSaveContext.save.day);
    if (!IsSupportedDay(day)) {
        return;
    }
    gSaveContext.save.day = day;
    gSaveContext.save.time = payload.value("time", gSaveContext.save.time);
    gSaveContext.save.timeSpeedOffset = payload.value("timeSpeedOffset", gSaveContext.save.timeSpeedOffset);
    gSaveContext.skyboxTime = gSaveContext.save.time;
    nextClockUpdate = std::chrono::steady_clock::time_point{};
}

void Anchor::ProcessCycleResetRequest(const json& payload) {
    const uint32_t sender = ReadClientId(payload);
    if (sender != ownClientId && clients.contains(sender) && clients[sender].online && IsTimelineOwner()) {
        StartCycleResetCountdown();
    }
}

void Anchor::ProcessCycleResetCountdown(const json& payload) {
    if (ReadClientId(payload) != roomStatePublic.ownerClientId) {
        return;
    }
    const uint64_t resetId = payload.value("resetId", static_cast<uint64_t>(0));
    if (resetId != 0 && resetId == lastCommittedCycleResetId) {
        return;
    }
    if (resetId != 0 && resetId == currentCycleResetId && cycleCountdownActive) {
        return;
    }
    currentCycleResetId = resetId;
    cycleCountdownActive = true;
    cycleCountdownStart = std::chrono::steady_clock::now();
    cycleRequestSent = true;
}

void Anchor::ProcessCycleResetCommit(const json& payload) {
    if (ReadClientId(payload) != roomStatePublic.ownerClientId) {
        return;
    }
    const uint64_t resetId = payload.value("resetId", static_cast<uint64_t>(0));
    if (resetId != 0 && resetId == lastCommittedCycleResetId) {
        return;
    }
    if (resetId != 0 && currentCycleResetId != 0 && resetId != currentCycleResetId) {
        return;
    }
    lastCommittedCycleResetId = resetId;
    cycleCountdownActive = false;
    cycleRequestSent = false;
    cycleResetAuthorized = IsSaveLoaded();
    if (cycleResetAuthorized && gPlayState->msgCtx.msgMode != MSGMODE_NEW_CYCLE_0) {
        gPlayState->msgCtx.msgMode = MSGMODE_NEW_CYCLE_0;
    }
}

void Anchor::ProcessLateJoinRequest(const json& payload) {
    if (!IsTimelineOwner() || !IsSaveLoaded()) {
        return;
    }
    const uint32_t targetClientId = ReadClientId(payload);
    if (targetClientId == ownClientId || !clients.contains(targetClientId)) {
        return;
    }

    Player* player = GET_PLAYER(gPlayState);
    json response = {
        { "type", "LATE_JOIN_INFO" },
        { "targetClientId", targetClientId },
        { "sceneId", gPlayState->sceneId },
        { "roomIndex", gPlayState->roomCtx.curRoom.num },
        { "entrance", gSaveContext.save.entrance },
        { "posRot", MakePosition({ player->actor.world.pos, player->actor.shape.rot }) },
    };
    QueueAnchorPacket(std::move(response));
}

void Anchor::ProcessLateJoinInfo(const json& payload) {
    if (!IsSaveLoaded() || ReadClientId(payload) != roomStatePublic.ownerClientId ||
        payload.value("targetClientId", static_cast<uint32_t>(0)) != ownClientId || lateJoinInfoReceived) {
        return;
    }

    const s16 sceneId = payload.value("sceneId", static_cast<s16>(SCENE_MAX));
    const s32 entrance = payload.value("entrance", static_cast<s32>(0));
    const s8 roomIndex = payload.value("roomIndex", static_cast<s8>(-1));
    const PosRot posRot = payload.contains("posRot") ? ReadPosition(payload["posRot"]) : PosRot{};
    if (sceneId == SCENE_MAX || roomIndex < 0) {
        return;
    }
    lateJoinInfoReceived = true;

    if (gPlayState->sceneId == sceneId && gPlayState->roomCtx.curRoom.num == roomIndex) {
        Player* player = GET_PLAYER(gPlayState);
        constexpr float angleScale = 3.14159265358979323846f / 32768.0f;
        const float angle = static_cast<float>(posRot.rot.y) * angleScale;
        player->actor.world.pos = {
            posRot.pos.x + std::sin(angle) * 55.0f,
            posRot.pos.y,
            posRot.pos.z + std::cos(angle) * 55.0f,
        };
        player->actor.home.pos = player->actor.world.pos;
        player->actor.prevPos = player->actor.world.pos;
        player->actor.focus.pos = player->actor.world.pos;
        player->actor.shape.rot = posRot.rot;
        player->actor.world.rot = posRot.rot;
        player->yaw = posRot.rot.y;
        clientStateDirty = true;
        return;
    }

    // Let the game's respawn path load the right scene and room before placing
    // the newcomer. This only changes transient respawn state, not the save.
    gPlayState->nextEntrance = entrance;
    gPlayState->transitionType = TRANS_TYPE_INSTANT;
    gPlayState->transitionTrigger = TRANS_TRIGGER_START;
    gSaveContext.respawn[RESPAWN_MODE_DOWN].entrance = entrance;
    gSaveContext.respawn[RESPAWN_MODE_DOWN].roomIndex = roomIndex;
    constexpr float angleScale = 3.14159265358979323846f / 32768.0f;
    const float angle = static_cast<float>(posRot.rot.y) * angleScale;
    gSaveContext.respawn[RESPAWN_MODE_DOWN].pos = {
        posRot.pos.x + std::sin(angle) * 55.0f,
        posRot.pos.y,
        posRot.pos.z + std::cos(angle) * 55.0f,
    };
    gSaveContext.respawn[RESPAWN_MODE_DOWN].yaw = posRot.rot.y;
    gSaveContext.respawn[RESPAWN_MODE_DOWN].playerParams = 0xDFF;
    gSaveContext.nextTransitionType = TRANS_TYPE_FADE_BLACK_FAST;
    gSaveContext.respawnFlag = -8;
}

void Anchor::ProcessIncomingPacket(const json& payload) {
    if (!payload.contains("type") || !payload["type"].is_string()) {
        return;
    }

    const std::string type = payload["type"].get<std::string>();
    if (type == "ALL_CLIENT_STATE") {
        ProcessAllClientState(payload);
    } else if (type == "UPDATE_CLIENT_STATE") {
        ProcessClientState(payload);
    } else if (type == "PLAYER_UPDATE") {
        ProcessPlayerUpdate(payload);
    } else if (type == "UPDATE_ROOM_STATE") {
        if (payload.contains("state") && payload["state"].is_object()) {
            const uint32_t previousOwner = roomStatePublic.ownerClientId;
            roomStatePublic.ownerClientId = payload["state"].value("ownerClientId", previousOwner);
            timelineOwnerKnown = true;
            if (previousOwner != roomStatePublic.ownerClientId) {
                nextClockUpdate = std::chrono::steady_clock::time_point{};
                hasTimeSample = false;
                if (roomStatePublic.ownerClientId == ownClientId && gPlayState != nullptr) {
                    R_TIME_SPEED = gPlayState->envCtx.sceneTimeSpeed;
                }
            }
        }
    } else if (type == "TIME_SYNC") {
        ProcessTimeSync(payload);
    } else if (type == "TIME_REQUEST") {
        ProcessTimeRequest(payload);
    } else if (type == "CYCLE_RESET_REQUEST") {
        ProcessCycleResetRequest(payload);
    } else if (type == "CYCLE_RESET_COUNTDOWN") {
        ProcessCycleResetCountdown(payload);
    } else if (type == "CYCLE_RESET_COMMIT") {
        ProcessCycleResetCommit(payload);
    } else if (type == "LATE_JOIN_REQUEST") {
        ProcessLateJoinRequest(payload);
    } else if (type == "LATE_JOIN_INFO") {
        ProcessLateJoinInfo(payload);
    }
}

void Anchor::TickMainThread() {
    if (isConnected && !wasConnected) {
        wasConnected = true;
        lateJoinInfoReceived = false;
        status = "Connected; joining room...";
    } else if (!isConnected && wasConnected) {
        wasConnected = false;
        clients.clear();
        ownClientId = 0;
        roomStatePublic.ownerClientId = 0;
        timelineOwnerKnown = false;
        cycleCountdownActive = false;
        cycleRequestSent = false;
        cycleResetAuthorized = false;
        hasTimeSample = false;
        lateJoinInfoReceived = false;
        shouldRefreshActors = true;
        status = "Disconnected from relay";
        if (gPlayState != nullptr) {
            R_TIME_SPEED = gPlayState->envCtx.sceneTimeSpeed;
        }
    }

    if (handshakePending.exchange(false) && isConnected) {
        SendHandshake();
    }

    std::queue<json> packets;
    SwapIncomingPacketQueue(packets);
    while (!packets.empty()) {
        json packet = std::move(packets.front());
        packets.pop();
        try {
            ProcessIncomingPacket(packet);
        } catch (const std::exception& error) {
            SPDLOG_WARN("[Multiplayer] Could not process Anchor packet: {}", error.what());
        }
    }

    if (isConnected && clientStateDirty && IsSaveLoaded() && clients.contains(ownClientId)) {
        SendClientState();
    }

    if (cycleCountdownActive && IsTimelineOwner() &&
        std::chrono::steady_clock::now() - cycleCountdownStart >= CYCLE_RESET_COUNTDOWN) {
        json commit = { { "type", "CYCLE_RESET_COMMIT" }, { "resetId", currentCycleResetId } };
        QueueAnchorPacket(commit);
        ProcessCycleResetCommit(
            { { "clientId", ownClientId }, { "type", "CYCLE_RESET_COMMIT" }, { "resetId", currentCycleResetId } });
    }

    if (shouldRefreshActors) {
        shouldRefreshActors = false;
        RefreshClientActors();
    }

}

void Anchor::TickGameplay() {
    if (!isConnected || !IsSaveLoaded()) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    const std::string currentTeam = GetPresenceTeam();
    SendLateJoinRequest();
    if (currentTeam != lastPresenceTeam) {
        clientStateDirty = true;
    }
    if (clientStateDirty && clients.contains(ownClientId)) {
        SendClientState();
    }

    if (now >= nextPlayerUpdate) {
        SendPlayerUpdate();
        nextPlayerUpdate = now + PLAYER_UPDATE_INTERVAL;
    }

    if (IsTimelineOwner()) {
        if (now >= nextClockUpdate) {
            SendClockSync();
            nextClockUpdate = now + CLOCK_UPDATE_INTERVAL;
        }
    } else {
        const u16 currentTime = gSaveContext.save.time;
        const s32 currentOffset = gSaveContext.save.timeSpeedOffset;
        if (hasTimeSample) {
            const int16_t delta = static_cast<int16_t>(currentTime - lastObservedTime);
            if (std::abs(static_cast<int>(delta)) > 64 || currentOffset != lastObservedTimeSpeedOffset) {
                QueueAnchorPacket({
                    { "type", "TIME_REQUEST" },
                    { "day", gSaveContext.save.day },
                    { "time", currentTime },
                    { "timeSpeedOffset", gSaveContext.save.timeSpeedOffset },
                    { "quiet", true },
                });
                hasTimeSample = false;
            }
        }
        lastObservedTime = currentTime;
        lastObservedTimeSpeedOffset = currentOffset;
        hasTimeSample = true;
    }

    if (now >= nextActorSelectionCheck) {
        const std::vector<uint32_t> selected = GetVisibleClientIds();
        if (selected != visibleClientIds) {
            shouldRefreshActors = true;
        }
        nextActorSelectionCheck = now + std::chrono::milliseconds(500);
    }

    if (shouldRefreshActors) {
        shouldRefreshActors = false;
        RefreshClientActors();
    }
}

void Anchor::SendPlayerUpdate() {
    Player* player = GET_PLAYER(gPlayState);
    if (player == nullptr) {
        return;
    }

    json packet = {
        { "type", "PLAYER_UPDATE" },
        { "targetTeamId", GetPresenceTeam() },
        { "sceneId", gPlayState->sceneId },
        { "roomIndex", gPlayState->roomCtx.curRoom.num },
        { "entrance", gSaveContext.save.entrance },
        { "transformation", player->transformation },
        { "posRot", MakePosition({ player->actor.world.pos, player->actor.shape.rot }) },
        { "jointTable", MakeJointArray(player->jointTableBuffer, sizeof(player->jointTableBuffer)) },
        { "upperJointTable", MakeJointArray(player->jointTableUpperBuffer, sizeof(player->jointTableUpperBuffer)) },
        { "currentMask", player->currentMask },
        { "rightHandType", player->rightHandType },
        { "leftHandType", player->leftHandType },
        { "currentShield", player->currentShield },
        { "sheathType", player->sheathType },
        { "heldItemAction", player->heldItemAction },
        { "heldItemId", player->heldItemId },
        { "itemAction", player->itemAction },
        { "stateFlags1", player->stateFlags1 },
        { "stateFlags2", player->stateFlags2 },
        { "stateFlags3", player->stateFlags3 },
        { "unk_B0C", player->unk_B0C },
        { "unk_B28", player->unk_B28 },
        { "unk_ACC", player->unk_ACC },
        { "invincibilityTimer", player->invincibilityTimer },
        { "quiet", true },
    };
    QueueAnchorPacket(std::move(packet));

    if (clients.contains(ownClientId)) {
        AnchorClient& self = clients[ownClientId];
        self.sceneId = gPlayState->sceneId;
        self.roomIndex = gPlayState->roomCtx.curRoom.num;
        self.isSaveLoaded = true;
    }
}

void Anchor::SendClockSync() {
    if (!IsSaveLoaded()) {
        return;
    }
    QueueAnchorPacket({
        { "type", "TIME_SYNC" },
        { "day", gSaveContext.save.day },
        { "time", gSaveContext.save.time },
        { "timeSpeedOffset", gSaveContext.save.timeSpeedOffset },
        { "baseSpeed", R_TIME_SPEED },
        { "quiet", true },
    });
}

void Anchor::SendLateJoinRequest() {
    if (!isConnected || !IsSaveLoaded() || lateJoinInfoReceived || clients.empty() ||
        std::chrono::steady_clock::now() < nextLateJoinRequest) {
        return;
    }
    QueueAnchorPacket({ { "type", "LATE_JOIN_REQUEST" }, { "quiet", true } });
    nextLateJoinRequest = std::chrono::steady_clock::now() + std::chrono::seconds(2);
}

void Anchor::StartCycleResetCountdown() {
    if (cycleCountdownActive || !isConnected) {
        return;
    }
    cycleCountdownActive = true;
    cycleCountdownStart = std::chrono::steady_clock::now();
    cycleRequestSent = true;
    currentCycleResetId = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    QueueAnchorPacket({ { "type", "CYCLE_RESET_COUNTDOWN" }, { "resetId", currentCycleResetId } });
}

void Anchor::UpdateTimelineOwner() {
    if (clients.empty()) {
        return;
    }

    uint32_t owner = std::numeric_limits<uint32_t>::max();
    if (timelineOwnerKnown) {
        const auto currentOwner = clients.find(roomStatePublic.ownerClientId);
        if (currentOwner != clients.end() && currentOwner->second.online) {
            return;
        }
    }

    for (const auto& [clientId, client] : clients) {
        if (client.online) {
            owner = std::min(owner, clientId);
        }
    }
    if (owner == std::numeric_limits<uint32_t>::max()) {
        owner = 0;
    }
    if (owner != roomStatePublic.ownerClientId) {
        roomStatePublic.ownerClientId = owner;
        nextClockUpdate = std::chrono::steady_clock::time_point{};
        if (owner == ownClientId && gPlayState != nullptr) {
            R_TIME_SPEED = gPlayState->envCtx.sceneTimeSpeed;
        }
        if (isConnected && owner == ownClientId) {
            QueueAnchorPacket({ { "type", "UPDATE_ROOM_STATE" }, { "state", PrepRoomState() } });
        }
    }
    timelineOwnerKnown = true;
}

bool Anchor::IsSaveLoaded() const {
    return gPlayState != nullptr && GET_PLAYER(gPlayState) != nullptr && gSaveContext.fileNum >= 0 &&
           gSaveContext.fileNum <= 2 && gSaveContext.gameMode == GAMEMODE_NORMAL;
}

bool Anchor::IsTimelineOwner() const {
    return clients.contains(ownClientId) && roomStatePublic.ownerClientId == ownClientId;
}

uint32_t Anchor::GetOnlineMemberCount() const {
    uint32_t count = 0;
    for (const auto& [clientId, client] : clients) {
        if (client.online) {
            ++count;
        }
    }
    return count;
}

int Anchor::GetCycleCountdownSeconds() const {
    if (!cycleCountdownActive) {
        return 0;
    }
    const auto elapsed = std::chrono::steady_clock::now() - cycleCountdownStart;
    const auto remaining = CYCLE_RESET_COUNTDOWN - elapsed;
    if (remaining <= std::chrono::steady_clock::duration::zero()) {
        return 0;
    }
    return static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(remaining).count()) + 1;
}

bool Anchor::ShouldBeginCycleReset() {
    if (!isConnected || !IsSaveLoaded()) {
        return true;
    }
    if (cycleResetAuthorized) {
        cycleResetAuthorized = false;
        cycleRequestSent = false;
        return true;
    }
    if (!cycleRequestSent) {
        cycleRequestSent = true;
        if (IsTimelineOwner()) {
            StartCycleResetCountdown();
        } else {
            QueueAnchorPacket({ { "type", "CYCLE_RESET_REQUEST" } });
        }
    }
    return false;
}

bool Anchor_ShouldBeginCycleReset() {
    return Anchor::Instance == nullptr || Anchor::Instance->ShouldBeginCycleReset();
}

std::vector<uint32_t> Anchor::GetVisibleClientIds() const {
    std::vector<std::pair<float, uint32_t>> candidates;
    if (!IsSaveLoaded() || !isConnected) {
        return {};
    }

    const Player* localPlayer = GET_PLAYER(gPlayState);
    for (const auto& [clientId, client] : clients) {
        if (client.self || !client.online || !client.isSaveLoaded || client.sceneId != gPlayState->sceneId ||
            client.roomIndex != gPlayState->roomCtx.curRoom.num || client.lastUpdate.time_since_epoch().count() == 0 ||
            std::chrono::steady_clock::now() - client.lastUpdate > PLAYER_STALE_INTERVAL) {
            continue;
        }
        const float dx = client.posRot.pos.x - localPlayer->actor.world.pos.x;
        const float dy = client.posRot.pos.y - localPlayer->actor.world.pos.y;
        const float dz = client.posRot.pos.z - localPlayer->actor.world.pos.z;
        candidates.emplace_back(dx * dx + dy * dy + dz * dz, clientId);
    }

    std::sort(candidates.begin(), candidates.end());
    if (candidates.size() > MAX_VISIBLE_PLAYERS) {
        candidates.resize(MAX_VISIBLE_PLAYERS);
    }
    std::vector<uint32_t> selected;
    selected.reserve(candidates.size());
    for (const auto& candidate : candidates) {
        selected.push_back(candidate.second);
    }
    std::sort(selected.begin(), selected.end());
    return selected;
}

void Anchor::RefreshClientActors() {
    if (!IsSaveLoaded()) {
        return;
    }

    Actor* actor = gPlayState->actorCtx.actorLists[ACTORCAT_NPC].first;
    while (actor != nullptr) {
        Actor* next = actor->next;
        if (actor->id == ACTOR_ITEM_INBOX && actor->update == DummyPlayer_Update) {
            NameTag_RemoveAllForActor(actor);
            Actor_Kill(actor);
        }
        actor = next;
    }

    for (auto& [clientId, client] : clients) {
        client.player = nullptr;
    }

    visibleClientIds = GetVisibleClientIds();
    if (!isConnected) {
        visibleClientIds.clear();
        return;
    }

    actorIndexToClientId.clear();
    refreshingActors = true;
    for (const uint32_t clientId : visibleClientIds) {
        AnchorClient& client = clients[clientId];
        actorIndexToClientId.push_back(clientId);
        const size_t actorIndex = actorIndexToClientId.size() - 1;
        Actor* remote = Actor_Spawn(&gPlayState->actorCtx, gPlayState, ACTOR_PLAYER, client.posRot.pos.x,
                                    client.posRot.pos.y, client.posRot.pos.z, client.posRot.rot.x,
                                    client.posRot.rot.y, client.posRot.rot.z, static_cast<s16>(actorIndex));
        client.player = reinterpret_cast<Player*>(remote);
    }
    refreshingActors = false;
}

static void RegisterMultiplayerHooks() {
    Anchor::Instance->RegisterHooks();
}
static RegisterShipInitFunc multiplayerInit(RegisterMultiplayerHooks);

extern "C" bool Multiplayer_ShouldBeginCycleReset(void) {
    return Anchor_ShouldBeginCycleReset();
}

#else

extern "C" bool Multiplayer_ShouldBeginCycleReset(void) {
    return true;
}

#endif // ENABLE_MULTIPLAYER
