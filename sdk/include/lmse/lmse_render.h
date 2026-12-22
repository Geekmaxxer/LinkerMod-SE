#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lmse_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LmseRenderDrawInfo {
    uint32_t structSize;
    void*    d3d9Device;      /* IDirect3DDevice9* */
    uint32_t viewportWidth;
    uint32_t viewportHeight;
    float    timeSec;
    float    dtSec;
    int32_t  connState;       /* Client connection state (10 == CA_ACTIVE) */
    int32_t  isPaused;        /* Non-zero when cl_paused != 0 */
    int32_t  keyCatchers;     /* Client UI key-catcher bitmask (0x10 == KEYCATCH_UI) */
} LmseRenderDrawInfo;

typedef void (LMSE_CALL* LmseRenderDrawCb)(const LmseRenderDrawInfo* info, void* userData);
typedef void (LMSE_CALL* LmseDeviceEventCb)(void* d3d9Device, void* userData);

typedef struct LmseRenderApi {
    uint32_t structSize;

    uint32_t (LMSE_CALL* RegisterDrawCallback)(LmseRenderDrawCb cb, void* userData);
    uint32_t (LMSE_CALL* RegisterDeviceResetCallback)(LmseDeviceEventCb onLost, LmseDeviceEventCb onReset, void* userData);
    int      (LMSE_CALL* UnregisterCallback)(uint32_t handle);

    int (LMSE_CALL* LoadImage)(const char* assetName, const char* relPath);
    int (LMSE_CALL* UnloadImage)(const char* assetName);

    int (LMSE_CALL* LoadPostShader)(const char* id, const char* relPath);
    int (LMSE_CALL* SetShaderParam)(const char* id, int regIndex, float x, float y, float z, float w);
    int (LMSE_CALL* SetShaderEnabled)(const char* id, int enabled);
    int (LMSE_CALL* UnloadPostShader)(const char* id);

    int (LMSE_CALL* WorldToScreen)(const float worldPos[3], float outScreen[2]);
    int (LMSE_CALL* WorldDrawBeam)(const float startPos[3], const float endPos[3], float width, const float rgba[4], uint32_t durationMs);
    int (LMSE_CALL* WorldDrawBox3D)(const float centerPos[3], const float halfExtents[3], const float rgba[4], uint32_t durationMs);
    int (LMSE_CALL* SetEntityHighlight)(int entnum, const float rgb[3], float alpha, int throughWalls);
    int (LMSE_CALL* ClearEntityHighlight)(int entnum);

    int (LMSE_CALL* SetStockHudHidden)(const char* component, int hidden);

    /* Read-only per-frame client entity and local-player view queries (tail-appended; check structSize). */
    int (LMSE_CALL* GetEntityOrigin)(int entNum, float outOrigin[3]);
    int (LMSE_CALL* GetLocalPlayerViewState)(float outViewOrg[3], float outViewFwd[3], int* outIsMeleeing);
} LmseRenderApi;

#ifdef __cplusplus
}
#endif
