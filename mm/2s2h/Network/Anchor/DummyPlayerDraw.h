#ifndef DUMMY_PLAYER_DRAW_H
#define DUMMY_PLAYER_DRAW_H

#ifdef ENABLE_MULTIPLAYER
#ifdef __cplusplus
extern "C" {
#endif

#include "z64math.h"

struct Actor;
struct PlayState;

typedef struct {
    MtxF viewProjection;
    f32 aspectMultiplier;
    bool valid;
    bool projectionMismatch;
} DummyPlayerDrawFrustum;

void DummyPlayer_Draw(struct Actor* actor, struct PlayState* play);
void DummyPlayer_PrepareDrawFrustum(DummyPlayerDrawFrustum* frustum, const struct PlayState* play, Mtx* projection,
                                    f32 aspectMultiplier);
bool DummyPlayer_ShouldDraw(struct Actor* actor, struct PlayState* play, const DummyPlayerDrawFrustum* frustum,
                            u32 drawFlagsMask);

#ifdef __cplusplus
}
#endif
#endif
#endif
