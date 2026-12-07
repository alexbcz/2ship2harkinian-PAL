#include "Anchor.h"

#ifdef ENABLE_MULTIPLAYER

#include "2s2h/NameTag/NameTag.h"

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include "functions.h"
#include "macros.h"
#include "variables.h"
#include "z64malloc.h"
#include "objects/object_test3/object_test3.h"
#include "objects/gameplay_keep/gameplay_keep.h"
extern PlayState* gPlayState;
extern PlayerAgeProperties sPlayerAgeProperties[PLAYER_FORM_MAX];
void Player_DrawGameplay(PlayState* play, Player* player, s32 lod, Gfx* cullDList,
                         OverrideLimbDrawFlex overrideLimbDraw);
PlayerAnimationHeader* Player_GetIdleAnim(Player* player);
void Player_Anim_PlayOnceMorph(PlayState* play, Player* player, PlayerAnimationHeader* animation);
}

#define DUMMY_CLIENT_ID static_cast<uint32_t>(player->zTargetActiveTimer)

void DummyPlayer_Init(Actor* actor, PlayState* play) {
    Player* player = reinterpret_cast<Player*>(actor);
    const size_t index = static_cast<size_t>(actor->params);
    if (index >= Anchor::Instance->actorIndexToClientId.size()) {
        Actor_Kill(actor);
        return;
    }

    const uint32_t clientId = Anchor::Instance->actorIndexToClientId[index];
    if (!Anchor::Instance->clients.contains(clientId)) {
        Actor_Kill(actor);
        return;
    }

    AnchorClient& client = Anchor::Instance->clients[clientId];
    player->zTargetActiveTimer = static_cast<s32>(clientId);
    actor->room = -1;
    player->csId = CS_ID_NONE;
    player->transformation = std::min<uint8_t>(client.transformation, PLAYER_FORM_MAX - 1);
    player->ageProperties = &sPlayerAgeProperties[player->transformation];
    player->heldItemAction = PLAYER_IA_NONE;
    player->heldItemId = ITEM_OCARINA_OF_TIME;
    Player_SetModelGroup(player, PLAYER_MODELGROUP_DEFAULT);
    play->playerInit(player, play, gPlayerSkeletons[player->transformation]);
    player->maskObjectSegment = ZeldaArena_Malloc(0x3800);
    Player_Anim_PlayOnceMorph(play, player, Player_GetIdleAnim(player));
    player->yaw = actor->shape.rot.y;

    actor->flags = ACTOR_FLAG_UPDATE_CULLING_DISABLED | ACTOR_FLAG_DRAW_CULLING_DISABLED |
                   ACTOR_FLAG_INSIDE_CULLING_VOLUME | ACTOR_FLAG_LOCK_ON_DISABLED;
    player->cylinder.base.acFlags = 0;
    player->cylinder.base.ocFlags2 = 0;
    player->cylinder.elem.acElemFlags = 0;
    NameTag_RegisterForActor(actor, client.name.c_str());
}

void DummyPlayer_Update(Actor* actor, PlayState* play) {
    Player* player = reinterpret_cast<Player*>(actor);
    const uint32_t clientId = DUMMY_CLIENT_ID;
    if (!Anchor::Instance->clients.contains(clientId)) {
        Actor_Kill(actor);
        return;
    }

    AnchorClient& client = Anchor::Instance->clients[clientId];
    const auto now = std::chrono::steady_clock::now();
    if (!client.online || !client.isSaveLoaded || client.sceneId != play->sceneId ||
        client.roomIndex != play->roomCtx.curRoom.num || client.lastUpdate.time_since_epoch().count() == 0 ||
        now - client.lastUpdate > std::chrono::seconds(3)) {
        actor->world.pos.x = -10000.0f;
        actor->world.pos.y = -10000.0f;
        actor->world.pos.z = -10000.0f;
        actor->shape.shadowAlpha = 0;
        return;
    }

    actor->shape.shadowAlpha = 255;
    const float blend = 0.45f;
    actor->world.pos.x += (client.posRot.pos.x - actor->world.pos.x) * blend;
    actor->world.pos.y += (client.posRot.pos.y - actor->world.pos.y) * blend;
    actor->world.pos.z += (client.posRot.pos.z - actor->world.pos.z) * blend;
    actor->shape.rot = client.posRot.rot;
    actor->world.rot = client.posRot.rot;
    memcpy(player->jointTableBuffer, client.jointTable.data(), client.jointTable.size());
    memcpy(player->jointTableUpperBuffer, client.upperJointTable.data(), client.upperJointTable.size());

    player->maskObjectLoadState = 0;
    player->maskId = player->currentMask;
    player->transformation = client.transformation;
    player->currentMask = client.currentMask;
    player->rightHandType = client.rightHandType;
    player->leftHandType = client.leftHandType;
    player->currentShield = client.currentShield;
    player->sheathType = client.sheathType;
    player->heldItemAction = client.heldItemAction;
    player->heldItemId = client.heldItemId;
    player->itemAction = client.itemAction;
    player->stateFlags1 = client.stateFlags1;
    player->stateFlags2 = client.stateFlags2;
    player->stateFlags3 = client.stateFlags3;
    player->unk_B0C = client.unk_B0C;
    player->unk_B28 = client.unk_B28;
    player->unk_ACC = client.unk_ACC;
    player->invincibilityTimer = client.invincibilityTimer;

    PlayerItemAction modelAction = static_cast<PlayerItemAction>(
        player->itemAction > PLAYER_IA_MINUS1 ? player->itemAction : player->heldItemAction);
    if (modelAction < PLAYER_IA_NONE || modelAction >= PLAYER_IA_MAX) {
        modelAction = PLAYER_IA_NONE;
    }
    Player_SetModels(player, Player_ActionToModelGroup(player, modelAction));
}

void DummyPlayer_Draw(Actor* actor, PlayState* play) {
    Player* player = reinterpret_cast<Player*>(actor);
    const uint32_t clientId = DUMMY_CLIENT_ID;
    if (!Anchor::Instance->clients.contains(clientId)) {
        Actor_Kill(actor);
        return;
    }

    const AnchorClient& client = Anchor::Instance->clients.at(clientId);
    if (!client.online || !client.isSaveLoaded || client.sceneId != play->sceneId ||
        client.roomIndex != play->roomCtx.curRoom.num || client.lastUpdate.time_since_epoch().count() == 0 ||
        std::chrono::steady_clock::now() - client.lastUpdate > std::chrono::seconds(3)) {
        return;
    }

    Player_DrawGameplay(play, player, 1, gCullBackDList, Player_OverrideLimbDrawGameplayDefault);
}

void DummyPlayer_Destroy(Actor* actor, PlayState*) {
    NameTag_RemoveAllForActor(actor);
}

#undef DUMMY_CLIENT_ID

#endif // ENABLE_MULTIPLAYER
