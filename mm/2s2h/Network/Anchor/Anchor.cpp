#include "Anchor.h"
#include "2s2h/Network/Diagnostics.h"

#ifdef ENABLE_MULTIPLAYER

#include <libultraship/bridge/consolevariablebridge.h>

#include "2s2h/GameInteractor/GameInteractor.h"
#include "2s2h/NameTag/NameTag.h"
#include "2s2h/ShipInit.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace CoopWire;
using namespace CoopDiagnostics;

extern "C" {
#include "functions.h"
#include "macros.h"
#include "regs.h"
#include "variables.h"
extern PlayState* gPlayState;
extern SceneEntranceTableEntry sSceneEntranceTable[ENTR_SCENE_MAX];
void Actor_AddToCategory(ActorContext* actorCtx, Actor* actor, u8 actorCategory);
Actor* Actor_RemoveFromCategory(PlayState* play, ActorContext* actorCtx, Actor* actor);
}

namespace {
constexpr auto PLAYER_UPDATE_INTERVAL = std::chrono::milliseconds(50);
constexpr auto CLOCK_UPDATE_INTERVAL = std::chrono::milliseconds(500);
constexpr auto PLAYER_STALE_INTERVAL = std::chrono::seconds(3);
constexpr auto ACTOR_RETRY_INTERVAL = std::chrono::milliseconds(500);
// Scene player params use the low 12 bits. Identify Anchor's scoped spawn
// without changing the player start-mode bits.
constexpr s16 REMOTE_ACTOR_PARAMS = 0x4000;
static_assert(PLAYER_LIMB_MAX * 3 + 1 == JointValues);
static_assert(SCENE_MAX == 0x71 && PLAYER_FORM_MAX == 5 && PLAYER_MASK_MAX == 25);
static_assert(PLAYER_MODELTYPE_MAX == 18 && PLAYER_SHIELD_MAX == 3 && PLAYER_IA_MAX == 0x53);

void PackJoints(const SkelAnime& skeleton, Joints& joints) {
    for (size_t i = 0; i < PLAYER_LIMB_MAX; ++i) {
        const auto& limb = skeleton.jointTable[i];
        joints[i * 3] = limb.x;
        joints[i * 3 + 1] = limb.y;
        joints[i * 3 + 2] = limb.z;
    }
    joints.back() = GET_APPEARANCE_FROM_JOINT_TABLE(skeleton.jointTable);
}

Position PackPosition(const Player& player) {
    const auto& pos = player.actor.world.pos;
    const auto& rot = player.actor.shape.rot;
    return { { pos.x, pos.y, pos.z }, { rot.x, rot.y, rot.z } };
}

PosRot UnpackPosition(const Position& position) {
    const auto& pos = position.xyz;
    const auto& rot = position.rotation;
    return { { pos[0], pos[1], pos[2] }, { rot[0], rot[1], rot[2] } };
}

bool ValidEntrance(const Location& location) {
    if (location.entrance < 0 || location.entrance >= (ENTR_SCENE_MAX << 9) || (location.entrance & 0xF) != 0) {
        return false;
    }
    const auto& table = sSceneEntranceTable[location.entrance >> 9];
    const unsigned spawn = (location.entrance >> 4) & 31;
    return spawn < table.tableCount && table.table[spawn] != nullptr &&
           std::abs(static_cast<int>(table.table[spawn][0].sceneId)) == location.scene;
}

bool IsSupportedDay(s16 day) {
    return day >= 1 && day <= 3;
}
} // namespace

static Anchor sAnchor;
Anchor* Anchor::Instance = &sAnchor;

void Anchor::RegisterHooks() {
    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnGameStateMainStart>([]() {
        Collector::Instance().SimulationTick(1000.0 * R_UPDATE_RATE / 60.0);
        Anchor::Instance->TickMainThread();
    });

    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnGameStateMainFinish>([]() {
        auto& diagnostics = Collector::Instance();
        if (!diagnostics.SampleDue())
            return;
        World world;
        Anchor* anchor = Anchor::Instance;
        world.members = anchor->GetOnlineMemberCount();
        if (anchor->IsSaveLoaded()) {
            world.scene = gPlayState->sceneId;
            world.room = gPlayState->roomCtx.curRoom.num;
            const auto now = std::chrono::steady_clock::now();
            for (const auto& [id, client] : anchor->clients) {
                if (client.self || !client.online || !client.isSaveLoaded || client.sceneId != world.scene)
                    continue;
                ++world.sameScene;
                if (client.roomIndex != world.room)
                    continue;
                ++world.sameRoom;
                if (client.lastUpdate.time_since_epoch().count() != 0 &&
                    now - client.lastUpdate <= PLAYER_STALE_INTERVAL)
                    ++world.eligible;
            }
        }
        if (gPlayState != nullptr) {
            world.totalActors = gPlayState->actorCtx.totalLoadedActors;
            // Count allocated actors, including those awaiting deferred deletion.
            for (const auto& remote : anchor->remoteActors) {
                if (remote.actor != nullptr)
                    ++world.remoteActors;
            }
        }
        diagnostics.Tick(world);
    });
    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnActorInit>([](Actor* actor) {
        const auto* remote = Anchor::Instance->FindRemoteActor(actor);
        if (remote == nullptr || remote->initialized) {
            Collector::Instance().Add(Counter::ActorsCreated);
        }
    });
    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnActorDestroy>([](Actor* actor) {
        Collector::Instance().Add(Counter::ActorsDestroyed);
        Anchor::Instance->OnRemoteActorDeleted(actor);
    });

    GameInteractor::Instance->RegisterGameHookForID<GameInteractor::OnActorUpdate>(ACTOR_PLAYER, [](Actor* actor) {
        if (actor == &GET_PLAYER(gPlayState)->actor) {
            Anchor::Instance->TickGameplay();
        }
    });

    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnSaveLoad>([](s16) {
        if (Anchor::Instance->isConnected) {
            Anchor::Instance->clientStateDirty = true;
            Anchor::Instance->lateJoinInfoReceived = false;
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
        Anchor::Instance->OnRemotePlayDestroyed();
        Anchor::Instance->cycleTransitionPending = false;
        Anchor::Instance->clientStateDirty = true;
        Anchor::Instance->shouldRefreshActors = true;
        Anchor::Instance->hasTimeSample = false;
    });

    GameInteractor::Instance->RegisterGameHookForID<GameInteractor::ShouldActorInit>(
        ACTOR_PLAYER, [](Actor* actor, bool*) {
            Anchor* anchor = Anchor::Instance;
            auto* remote = anchor->spawningActor;
            if (remote != nullptr && remote->actor == nullptr &&
                actor->params == REMOTE_ACTOR_PARAMS + (remote - anchor->remoteActors.data())) {
                anchor->BindRemoteActor(*remote, actor);
            }
        });
}

bool Anchor::JoinRoom(CoopTransport::Endpoint endpoint, Credential grant) {
    if (!Enable(std::move(endpoint), grant)) {
        return false;
    }
    lastAdmittedId = 0;
    ClearSession();
    return true;
}

void Anchor::DisableRoom() {
    Network::Disable();
    lastAdmittedId = 0;
    ClearSession();
}

void Anchor::ClearSession(bool preserveLocalEvents) {
    for (auto& remote : remoteActors) {
        RetireRemoteActor(remote);
    }
    clients.clear();
    ownClientId = 0;
    roomStatePublic.ownerClientId = 0;
    roomOwner = generation = stateRevision = confirmedRevision = 0;
    cycleCountdownActive = false;
    if (!preserveLocalEvents) {
        cycleResetAuthorized = cycleTransitionPending = lateJoinInfoReceived = false;
    }
    shouldRefreshActors = clientStateDirty = true;
    lastLoaded = false;
    hasTimeSample = false;
    nextLateJoinRequest = nextResetRequest = nextPlayerUpdate = nextClockUpdate = {};
    lastName.clear();
    lastLocation = {};
    if (gPlayState != nullptr) {
        R_TIME_SPEED = gPlayState->envCtx.sceneTimeSpeed;
    }
}

Location Anchor::CurrentLocation() const {
    return { gPlayState->sceneId, gPlayState->roomCtx.curRoom.num, gSaveContext.save.entrance };
}

void Anchor::QueueAnchorPacket(Message packet) {
    if (!isConnected || ownClientId == 0 || generation == 0) {
        return;
    }
    packet.generation = generation;
    QueueOutgoingPacket(std::move(packet));
}

void Anchor::SendClientState() {
    const std::string configuredName = CVarGetString("gNetwork.Anchor.Name", "Player");
    const std::string name = ValidName(configuredName) ? configuredName : "Player";
    const bool loaded = IsSaveLoaded();
    const auto location = loaded ? CurrentLocation() : Location{};
    if (!clientStateDirty && loaded == lastLoaded && location == lastLocation && name == lastName) {
        return;
    }
    if (lastLoaded != loaded || lastLocation != location) {
        for (auto& [id, client] : clients) {
            client.lastUpdate = {};
        }
        shouldRefreshActors = true;
    }
    Message state(Kind::State);
    state.name = name;
    state.loaded = loaded;
    state.location = location;
    state.revision = ++stateRevision;
    QueueAnchorPacket(std::move(state));
    lastName = name;
    lastLoaded = loaded;
    lastLocation = location;
    clientStateDirty = false;
}

void Anchor::ProcessClientState(const Message& payload) {
    auto& client = clients[payload.id];
    const bool locationChanged = client.sceneId != payload.location.scene ||
                                 client.roomIndex != payload.location.room || client.isSaveLoaded != payload.loaded;
    if (locationChanged) {
        client.lastUpdate = {};
    }
    shouldRefreshActors |= locationChanged;
    client.clientId = payload.id;
    if (client.name != payload.name) {
        client.name = payload.name;
        const auto* remote = client.remoteActor;
        if (remote != nullptr && remote->initialized && !remote->retiring && remote->actor->update != nullptr) {
            NameTag_RemoveAllForActor(remote->actor);
            NameTag_RegisterForActor(remote->actor, client.name.c_str());
        }
    }
    client.online = true;
    client.self = payload.id == ownClientId;
    client.isSaveLoaded = payload.loaded;
    client.sceneId = payload.location.scene;
    client.roomIndex = payload.location.room;
    client.entrance = payload.location.entrance;
    if (client.self) {
        confirmedRevision = payload.revision;
    }
}

void Anchor::ProcessPlayerUpdate(const Message& payload) {
    if (payload.id == ownClientId || !clients.contains(payload.id) || !IsSaveLoaded() || cycleTransitionPending ||
        clientStateDirty || stateRevision != confirmedRevision || payload.location.scene != gPlayState->sceneId ||
        payload.location.room != gPlayState->roomCtx.curRoom.num) {
        return;
    }
    Scope timing(Timer::ApplyPresence);
    AnchorClient& client = clients.at(payload.id);
    if (!client.isSaveLoaded || payload.location.scene != client.sceneId || payload.location.room != client.roomIndex ||
        payload.location.entrance != client.entrance) {
        return;
    }
    const auto& pose = payload.pose;
    if (client.lastUpdate.time_since_epoch().count() == 0 || client.transformation != pose.transformation) {
        shouldRefreshActors = true;
    }
    client.posRot = UnpackPosition(payload.position);
    client.transformation = pose.transformation;
    client.jointTable = pose.joint;
    client.upperJointTable = pose.upper;
    client.currentMask = pose.mask;
    client.rightHandType = pose.rightHand;
    client.leftHandType = pose.leftHand;
    client.currentShield = pose.shield;
    client.sheathType = pose.sheath;
    client.heldItemAction = pose.heldAction;
    client.heldItemId = pose.heldID;
    client.itemAction = pose.action;
    client.stateFlags1 = pose.flags[0];
    client.stateFlags2 = pose.flags[1];
    client.stateFlags3 = pose.flags[2];
    client.unk_B0C = pose.animationValue;
    client.unk_B28 = pose.animationA;
    client.unk_ACC = pose.animationB;
    client.invincibilityTimer = pose.invincibility;
    client.lastUpdate = std::chrono::steady_clock::now();
    Collector::Instance().Add(Counter::PresenceApplied);
}

void Anchor::ProcessTimeSync(const Message& payload) {
    if (!IsSaveLoaded() || cycleTransitionPending || IsTimelineOwner() || payload.id != roomStatePublic.ownerClientId) {
        return;
    }
    gSaveContext.save.day = payload.day;
    const int16_t timeDifference = static_cast<int16_t>(payload.time - gSaveContext.save.time);
    if (std::abs(static_cast<int>(timeDifference)) > 4) {
        gSaveContext.save.time = payload.time;
        gSaveContext.skyboxTime = payload.time;
    }
    gSaveContext.save.timeSpeedOffset = payload.offset;
    R_TIME_SPEED = payload.baseSpeed;
    lastObservedTime = gSaveContext.save.time;
    lastObservedTimeSpeedOffset = gSaveContext.save.timeSpeedOffset;
    hasTimeSample = true;
}

void Anchor::ProcessTimeRequest(const Message& payload) {
    if (!IsTimelineOwner() || !IsSaveLoaded() || cycleTransitionPending || !clients.contains(payload.id)) {
        return;
    }
    if (!payload.syncOnly) {
        gSaveContext.save.day = payload.day;
        gSaveContext.save.time = payload.time;
        gSaveContext.save.timeSpeedOffset = payload.offset;
        gSaveContext.skyboxTime = payload.time;
    }
    nextClockUpdate = {};
}

void Anchor::ProcessCycleResetCommit(uint32_t newGeneration) {
    if (newGeneration != generation + 1) {
        return;
    }
    generation = newGeneration;
    cycleCountdownActive = false;
    cycleResetAuthorized = cycleTransitionPending = IsSaveLoaded();
    nextResetRequest = {};
    hasTimeSample = false;
    shouldRefreshActors = clientStateDirty = true;
    for (auto& [id, client] : clients) {
        client.lastUpdate = {};
    }
    if (cycleResetAuthorized && gPlayState->msgCtx.msgMode != MSGMODE_NEW_CYCLE_0) {
        gPlayState->msgCtx.msgMode = MSGMODE_NEW_CYCLE_0;
    }
}

void Anchor::ProcessLateJoinRequest(const Message& payload) {
    if (!IsTimelineOwner() || !IsSaveLoaded() || cycleTransitionPending || payload.id == ownClientId ||
        !clients.contains(payload.id)) {
        return;
    }
    // A room/entrance update and its reply must be sent in this order.
    SendClientState();
    Message reply(Kind::LateInfo);
    reply.target = payload.id;
    reply.location = CurrentLocation();
    reply.position = PackPosition(*GET_PLAYER(gPlayState));
    QueueAnchorPacket(std::move(reply));
}

void Anchor::ProcessLateJoinInfo(const Message& payload) {
    if (!IsSaveLoaded() || cycleTransitionPending || payload.id != roomStatePublic.ownerClientId ||
        lateJoinInfoReceived || payload.location.room < 0) {
        return;
    }

    const auto& location = payload.location;
    const auto posRot = UnpackPosition(payload.position);
    constexpr float angleScale = 3.14159265358979323846f / 32768.0f;
    const float angle = static_cast<float>(posRot.rot.y) * angleScale;
    const Vec3f arrival = {
        posRot.pos.x + std::sin(angle) * 55.0f,
        posRot.pos.y,
        posRot.pos.z + std::cos(angle) * 55.0f,
    };

    if (gPlayState->sceneId == location.scene && gPlayState->roomCtx.curRoom.num == location.room) {
        Player* player = GET_PLAYER(gPlayState);
        player->actor.world.pos = arrival;
        player->actor.home.pos = arrival;
        player->actor.prevPos = arrival;
        player->actor.focus.pos = arrival;
        player->actor.shape.rot = posRot.rot;
        player->actor.world.rot = posRot.rot;
        player->yaw = posRot.rot.y;
        lateJoinInfoReceived = clientStateDirty = true;
        return;
    }

    if (!ValidEntrance(location) || gPlayState->transitionTrigger != TRANS_TRIGGER_OFF) {
        return;
    }
    // Use the existing transient respawn flow. No remote save or inventory is copied.
    lateJoinInfoReceived = true;
    gPlayState->nextEntrance = location.entrance;
    gPlayState->transitionType = TRANS_TYPE_INSTANT;
    gPlayState->transitionTrigger = TRANS_TRIGGER_START;
    gSaveContext.respawn[RESPAWN_MODE_DOWN].entrance = location.entrance;
    gSaveContext.respawn[RESPAWN_MODE_DOWN].roomIndex = location.room;
    gSaveContext.respawn[RESPAWN_MODE_DOWN].pos = arrival;
    gSaveContext.respawn[RESPAWN_MODE_DOWN].yaw = posRot.rot.y;
    gSaveContext.respawn[RESPAWN_MODE_DOWN].playerParams = 0xDFF;
    gSaveContext.nextTransitionType = TRANS_TYPE_FADE_BLACK_FAST;
    gSaveContext.respawnFlag = -8;
}

void Anchor::ProcessIncomingPacket(const Message& payload) {
    switch (payload.kind) {
        case Kind::Welcome:
            ClearSession(lastAdmittedId == payload.id);
            ownClientId = lastAdmittedId = payload.id;
            return;
        case Kind::Member:
            ProcessClientState(payload);
            return;
        case Kind::Leave: {
            const auto client = clients.find(payload.id);
            if (client != clients.end()) {
                if (client->second.remoteActor != nullptr) {
                    RetireRemoteActor(*client->second.remoteActor);
                }
                clients.erase(client);
            }
            shouldRefreshActors = true;
            return;
        }
        case Kind::Room:
            if (generation == 0 || generation == payload.generation) {
                generation = payload.generation;
                roomOwner = payload.owner;
                if (roomStatePublic.ownerClientId != payload.timeline) {
                    roomStatePublic.ownerClientId = payload.timeline;
                    nextClockUpdate = nextResetRequest = {};
                    hasTimeSample = false;
                    if (IsTimelineOwner() && gPlayState != nullptr) {
                        lateJoinInfoReceived = true;
                        R_TIME_SPEED = gPlayState->envCtx.sceneTimeSpeed;
                    }
                }
            }
            return;
        case Kind::ResetCommit:
            ProcessCycleResetCommit(payload.generation);
            return;
        default:
            break;
    }
    if (payload.generation != generation || generation == 0) {
        return;
    }
    switch (payload.kind) {
        case Kind::Presence:
            ProcessPlayerUpdate(payload);
            break;
        case Kind::TimeSync:
            ProcessTimeSync(payload);
            break;
        case Kind::TimeRequest:
            ProcessTimeRequest(payload);
            break;
        case Kind::ResetRequest:
            if (IsTimelineOwner() && IsSaveLoaded() && !cycleTransitionPending) {
                RequestCycleReset();
            }
            break;
        case Kind::ResetStart:
            cycleCountdownActive = true;
            cycleCountdownEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(payload.countdownMs);
            break;
        case Kind::LateRequest:
            ProcessLateJoinRequest(payload);
            break;
        case Kind::LateInfo:
            ProcessLateJoinInfo(payload);
            break;
        default:
            break;
    }
}

void Anchor::TickMainThread() {
    Scope timing(Timer::Multiplayer);
    std::deque<NetworkPacket> packets;
    TakeIncoming(packets);
    while (!packets.empty()) {
        auto packet = std::move(packets.front());
        packets.pop_front();
        Collector::Instance().ObserveQueue(Queue::IncomingBatch, packets.size(),
                                           packets.empty() ? 0 : packets.front().queuedNs);
        if (packet.closed) {
            ClearSession(true);
        } else {
            ProcessIncomingPacket(packet.payload);
        }
    }

    if (isConnected && ownClientId != 0 && generation != 0) {
        SendClientState();
    }
    const auto now = std::chrono::steady_clock::now();
    const bool checkStaleActors = isConnected && now >= nextActorSelectionCheck;
    if (shouldRefreshActors || checkStaleActors || now >= nextActorRetry) {
        shouldRefreshActors = false;
        if (checkStaleActors) {
            nextActorSelectionCheck = now + ACTOR_RETRY_INTERVAL;
        }
        RefreshClientActors(now);
    }
}

void Anchor::TickGameplay() {
    Collector::Instance().Add(Counter::PlayerTicks);
    Scope timing(Timer::Multiplayer);
    if (!isConnected || !IsSaveLoaded() || ownClientId == 0 || generation == 0 || cycleTransitionPending) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (clientStateDirty || CurrentLocation() != lastLocation) {
        SendClientState();
    }
    SendLateJoinRequest();
    SendPlayerUpdate();

    if (IsTimelineOwner()) {
        if (now >= nextClockUpdate) {
            SendClockSync();
            nextClockUpdate = now + CLOCK_UPDATE_INTERVAL;
        }
    } else {
        const u16 currentTime = gSaveContext.save.time;
        const s32 currentOffset = gSaveContext.save.timeSpeedOffset;
        if (hasTimeSample && IsSupportedDay(gSaveContext.save.day) && roomStatePublic.ownerClientId != 0) {
            const int16_t delta = static_cast<int16_t>(currentTime - lastObservedTime);
            if (std::abs(static_cast<int>(delta)) > 64 || currentOffset != lastObservedTimeSpeedOffset) {
                Message request(Kind::TimeRequest);
                request.day = static_cast<uint8_t>(gSaveContext.save.day);
                request.time = currentTime;
                request.offset = currentOffset;
                QueueAnchorPacket(std::move(request));
            }
        }
        lastObservedTime = currentTime;
        lastObservedTimeSpeedOffset = currentOffset;
        hasTimeSample = roomStatePublic.ownerClientId != 0;
    }
}

void Anchor::SendPlayerUpdate() {
    const auto now = std::chrono::steady_clock::now();
    if (now < nextPlayerUpdate) {
        return;
    }
    nextPlayerUpdate = now + PLAYER_UPDATE_INTERVAL;
    const Player& player = *GET_PLAYER(gPlayState);
    if (player.skelAnime.jointTable == nullptr || player.skelAnimeUpper.jointTable == nullptr ||
        player.skelAnime.limbCount != PLAYER_LIMB_MAX || player.skelAnimeUpper.limbCount != PLAYER_LIMB_MAX) {
        return;
    }
    Collector::Instance().Add(Counter::PresenceGenerated);
    Message snapshot(Kind::Presence);
    snapshot.location = CurrentLocation();
    snapshot.position = PackPosition(player);
    auto& pose = snapshot.pose;
    pose.transformation = player.transformation;
    pose.mask = player.currentMask;
    pose.rightHand = player.rightHandType;
    pose.leftHand = player.leftHandType;
    pose.shield = player.currentShield;
    pose.sheath = player.sheathType;
    pose.heldAction = player.heldItemAction;
    pose.heldID = player.heldItemId;
    pose.action = player.itemAction;
    pose.flags = { player.stateFlags1, player.stateFlags2, player.stateFlags3 };
    pose.animationValue = player.unk_B0C;
    pose.animationA = player.unk_B28;
    pose.animationB = player.unk_ACC;
    pose.invincibility = player.invincibilityTimer;
    PackJoints(player.skelAnime, pose.joint);
    PackJoints(player.skelAnimeUpper, pose.upper);
    QueueAnchorPacket(std::move(snapshot));
}

void Anchor::SendClockSync() {
    if (!IsSupportedDay(gSaveContext.save.day)) {
        return;
    }
    Message sync(Kind::TimeSync);
    sync.day = static_cast<uint8_t>(gSaveContext.save.day);
    sync.time = gSaveContext.save.time;
    sync.offset = gSaveContext.save.timeSpeedOffset;
    sync.baseSpeed = R_TIME_SPEED;
    QueueAnchorPacket(std::move(sync));
}

void Anchor::SendLateJoinRequest() {
    const auto now = std::chrono::steady_clock::now();
    lateJoinInfoReceived |= IsTimelineOwner();
    if (lateJoinInfoReceived || roomStatePublic.ownerClientId == 0 || now < nextLateJoinRequest) {
        return;
    }
    QueueAnchorPacket(Message(Kind::LateRequest));
    nextLateJoinRequest = now + std::chrono::seconds(2);
}

void Anchor::RequestCycleReset() {
    const auto now = std::chrono::steady_clock::now();
    if (!cycleCountdownActive && now >= nextResetRequest) {
        QueueAnchorPacket(Message(IsTimelineOwner() ? Kind::ResetStart : Kind::ResetRequest));
        nextResetRequest = now + std::chrono::seconds(2);
    }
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
    const auto remaining = cycleCountdownEnd - std::chrono::steady_clock::now();
    return std::max(0, static_cast<int>(std::chrono::ceil<std::chrono::seconds>(remaining).count()));
}

bool Anchor::ShouldBeginCycleReset() {
    if (!isConnected || !IsSaveLoaded() || ownClientId == 0) {
        return true;
    }
    if (cycleResetAuthorized) {
        cycleResetAuthorized = false;
        return true;
    }
    RequestCycleReset();
    return false;
}

bool Anchor_ShouldBeginCycleReset() {
    return Anchor::Instance == nullptr || Anchor::Instance->ShouldBeginCycleReset();
}

bool Anchor::IsClientActorEligible(const AnchorClient& client, const PlayState* play,
                                   std::chrono::steady_clock::time_point now) const {
    return play != nullptr && !client.self && client.online && client.isSaveLoaded && client.sceneId == play->sceneId &&
           client.roomIndex == play->roomCtx.curRoom.num &&
           client.lastUpdate != std::chrono::steady_clock::time_point{} &&
           now - client.lastUpdate <= PLAYER_STALE_INTERVAL;
}

AnchorRemoteActor* Anchor::FindRemoteActor(const Actor* actor) {
    const auto slot = static_cast<size_t>(actor->params - REMOTE_ACTOR_PARAMS);
    if (slot < remoteActors.size() && remoteActors[slot].actor == actor) {
        return &remoteActors[slot];
    }
    return nullptr;
}

const AnchorClient* Anchor::GetRemoteActorClient(const AnchorRemoteActor& remote, const PlayState* play) const {
    const auto client = clients.find(remote.clientId);
    if (remote.retiring || client == clients.end() || client->second.remoteActor != &remote ||
        client->second.transformation != remote.transformation ||
        !IsClientActorEligible(client->second, play, std::chrono::steady_clock::now())) {
        return nullptr;
    }
    return &client->second;
}

void Anchor::BindRemoteActor(AnchorRemoteActor& remote, Actor* actor) {
    remote.actor = actor;
    actor->id = ACTOR_ITEM_INBOX;
    actor->room = -1;
    actor->destroy = DummyPlayer_Destroy;
    if (actor->init != nullptr) {
        actor->init = DummyPlayer_Init;
    }
    if (actor->update != nullptr) {
        actor->update = DummyPlayer_Update;
        actor->draw = DummyPlayer_Draw;
    }
}

void Anchor::RetireRemoteActor(AnchorRemoteActor& remote) {
    if (remote.actor == nullptr || remote.retiring) {
        return;
    }
    remote.retiring = true;
    // The engine checks init before it checks whether the actor was killed.
    remote.actor->init = nullptr;
    if (remote.actor->update != nullptr) {
        NameTag_RemoveAllForActor(remote.actor);
        Actor_Kill(remote.actor);
    }
}

void Anchor::OnRemoteActorDeleted(Actor* actor) {
    auto* remote = FindRemoteActor(actor);
    if (remote == nullptr) {
        return;
    }
    if (remote->initialized) {
        Collector::Instance().Add(Counter::RemoteDestroyed);
    }

    const auto client = clients.find(remote->clientId);
    if (client != clients.end() && client->second.remoteActor == remote) {
        if (!remote->initialized && !remote->retiring && actor->init == nullptr) {
            RetryRemoteActor(client->second);
        }
        client->second.remoteActor = nullptr;
    }
    // This hook runs in Actor_Delete, before the destructor and the arena free.
    // Reconcile on the next game tick, after both have completed.
    *remote = {};
    shouldRefreshActors = true;
}

void Anchor::OnRemotePlayDestroyed() {
    // Play_Destroy has already cleaned up the actor context and the arena.
    remoteActors = {};
    for (auto& [id, client] : clients) {
        client.remoteActor = nullptr;
        client.retryActorAt = {};
        client.lastUpdate = {};
    }
    nextActorRetry = std::chrono::steady_clock::time_point::max();
}

void Anchor::RetryRemoteActor(AnchorClient& client) {
    Collector::Instance().Add(Counter::RemoteSpawnFailed);
    client.retryActorAt = std::chrono::steady_clock::now() + ACTOR_RETRY_INTERVAL;
    nextActorRetry = std::min(nextActorRetry, client.retryActorAt);
}

void Anchor::FailRemoteActorInit(AnchorRemoteActor& remote) {
    const auto client = clients.find(remote.clientId);
    if (client != clients.end() && client->second.remoteActor == &remote) {
        RetryRemoteActor(client->second);
    }
    RetireRemoteActor(remote);
}

void Anchor::RefreshClientActors(std::chrono::steady_clock::time_point now) {
    Scope timing(Timer::RefreshActors);
    PlayState* play = isConnected && IsSaveLoaded() ? gPlayState : nullptr;
    nextActorRetry = std::chrono::steady_clock::time_point::max();

    for (auto& remote : remoteActors) {
        if (remote.actor == nullptr) {
            continue;
        }
        const auto client = clients.find(remote.clientId);
        if (client == clients.end()) {
            RetireRemoteActor(remote);
            continue;
        }

        // A member ID may reappear before the old actor leaves the engine.
        auto& current = client->second;
        if (current.remoteActor != &remote) {
            RetireRemoteActor(remote);
            current.remoteActor = &remote;
        }
        if (!IsClientActorEligible(current, play, now) || current.transformation != remote.transformation) {
            RetireRemoteActor(remote);
        } else if (!remote.retiring && remote.actor->update == nullptr) {
            if (remote.initialized) {
                RetireRemoteActor(remote);
            } else {
                FailRemoteActorInit(remote);
            }
        }
    }

    for (auto& [clientId, client] : clients) {
        if (client.remoteActor != nullptr || !IsClientActorEligible(client, play, now)) {
            continue;
        }
        if (now < client.retryActorAt) {
            nextActorRetry = std::min(nextActorRetry, client.retryActorAt);
            continue;
        }

        const auto slot = std::ranges::find(remoteActors, nullptr, &AnchorRemoteActor::actor);
        if (slot == remoteActors.end()) {
            RetryRemoteActor(client);
            continue;
        }

        slot->clientId = clientId;
        slot->transformation = client.transformation;
        client.remoteActor = &*slot;
        const auto& [pos, rot] = client.posRot;
        spawningActor = &*slot;
        Actor* actor = Actor_Spawn(&play->actorCtx, play, ACTOR_PLAYER, pos.x, pos.y, pos.z, rot.x, rot.y, rot.z,
                                   REMOTE_ACTOR_PARAMS + (slot - remoteActors.begin()));
        spawningActor = nullptr;
        if (actor == nullptr) {
            *slot = {};
            client.remoteActor = nullptr;
            RetryRemoteActor(client);
            continue;
        }
        if (slot->actor == nullptr) {
            // Actor_Init may defer the callback until its object is loaded.
            BindRemoteActor(*slot, actor);
        }
        if (!slot->initialized && !slot->retiring && actor->init == nullptr) {
            // A hook can veto initialization even when Actor_Spawn returns an actor.
            FailRemoteActorInit(*slot);
        }

        // Move the new actor between the actual lists before Actor_UpdateAll.
        // Actor_ChangeCategory defers that move, so an early deletion would
        // otherwise try to unlink it from the wrong list.
        Actor_RemoveFromCategory(play, &play->actorCtx, actor);
        Actor_AddToCategory(&play->actorCtx, actor, ACTORCAT_NPC);
    }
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
