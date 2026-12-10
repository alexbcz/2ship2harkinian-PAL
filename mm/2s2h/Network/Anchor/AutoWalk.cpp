#include "Anchor.h"

#ifdef ENABLE_MULTIPLAYER

#include <libultraship/bridge/consolevariablebridge.h>

#include "2s2h/GameInteractor/GameInteractor.h"
#include "2s2h/ShipInit.hpp"

#include <algorithm>
#include <chrono>

extern "C" {
#include "functions.h"
#include "rand.h"
#include "variables.h"
}

namespace {
constexpr const char* AUTOWALK_CVAR = "gNetwork.Anchor.AutoWalk";
constexpr f32 AUTOWALK_STICK_MAGNITUDE = 36.0f;
constexpr f32 AUTOWALK_RADIUS = 220.0f;
constexpr f32 AUTOWALK_RADIUS_TURN_START = 165.0f;
constexpr f32 AUTOWALK_TURN_RATE = 8192.0f; // binary-angle units per second (~45 degrees/s)

using Clock = std::chrono::steady_clock;

bool sHasWanderState = false;
bool sAutoWalkInputApplied = false;
bool sHasPreUpdatePosition = false;
s16 sHeading = 0;
s16 sTargetHeading = 0;
Vec3f sWanderOrigin{};
Vec3f sPreUpdatePosition{};
Clock::time_point sNextHeadingChange{};
Clock::time_point sLastHeadingUpdate{};
Clock::time_point sTurnAwayUntil{};

bool IsEnabled() {
    return CVarGetInteger(AUTOWALK_CVAR, 0) != 0 && Anchor::Instance != nullptr && Anchor::Instance->isConnected;
}

void ResetWanderState() {
    sHasWanderState = false;
    sAutoWalkInputApplied = false;
    sHasPreUpdatePosition = false;
}

void ChooseNextHeading(Clock::time_point now) {
    // Keep each heading for several seconds and choose a moderate turn, avoiding rapid reversals.
    const s16 turnMagnitude = static_cast<s16>(0x2000 + Rand_ZeroOne() * 0x4000);
    sTargetHeading = static_cast<s16>(sHeading + ((Rand_ZeroOne() < 0.5f) ? turnMagnitude : -turnMagnitude));
    const auto pause = std::chrono::milliseconds(3000 + static_cast<s32>(Rand_ZeroOne() * 4000));
    sNextHeadingChange = now + pause;
}

void UpdateHeading(Player* player, Clock::time_point now) {
    const f32 distanceFromOrigin = Math_Vec3f_DistXZ(&sWanderOrigin, &player->actor.world.pos);

    if (distanceFromOrigin >= AUTOWALK_RADIUS_TURN_START) {
        // Bias toward the starting point near the edge of the local wander area.
        sTargetHeading = Math_Vec3f_Yaw(&player->actor.world.pos, &sWanderOrigin);
        sNextHeadingChange = now + std::chrono::milliseconds(500);
    } else if (now >= sNextHeadingChange) {
        ChooseNextHeading(now);
    }

    f32 elapsedSeconds = std::chrono::duration<f32>(now - sLastHeadingUpdate).count();
    elapsedSeconds = std::clamp(elapsedSeconds, 0.0f, 0.1f);
    const s16 maxTurnStep = static_cast<s16>(std::max(1.0f, AUTOWALK_TURN_RATE * elapsedSeconds));
    Math_SmoothStepToS(&sHeading, sTargetHeading, 1, maxTurnStep, 1);
    sLastHeadingUpdate = now;
}

void OnPassPlayerInputs(Input* input) {
    sAutoWalkInputApplied = false;
    sHasPreUpdatePosition = false;

    if (!IsEnabled() || gPlayState == nullptr) {
        ResetWanderState();
        return;
    }

    Player* player = GET_PLAYER(gPlayState);
    if (player == nullptr || gSaveContext.save.saveInfo.playerData.health == 0 ||
        player->csAction != PLAYER_CSACTION_NONE || gPlayState->msgCtx.msgMode != MSGMODE_NONE ||
        IS_PAUSED(&gPlayState->pauseCtx) || gPlayState->gameOverCtx.state != GAMEOVER_INACTIVE ||
        gPlayState->transitionTrigger != TRANS_TRIGGER_OFF || gPlayState->transitionMode != TRANS_MODE_OFF) {
        return;
    }

    // Real controller input always takes priority over autonomous movement.
    if (input->cur.button != 0 || ABS_ALT(input->cur.stick_x) > 12 || ABS_ALT(input->cur.stick_y) > 12) {
        ResetWanderState();
        return;
    }

    const auto now = Clock::now();
    if (!sHasWanderState) {
        sHeading = player->actor.shape.rot.y;
        sTargetHeading = sHeading;
        sWanderOrigin = player->actor.world.pos;
        sLastHeadingUpdate = now;
        sNextHeadingChange = now;
        sTurnAwayUntil = Clock::time_point{};
        sHasWanderState = true;
    }

    UpdateHeading(player, now);
    if (now < sTurnAwayUntil) {
        return;
    }

    sPreUpdatePosition = player->actor.world.pos;
    sHasPreUpdatePosition = true;
    Actor_SetControlStickData(gPlayState, input, AUTOWALK_STICK_MAGNITUDE, sHeading);
    sAutoWalkInputApplied = true;
}

void KeepAutoWalkerInScene(Actor* actor) {
    if (!sAutoWalkInputApplied || !sHasPreUpdatePosition || gPlayState == nullptr || !IsEnabled()) {
        return;
    }

    Player* player = GET_PLAYER(gPlayState);
    if (player == nullptr || actor != &player->actor ||
        (gPlayState->transitionTrigger == TRANS_TRIGGER_OFF && gPlayState->transitionMode == TRANS_MODE_OFF)) {
        return;
    }

    // Walking into an automatic exit must not take the benchmark bot to another scene.
    actor->world.pos = sPreUpdatePosition;
    actor->prevPos = sPreUpdatePosition;
    actor->velocity.x = 0.0f;
    actor->velocity.z = 0.0f;
    actor->speed = 0.0f;
    player->speedXZ = 0.0f;
    gPlayState->transitionTrigger = TRANS_TRIGGER_OFF;
    gPlayState->transitionMode = TRANS_MODE_OFF;
    gPlayState->nextEntrance = gSaveContext.save.entrance;

    // Turn away smoothly and pause briefly so the same exit trigger is not hit again immediately.
    const s16 sideTurn = (Rand_ZeroOne() < 0.5f) ? 0x4000 : -0x4000;
    sTargetHeading = static_cast<s16>(sHeading + sideTurn);
    sNextHeadingChange = Clock::now() + std::chrono::seconds(4);
    sTurnAwayUntil = Clock::now() + std::chrono::milliseconds(350);
    sAutoWalkInputApplied = false;
    sHasPreUpdatePosition = false;
}

void RegisterAnchorAutoWalk() {
    GameInteractor::Instance->RegisterGameHook<GameInteractor::OnPassPlayerInputs>(OnPassPlayerInputs);
    GameInteractor::Instance->RegisterGameHookForID<GameInteractor::OnActorUpdate>(ACTOR_PLAYER,
                                                                                    KeepAutoWalkerInScene);
}

static RegisterShipInitFunc initFunc(RegisterAnchorAutoWalk);
} // namespace

#endif // ENABLE_MULTIPLAYER
