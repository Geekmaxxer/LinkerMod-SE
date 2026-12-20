#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lmse_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (LMSE_CALL* LmseMapLoadCb)(const char* mapName, void* userData);
typedef void (LMSE_CALL* LmseMapShutdownCb)(int scriptInstance, int systemShutdown, void* userData);
typedef void (LMSE_CALL* LmsePreMapRestartCb)(void* userData);
typedef void (LMSE_CALL* LmseFrameTickCb)(float dtSec, void* userData);
typedef void (LMSE_CALL* LmsePmoveCb)(void* pm, void* ps, int clientNum, int isClient, void* userData);
typedef void (LMSE_CALL* LmseCalcViewCb)(int localClientNum, float viewOrg[3], float viewAngles[3], float* fovOverride, void* userData);
typedef void (LMSE_CALL* LmseCalcViewmodelCb)(int localClientNum, float gunOrientation[7], void* ps, void* userData);
typedef void (LMSE_CALL* LmseBulletFireCb)(int attackerEntNum, uint32_t weaponIndex, float* damageScale, float* spreadScale, void* userData);
typedef void (LMSE_CALL* LmseNetMessageCb)(int fromServer, int clientNum, const char* channel, const char* payload, void* userData);

typedef struct LmseEventApi {
    uint32_t structSize;

    int      (LMSE_CALL* Unregister)(uint32_t handle);

    uint32_t (LMSE_CALL* OnMapLoad)(LmseMapLoadCb cb, void* userData);
    uint32_t (LMSE_CALL* OnMapShutdown)(LmseMapShutdownCb cb, void* userData);
    uint32_t (LMSE_CALL* OnPreMapRestart)(LmsePreMapRestartCb cb, void* userData);
    uint32_t (LMSE_CALL* OnFrameTick)(LmseFrameTickCb cb, void* userData);

    uint32_t (LMSE_CALL* OnPmovePre)(LmsePmoveCb cb, void* userData);
    uint32_t (LMSE_CALL* OnPmovePost)(LmsePmoveCb cb, void* userData);
    uint32_t (LMSE_CALL* OnCalcView)(LmseCalcViewCb cb, void* userData);
    uint32_t (LMSE_CALL* OnCalcViewmodel)(LmseCalcViewmodelCb cb, void* userData);
    uint32_t (LMSE_CALL* OnBulletFire)(LmseBulletFireCb cb, void* userData);
    uint32_t (LMSE_CALL* OnNetMessage)(LmseNetMessageCb cb, void* userData);

    int      (LMSE_CALL* SendToClient)(int clientNum, const char* channel, const char* payload);
    int      (LMSE_CALL* SendToServer)(const char* channel, const char* payload);
} LmseEventApi;

#ifdef __cplusplus
}
#endif
