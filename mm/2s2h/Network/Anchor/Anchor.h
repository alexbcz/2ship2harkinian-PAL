#ifndef NETWORK_ANCHOR_H
#define NETWORK_ANCHOR_H

#ifdef ENABLE_MULTIPLAYER

#include "2s2h/Network/Network.h"

#include <array>
#include <chrono>
#include <map>
#include <string>
#include <vector>

extern "C" {
#include "z64.h"
}

struct AnchorClient {
    uint32_t clientId = 0;
    std::string name = "Player";
    std::string clientVersion;
    std::string teamId;
    bool online = false;
    bool self = false;
    bool isSaveLoaded = false;
    s16 sceneId = SCENE_MAX;
    s8 roomIndex = -1;
    s32 entrance = 0;

    uint8_t transformation = PLAYER_FORM_HUMAN;
    PosRot posRot{};
    std::array<u8, PLAYER_LIMB_BUF_SIZE> jointTable{};
    std::array<u8, PLAYER_LIMB_BUF_SIZE> upperJointTable{};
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
    Player* player = nullptr;
    std::chrono::steady_clock::time_point lastUpdate{};
};

struct AnchorRoomState {
    uint32_t ownerClientId = 0;
};

class Anchor : public Network {
    friend void DummyPlayer_Init(Actor* actor, PlayState* play);
    friend void DummyPlayer_Update(Actor* actor, PlayState* play);
    friend void DummyPlayer_Draw(Actor* actor, PlayState* play);
    friend void DummyPlayer_Destroy(Actor* actor, PlayState* play);

  private:
    std::atomic<bool> handshakePending{ false };
    std::map<uint32_t, AnchorClient> clients;
    std::vector<uint32_t> actorIndexToClientId;
    bool refreshingActors = false;
    bool shouldRefreshActors = false;
    bool wasConnected = false;
    bool clientStateDirty = true;
    bool cycleRequestSent = false;
    bool cycleResetAuthorized = false;
    bool cycleCountdownActive = false;
    bool lateJoinInfoReceived = false;
    bool timelineOwnerKnown = false;
    std::vector<uint32_t> visibleClientIds;
    uint64_t currentCycleResetId = 0;
    uint64_t lastCommittedCycleResetId = 0;
    std::string status = "Disconnected";
    std::string lastPresenceTeam;
    std::chrono::steady_clock::time_point nextPlayerUpdate{};
    std::chrono::steady_clock::time_point nextClockUpdate{};
    std::chrono::steady_clock::time_point nextActorSelectionCheck{};
    std::chrono::steady_clock::time_point nextLateJoinRequest{};
    std::chrono::steady_clock::time_point cycleCountdownStart{};
    u16 lastObservedTime = 0;
    s32 lastObservedTimeSpeedOffset = 0;
    bool hasTimeSample = false;

    nlohmann::json PrepClientState();
    nlohmann::json PrepRoomState();
    void ProcessIncomingPacket(const nlohmann::json& payload);
    void ProcessAllClientState(const nlohmann::json& payload);
    void ProcessClientState(const nlohmann::json& payload);
    void ProcessPlayerUpdate(const nlohmann::json& payload);
    void ProcessTimeSync(const nlohmann::json& payload);
    void ProcessTimeRequest(const nlohmann::json& payload);
    void ProcessCycleResetRequest(const nlohmann::json& payload);
    void ProcessCycleResetCountdown(const nlohmann::json& payload);
    void ProcessCycleResetCommit(const nlohmann::json& payload);
    void ProcessLateJoinRequest(const nlohmann::json& payload);
    void ProcessLateJoinInfo(const nlohmann::json& payload);
    void TickMainThread();
    void TickGameplay();
    void RefreshClientActors();
    std::vector<uint32_t> GetVisibleClientIds() const;
    void SendHandshake();
    void SendClientState();
    void SendPlayerUpdate();
    void SendClockSync();
    void SendLateJoinRequest();
    void StartCycleResetCountdown();
    void UpdateTimelineOwner();
    bool IsSaveLoaded() const;
    std::string GetPresenceTeam() const;
    void QueueAnchorPacket(nlohmann::json packet);

  public:
    static Anchor* Instance;
    uint32_t ownClientId = 0;
    AnchorRoomState roomStatePublic{};

    void RegisterHooks();
    bool EnableRoom();
    void DisableRoom();
    void OnConnected() override;
    void OnDisconnected() override;
    bool ShouldBeginCycleReset();
    bool IsTimelineOwner() const;
    uint32_t GetOnlineMemberCount() const;
    int GetCycleCountdownSeconds() const;
    const std::string& GetStatus() const { return status; }
};

void DummyPlayer_Init(Actor* actor, PlayState* play);
void DummyPlayer_Update(Actor* actor, PlayState* play);
void DummyPlayer_Draw(Actor* actor, PlayState* play);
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
