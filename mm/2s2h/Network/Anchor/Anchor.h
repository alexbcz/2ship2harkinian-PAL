#ifndef NETWORK_ANCHOR_H
#define NETWORK_ANCHOR_H

#ifdef ENABLE_MULTIPLAYER

#include "2s2h/Network/Network.h"
#include "DummyPlayerDraw.h"

#include <array>
#include <chrono>
#include <map>
#include <string>

extern "C" {
#include "z64.h"
}

struct AnchorRemoteActor {
    Actor* actor = nullptr;
    uint32_t clientId = 0;
    uint8_t transformation = PLAYER_FORM_HUMAN;
    bool initialized = false;
    bool retiring = false;
};

struct AnchorClient {
    uint32_t clientId = 0;
    std::string name = "Player";
    bool online = false;
    bool self = false;
    bool isSaveLoaded = false;
    s16 sceneId = SCENE_MAX;
    s8 roomIndex = -1;
    s32 entrance = 0;

    uint8_t transformation = PLAYER_FORM_HUMAN;
    PosRot posRot{};
    CoopWire::Joints jointTable{};
    CoopWire::Joints upperJointTable{};
    uint8_t currentMask = 0;
    uint8_t rightHandType = 0;
    uint8_t leftHandType = 0;
    int8_t currentShield = 0;
    uint8_t sheathType = 0;
    int8_t heldItemAction = 0;
    uint8_t heldItemId = 0;
    int8_t itemAction = 0;
    uint32_t stateFlags1 = 0;
    uint32_t stateFlags2 = 0;
    uint32_t stateFlags3 = 0;
    float unk_B0C = 0.0f;
    int16_t unk_B28 = 0;
    int16_t unk_ACC = 0;
    int8_t invincibilityTimer = 0;
    AnchorRemoteActor* remoteActor = nullptr;
    std::chrono::steady_clock::time_point retryActorAt{};
    std::chrono::steady_clock::time_point lastUpdate{};
};

struct AnchorRoomState {
    uint32_t ownerClientId = 0;
};

class Anchor : public Network {
    friend void DummyPlayer_Init(Actor* actor, PlayState* play);
    friend void DummyPlayer_Update(Actor* actor, PlayState* play);
    friend void DummyPlayer_Draw(Actor* actor, PlayState* play);
    friend bool DummyPlayer_ShouldDraw(Actor* actor, PlayState* play, const DummyPlayerDrawFrustum* frustum,
                                       u32 drawFlagsMask);

  private:
    std::map<uint32_t, AnchorClient> clients;
    // Actor_Spawn caps the entire ActorContext at 255 actors. The slot number
    // fits in the low byte of params without using the player start-mode bits.
    std::array<AnchorRemoteActor, UINT8_MAX> remoteActors;
    AnchorRemoteActor* spawningActor = nullptr;
    bool shouldRefreshActors = false;
    bool clientStateDirty = true;
    bool lastLoaded = false;
    bool cycleCountdownActive = false;
    bool cycleResetAuthorized = false;
    bool cycleTransitionPending = false;
    bool lateJoinInfoReceived = false;
    bool hasTimeSample = false;
    uint32_t lastAdmittedId = 0;
    uint32_t roomOwner = 0;
    uint32_t generation = 0;
    uint32_t stateRevision = 0;
    uint32_t confirmedRevision = 0;
    CoopWire::Location lastLocation{};
    std::string lastName;
    std::chrono::steady_clock::time_point nextPlayerUpdate{};
    std::chrono::steady_clock::time_point nextClockUpdate{};
    std::chrono::steady_clock::time_point nextActorSelectionCheck{};
    std::chrono::steady_clock::time_point nextActorRetry = std::chrono::steady_clock::time_point::max();
    std::chrono::steady_clock::time_point nextLateJoinRequest{};
    std::chrono::steady_clock::time_point nextResetRequest{};
    std::chrono::steady_clock::time_point cycleCountdownEnd{};
    u16 lastObservedTime = 0;
    s32 lastObservedTimeSpeedOffset = 0;

    CoopWire::Location CurrentLocation() const;
    void ClearSession(bool preserveLocalEvents = false);
    void ProcessIncomingPacket(const CoopWire::Message& payload);
    void ProcessClientState(const CoopWire::Message& payload);
    void ProcessPlayerUpdate(const CoopWire::Message& payload);
    void ProcessTimeSync(const CoopWire::Message& payload);
    void ProcessTimeRequest(const CoopWire::Message& payload);
    void ProcessCycleResetCommit(uint32_t newGeneration);
    void ProcessLateJoinRequest(const CoopWire::Message& payload);
    void ProcessLateJoinInfo(const CoopWire::Message& payload);
    void TickMainThread();
    void TickGameplay();
    void RefreshClientActors(std::chrono::steady_clock::time_point now);
    bool IsClientActorEligible(const AnchorClient& client, const PlayState* play,
                               std::chrono::steady_clock::time_point now) const;
    AnchorRemoteActor* FindRemoteActor(const Actor* actor);
    const AnchorClient* GetRemoteActorClient(const AnchorRemoteActor& remote, const PlayState* play) const;
    void BindRemoteActor(AnchorRemoteActor& remote, Actor* actor);
    void RetireRemoteActor(AnchorRemoteActor& remote);
    void OnRemoteActorDeleted(Actor* actor);
    void OnRemotePlayDestroyed();
    void RetryRemoteActor(AnchorClient& client);
    void FailRemoteActorInit(AnchorRemoteActor& remote);
    void SendClientState();
    void SendPlayerUpdate();
    void SendClockSync();
    void SendLateJoinRequest();
    void RequestCycleReset();
    bool IsSaveLoaded() const;
    void QueueAnchorPacket(CoopWire::Message packet);

  public:
    static Anchor* Instance;
    uint32_t ownClientId = 0;
    AnchorRoomState roomStatePublic{};

    void RegisterHooks();
    bool JoinRoom(CoopTransport::Endpoint endpoint, CoopWire::Credential grant);
    void DisableRoom();
    bool ShouldBeginCycleReset();
    bool IsTimelineOwner() const;
    uint32_t GetOnlineMemberCount() const;
    int GetCycleCountdownSeconds() const;
    bool IsRoomOwner() const {
        return ownClientId != 0 && ownClientId == roomOwner;
    }
};

void DummyPlayer_Init(Actor* actor, PlayState* play);
void DummyPlayer_Update(Actor* actor, PlayState* play);
void DummyPlayer_Destroy(Actor* actor, PlayState* play);

#endif // ENABLE_MULTIPLAYER

#ifdef __cplusplus
extern "C" {
#endif
bool Multiplayer_ShouldBeginCycleReset(void);
#ifdef __cplusplus
}
#endif

#endif // NETWORK_ANCHOR_H
