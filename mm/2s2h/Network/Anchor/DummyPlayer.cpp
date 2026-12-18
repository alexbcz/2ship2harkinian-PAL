#include "Anchor.h"
#include "2s2h/Network/Diagnostics.h"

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
extern PlayerAgeProperties sPlayerAgeProperties[PLAYER_FORM_MAX];
void ResourceMgr_UnregisterSkeleton(SkelAnime* skelAnime);
void Player_DrawGameplay(PlayState* play, Player* player, s32 lod, Gfx* cullDList,
                         OverrideLimbDrawFlex overrideLimbDraw);
PlayerAnimationHeader* Player_GetIdleAnim(Player* player);
void Player_Anim_PlayOnceMorph(PlayState* play, Player* player, PlayerAnimationHeader* animation);
u8 Player_IsCustomLinkModel(Player* player);
bool ResourceMgr_HasEnabledAlternateObjectAssets();
}

using namespace CoopDiagnostics;

namespace {
void ApplyJoints(SkelAnime& skeleton, const CoopWire::Joints& joints) {
    if (skeleton.jointTable == nullptr || skeleton.limbCount != PLAYER_LIMB_MAX) {
        return;
    }
    for (size_t i = 0; i < PLAYER_LIMB_MAX; ++i) {
        skeleton.jointTable[i] = { joints[i * 3], joints[i * 3 + 1], joints[i * 3 + 2] };
    }
    GET_APPEARANCE_FROM_JOINT_TABLE(skeleton.jointTable) = joints.back();
}

// The stock limb-chain lengths and mesh extents in the player objects,
// rounded up for equipment, leg adjustment and the larger form animations.
constexpr float ModelReach[PLAYER_FORM_MAX] = { 11500, 15000, 14000, 8200, 9500 };
constexpr float FootReach[PLAYER_FORM_MAX] = { 4500, 6000, 5500, 3200, 3100 };

float Dot(const Vec3f& a, const Vec3f& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

struct DrawBounds {
    Vec3f center;
    float radius;
    Vec3f halfAxisX{};
    Vec3f halfAxisY{};
};

bool OutsideClipPlane(float coordinate, float limit, const Vec3f& axis, const Vec3f& limitAxis,
                      const DrawBounds& bounds) {
    // The projected center is in homogeneous clip space. The plane normal
    // converts the sphere and optional box axes from world to clip units.
    const float distance = std::abs(coordinate) - limit - 0.125f;
    if (distance <= 0.0f) {
        return false;
    }

    const float sign = coordinate < 0.0f ? -1.0f : 1.0f;
    const Vec3f normal = { sign * axis.x - limitAxis.x, sign * axis.y - limitAxis.y, sign * axis.z - limitAxis.z };
    const float remaining =
        distance - std::abs(Dot(normal, bounds.halfAxisX)) - std::abs(Dot(normal, bounds.halfAxisY));
    return remaining > 0.0f && remaining * remaining > bounds.radius * bounds.radius * Dot(normal, normal);
}

bool IntersectsFrustum(const DummyPlayerDrawFrustum& frustum, DrawBounds bounds) {
    const auto& m = frustum.viewProjection;
    Vec3f pos;
    float w;
    SkinMatrix_Vec3fMtxFMultXYZW(const_cast<MtxF*>(&m), &bounds.center, &pos, &w);
    const Vec3f wAxis = { m.wx, m.wy, m.wz };
    const float aspect = frustum.aspectMultiplier;
    const Vec3f wideWAxis = { m.wx * aspect, m.wy * aspect, m.wz * aspect };
    return !OutsideClipPlane(pos.x, w * aspect, { m.xx, m.xy, m.xz }, wideWAxis, bounds) &&
           !OutsideClipPlane(pos.y, w, { m.yx, m.yy, m.yz }, wAxis, bounds) &&
           !OutsideClipPlane(pos.z, w, { m.zx, m.zy, m.zz }, wAxis, bounds);
}

Vec3f ModelRoot(const Player& player) {
    const auto& actor = player.actor;
    const auto& pose = player.skelAnime.jointTable[LIMB_ROOT_POS];
    Vec3f root{ static_cast<float>(pose.x), static_cast<float>(pose.y), static_cast<float>(pose.z) };
    // Match the root translation in Player_OverrideLimbDrawGameplayCommon.
    if (player.transformation != PLAYER_FORM_FIERCE_DEITY) {
        const auto flags = player.skelAnime.movementFlags;
        if (!(flags & ANIM_FLAG_4) || (flags & ANIM_FLAG_1)) {
            root.x *= player.ageProperties->unk_08;
            root.z *= player.ageProperties->unk_08;
        }
        if (!(flags & ANIM_FLAG_4) || (flags & ANIM_FLAG_UPDATE_Y)) {
            root.y *= player.ageProperties->unk_08;
        }
    }
    root.y -= player.unk_AB8;
    const auto& pos = actor.world.pos;
    const auto& rot = actor.shape.rot;
    MtxF transform;
    SkinMatrix_SetScaleRotateYRPTranslate(&transform, actor.scale.x, actor.scale.y, actor.scale.z, rot.x, rot.y, rot.z,
                                          pos.x, pos.y + actor.shape.yOffset * actor.scale.y, pos.z);
    Vec3f worldRoot;
    SkinMatrix_Vec3fMtxFMultXYZ(&transform, &root, &worldRoot);
    return worldRoot;
}

bool ShadowIntersectsFrustum(PlayState* play, Actor& actor, const DummyPlayerDrawFrustum& frustum, Vec3f root,
                             float scale, float motion, uint8_t form) {
    if (actor.shape.shadowDraw == nullptr || actor.shape.shadowAlpha == 0) {
        return false;
    }
    const auto& pos = actor.world.pos;
    const float floorOffset = pos.y - actor.floorHeight;
    const float shadowScale = actor.shape.shadowScale * scale;
    // The circle is on the floor, independently of the character's height.
    if (actor.floorPoly != nullptr && floorOffset > 0.0f && floorOffset < 500.0f &&
        IntersectsFrustum(frustum, { { pos.x, actor.floorHeight, pos.z }, shadowScale * 150.0f + motion })) {
        return true;
    }
    if (floorOffset >= 200.0f) {
        return false;
    }

    // ActorShadow_DrawFeet fades to zero after 30 units and stretches a
    // 35-unit foot mesh based on the bound lights' vertical direction.
    Lights lights{};
    Lights_BindAll(&lights, play->lightCtx.listHead, &actor.world.pos, play);
    float stretch = 0.0f;
    for (int i = 0; i < lights.numLights; ++i) {
        const auto& light = lights.l.l[i].l;
        if (light.dir[1] > 0 && (light.col[0] || light.col[1] || light.col[2])) {
            stretch = std::max(stretch, std::max(1.0f, 4.5f - light.dir[1] * 0.035f));
        }
    }
    if (stretch == 0.0f) {
        return false;
    }
    root.y -= 15.0f;
    const float radius = FootReach[form] * scale + shadowScale * 35.0f * stretch + motion;
    return IntersectsFrustum(frustum, { root, radius, {}, { 0.0f, 16.0f, 0.0f } });
}

bool NameTagIntersectsFrustum(const PlayState& play, const Actor& actor, const DummyPlayerDrawFrustum& frustum,
                              size_t nameBytes, float motion) {
    // Multiplayer tags are single-line, 0.75-scale billboards. Use the same
    // visibility limit as DrawNameTag and bound the label in its own plane.
    if (nameBytes == 0 || actor.xyzDistToPlayerSq >= 440000.0f) {
        return false;
    }
    const auto& m = play.billboardMtxF;
    const auto& pos = actor.world.pos;
    const float halfWidth = nameBytes * 6.0f + 8.0f;
    return IntersectsFrustum(frustum, { { pos.x + 12.0f * m.xy, pos.y + 16.0f + 12.0f * m.yy, pos.z + 12.0f * m.zy },
                                        motion,
                                        { halfWidth * m.xx, halfWidth * m.yx, halfWidth * m.zx },
                                        { 12.0f * m.xy, 12.0f * m.yy, 12.0f * m.zy } });
}

Counter ClassifyDraw(Actor& actor, PlayState& play, const DummyPlayerDrawFrustum& frustum, size_t nameBytes) {
    if (!frustum.valid) {
        return frustum.projectionMismatch ? Counter::RemoteFrustumFallbackProjectionMismatch
                                          : Counter::RemoteFrustumFallbackProjectionUnavailable;
    }

    auto& player = reinterpret_cast<Player&>(actor);
    const auto form = player.transformation;
    if (player.skelAnime.jointTable == nullptr || player.ageProperties == nullptr || form >= PLAYER_FORM_MAX) {
        return Counter::RemoteFrustumFallbackPose;
    }
    const auto& pos = actor.world.pos;
    const auto& prev = actor.prevPos;
    const float motion = std::abs(pos.x - prev.x) + std::abs(pos.y - prev.y) + std::abs(pos.z - prev.z);
    const float scale = std::max({ std::abs(actor.scale.x), std::abs(actor.scale.y), std::abs(actor.scale.z) });
    const auto root = ModelRoot(player);
    // Leave room for the special root translations in the draw override.
    const float rootPadding = (player.unk_AAA != 0 || (player.stateFlags3 & PLAYER_STATE3_2000)) ? 500.0f : 0.0f;
    float modelReach = ModelReach[form];
    if (player.itemAction == PLAYER_IA_DEKU_STICK) {
        modelReach = std::max(modelReach, 7500.0f + 5606.0f * std::abs(player.unk_B0C));
    }
    if (IntersectsFrustum(frustum, { root, (modelReach + rootPadding) * scale + motion }) ||
        NameTagIntersectsFrustum(play, actor, frustum, nameBytes, motion) ||
        ShadowIntersectsFrustum(&play, actor, frustum, root, scale, motion + rootPadding * scale, form)) {
        return Counter::RemoteFrustumAccepted;
    }

    // Alternate object assets and custom skeletons can extend past the stock bounds.
    if (ResourceMgr_HasEnabledAlternateObjectAssets()) {
        return Counter::RemoteFrustumFallbackAlternateAssets;
    }
    if (Player_IsCustomLinkModel(&player)) {
        return Counter::RemoteFrustumFallbackCustomModel;
    }
    return Counter::RemoteFrustumRejected;
}
} // namespace

void DummyPlayer_PrepareDrawFrustum(DummyPlayerDrawFrustum* frustum, const PlayState* play, Mtx* projection,
                                    float aspectMultiplier) {
    frustum->valid = false;
    frustum->projectionMismatch =
        projection != nullptr && std::memcmp(projection, &play->view.projection, sizeof(Mtx)) != 0;
    frustum->aspectMultiplier = aspectMultiplier;
    if (projection == nullptr || play->view.viewingPtr == nullptr || !std::isfinite(aspectMultiplier) ||
        aspectMultiplier <= 0.0f) {
        return;
    }

    MtxF view;
    Matrix_MtxToMtxF(projection, &frustum->viewProjection);
    Matrix_MtxToMtxF(play->view.viewingPtr, &view);
    SkinMatrix_MtxFMtxFMult(&frustum->viewProjection, &view, &frustum->viewProjection);
    for (const auto& column : frustum->viewProjection.mf) {
        for (const auto value : column) {
            if (!std::isfinite(value)) {
                return;
            }
        }
    }
    const auto& m = frustum->viewProjection;
    frustum->valid = m.wx != 0.0f || m.wy != 0.0f || m.wz != 0.0f || m.ww != 0.0f;
}

bool DummyPlayer_ShouldDraw(Actor* actor, PlayState* play, const DummyPlayerDrawFrustum* frustum, u32 drawFlagsMask) {
    if (actor->init != nullptr || actor->draw != DummyPlayer_Draw ||
        !((actor->flags | ACTOR_FLAG_INSIDE_CULLING_VOLUME) & drawFlagsMask)) {
        actor->flags &= ~ACTOR_FLAG_INSIDE_CULLING_VOLUME;
        return false;
    }

    size_t nameBytes = 0;
    Anchor& anchor = *Anchor::Instance;
    if (const auto* remote = anchor.FindRemoteActor(actor)) {
        const auto client = anchor.clients.find(remote->clientId);
        if (client != anchor.clients.end()) {
            nameBytes = client->second.name.size();
        }
    }
    const auto result = ClassifyDraw(*actor, *play, *frustum, nameBytes);
    auto& diagnostics = Collector::Instance();
    diagnostics.Add(Counter::RemoteFrustumTests);
    diagnostics.Add(result);
    if (frustum->projectionMismatch) {
        diagnostics.Add(Counter::RemoteFrustumProjectionMismatches);
    }

    if (result != Counter::RemoteFrustumRejected) {
        actor->flags |= ACTOR_FLAG_INSIDE_CULLING_VOLUME;
        return true;
    }

    // Keep an actor that passed the previous test for one draw at the edge,
    // then clear its visibility so the overlap cannot sustain itself.
    const bool grace = actor->isDrawn && (actor->flags & ACTOR_FLAG_INSIDE_CULLING_VOLUME);
    actor->flags &= ~ACTOR_FLAG_INSIDE_CULLING_VOLUME;
    const bool willDraw =
        (actor->flags & drawFlagsMask) || (grace && (drawFlagsMask & ACTOR_FLAG_INSIDE_CULLING_VOLUME));
    if (!willDraw) {
        diagnostics.Add(Counter::RemoteDrawsSkipped);
    }
    return willDraw;
}

void DummyPlayer_Init(Actor* actor, PlayState* play) {
    Player* player = reinterpret_cast<Player*>(actor);
    Anchor& anchor = *Anchor::Instance;
    auto* remote = anchor.FindRemoteActor(actor);
    if (remote == nullptr) {
        Actor_Kill(actor);
        return;
    }
    const AnchorClient* client = anchor.GetRemoteActorClient(*remote, play);
    if (client == nullptr) {
        anchor.RetireRemoteActor(*remote);
        return;
    }
    if (actor->update == nullptr || play->playerInit == nullptr) {
        anchor.FailRemoteActorInit(*remote);
        return;
    }

    player->maskObjectSegment = ZeldaArena_Malloc(0x3800);
    if (player->maskObjectSegment == nullptr) {
        anchor.FailRemoteActorInit(*remote);
        return;
    }

    player->csId = CS_ID_NONE;
    player->transformation = std::min<uint8_t>(client->transformation, PLAYER_FORM_MAX - 1);
    player->ageProperties = &sPlayerAgeProperties[player->transformation];
    player->heldItemAction = PLAYER_IA_NONE;
    player->heldItemId = ITEM_OCARINA_OF_TIME;
    Player_SetModelGroup(player, PLAYER_MODELGROUP_DEFAULT);
    play->playerInit(player, play, gPlayerSkeletons[player->transformation]);
    // Player_InitCommon can skip skeleton initialization in telescope mode.
    if (player->skelAnime.skeleton == nullptr || player->skelAnimeUpper.skeleton == nullptr) {
        anchor.FailRemoteActorInit(*remote);
        return;
    }
    Player_Anim_PlayOnceMorph(play, player, Player_GetIdleAnim(player));
    player->yaw = actor->shape.rot.y;

    actor->flags = ACTOR_FLAG_UPDATE_CULLING_DISABLED | ACTOR_FLAG_INSIDE_CULLING_VOLUME | ACTOR_FLAG_LOCK_ON_DISABLED;
    player->cylinder.base.acFlags = 0;
    player->cylinder.base.ocFlags2 = 0;
    player->cylinder.elem.acElemFlags = 0;
    NameTag_RegisterForActor(actor, client->name.c_str());
    remote->initialized = true;
    Collector::Instance().Add(Counter::RemoteCreated);
}

void DummyPlayer_Update(Actor* actor, PlayState* play) {
    Scope timing(Timer::RemoteUpdate);
    Player* player = reinterpret_cast<Player*>(actor);
    Anchor& anchor = *Anchor::Instance;
    const auto* remote = anchor.FindRemoteActor(actor);
    const auto* client =
        remote != nullptr && remote->initialized ? anchor.GetRemoteActorClient(*remote, play) : nullptr;
    if (client == nullptr) {
        actor->world.pos.x = -10000.0f;
        actor->world.pos.y = -10000.0f;
        actor->world.pos.z = -10000.0f;
        actor->shape.shadowAlpha = 0;
        return;
    }

    actor->shape.shadowAlpha = 255;
    const float blend = 0.45f;
    actor->world.pos.x += (client->posRot.pos.x - actor->world.pos.x) * blend;
    actor->world.pos.y += (client->posRot.pos.y - actor->world.pos.y) * blend;
    actor->world.pos.z += (client->posRot.pos.z - actor->world.pos.z) * blend;
    actor->shape.rot = client->posRot.rot;
    actor->world.rot = client->posRot.rot;
    ApplyJoints(player->skelAnime, client->jointTable);
    ApplyJoints(player->skelAnimeUpper, client->upperJointTable);

    player->maskObjectLoadState = 0;
    player->maskId = player->currentMask;
    player->currentMask = client->currentMask;
    player->rightHandType = client->rightHandType;
    player->leftHandType = client->leftHandType;
    player->currentShield = client->currentShield;
    player->sheathType = client->sheathType;
    player->heldItemAction = client->heldItemAction;
    player->heldItemId = client->heldItemId;
    player->itemAction = client->itemAction;
    player->stateFlags1 = client->stateFlags1;
    player->stateFlags2 = client->stateFlags2;
    player->stateFlags3 = client->stateFlags3;
    player->unk_B0C = client->unk_B0C;
    player->unk_B28 = client->unk_B28;
    player->unk_ACC = client->unk_ACC;
    player->invincibilityTimer = client->invincibilityTimer;

    PlayerItemAction modelAction = static_cast<PlayerItemAction>(
        player->itemAction > PLAYER_IA_MINUS1 ? player->itemAction : player->heldItemAction);
    if (modelAction < PLAYER_IA_NONE || modelAction >= PLAYER_IA_MAX) {
        modelAction = PLAYER_IA_NONE;
    }
    Player_SetModels(player, Player_ActionToModelGroup(player, modelAction));
}

void DummyPlayer_Draw(Actor* actor, PlayState* play) {
    Scope timing(Timer::RemoteDraw);
    Player* player = reinterpret_cast<Player*>(actor);
    Anchor& anchor = *Anchor::Instance;
    const auto* remote = anchor.FindRemoteActor(actor);
    if (remote == nullptr || !remote->initialized || anchor.GetRemoteActorClient(*remote, play) == nullptr) {
        return;
    }

    Collector::Instance().Add(Counter::RemoteDrawCalls);
    Collector::Instance().DrawnActor();
    Player_DrawGameplay(play, player, 1, gCullBackDList, Player_OverrideLimbDrawGameplayDefault);
}

void DummyPlayer_Destroy(Actor* actor, PlayState* play) {
    Player* player = reinterpret_cast<Player*>(actor);
    NameTag_RemoveAllForActor(actor);

    // Player_InitCommon uses embedded frame tables. The resource manager can
    // retain pointers to the skeletons, so unregister them without freeing
    // those tables. SkelAnime_InitFlex currently loads the Goron skeleton
    // without registering it, and unregistering an absent skeleton is safe.
    for (auto* skeleton : { &player->skelAnime, &player->skelAnimeUpper, &player->unk_2C8 }) {
        if (skeleton->skeleton != nullptr) {
            ResourceMgr_UnregisterSkeleton(skeleton);
        }
    }

    for (auto* collider : { &player->cylinder, &player->shieldCylinder }) {
        if (collider->base.actor == actor) {
            Collider_DestroyCylinder(play, collider);
        }
    }
    for (auto* collider : { &player->meleeWeaponQuads[0], &player->meleeWeaponQuads[1], &player->shieldQuad }) {
        if (collider->base.actor == actor) {
            Collider_DestroyQuad(play, collider);
        }
    }

    if (player->maskObjectSegment != nullptr) {
        ZeldaArena_Free(player->maskObjectSegment);
        player->maskObjectSegment = nullptr;
    }
}

#endif // ENABLE_MULTIPLAYER
