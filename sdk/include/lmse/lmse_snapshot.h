#pragma once

#include <stddef.h>
#include <stdint.h>

#include "lmse_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LMSE_SNAPSHOT_MAX_CLIENTS       4u
#define LMSE_SNAPSHOT_MAX_GENTITIES     1024u
#define LMSE_SNAPSHOT_MAX_HELD_WEAPONS  15u
#define LMSE_SNAPSHOT_MAX_CLIP_SLOTS    15u
#define LMSE_SNAPSHOT_MAX_STOCK_SLOTS   15u

typedef struct LmsePlayerSnapshot {
    uint32_t structSize;        /* Must be set to sizeof(LmsePlayerSnapshot) */
    int32_t  clientNum;
    float    origin[3];
    float    viewangles[3];
    float    velocity[3];
    int32_t  pmFlags;
    float    viewHeightCurrent;
    int32_t  health;
    int32_t  maxHealth;
    int32_t  score;
    int32_t  kills;
    int32_t  downs;
    int32_t  revives;
    int32_t  headshots;
    uint32_t perksMask0;
    uint32_t activeWeapon;
    int32_t  offHandIndex;
    int32_t  weaponState;
    uint32_t heldWeaponCount;
    uint32_t heldWeapons[LMSE_SNAPSHOT_MAX_HELD_WEAPONS];
    int32_t  clipAmmo[LMSE_SNAPSHOT_MAX_CLIP_SLOTS][2];   /* { clipIndex, count } */
    int32_t  stockAmmo[LMSE_SNAPSHOT_MAX_STOCK_SLOTS][2]; /* { ammoIndex, count } */
} LmsePlayerSnapshot;

typedef struct LmseActorSnapshot {
    uint32_t structSize;        /* Must be set to sizeof(LmseActorSnapshot) */
    int32_t  entNum;
    int32_t  inuse;
    int32_t  eType;
    float    origin[3];
    float    angles[3];
    int32_t  health;
    int32_t  maxHealth;
    int32_t  moveMode;
    int32_t  animMode;
    int32_t  activeState;
    float    goalPos[3];
    int32_t  hasClaimedNode;
    int32_t  frozen;
} LmseActorSnapshot;

typedef struct LmseClockSnapshot {
    uint32_t structSize;        /* Must be set to sizeof(LmseClockSnapshot) */
    int32_t  levelTime;
    int32_t  levelPreviousTime;
    int32_t  levelFramenum;
    int32_t  svsTime;
    uint32_t rngSeed;
} LmseClockSnapshot;

typedef struct LmseSnapshotApi {
    uint32_t structSize;        /* sizeof(LmseSnapshotApi) */

    int (LMSE_CALL* PauseServerFrame)(int paused);
    int (LMSE_CALL* IsServerFramePaused)(void);
    int (LMSE_CALL* StepServerFrame)(void);

    int (LMSE_CALL* CapturePlayerSnapshot)(int clientNum, LmsePlayerSnapshot* out);
    int (LMSE_CALL* RestorePlayerSnapshot)(int clientNum, const LmsePlayerSnapshot* in);

    int (LMSE_CALL* CaptureActorSnapshot)(int entNum, LmseActorSnapshot* out);
    int (LMSE_CALL* RestoreActorSnapshot)(int entNum, const LmseActorSnapshot* in);

    int (LMSE_CALL* CaptureClockSnapshot)(LmseClockSnapshot* out);
    int (LMSE_CALL* RestoreClockSnapshot)(const LmseClockSnapshot* in);
} LmseSnapshotApi;

#ifdef __cplusplus
}
#endif
