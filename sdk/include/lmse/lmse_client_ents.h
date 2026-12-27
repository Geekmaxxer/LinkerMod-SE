#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lmse_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Wave 14A: 4,096+ Client-Side Visual Entities, NavMesh & Spatial Query Sub-API.
 * Pure C11 and C++20 ABI-compatible plugin interface. */

#define LMSE_MAX_CLIENT_ENTS 4096u

typedef struct LmseClientEntsApi {
    uint32_t structSize; /* sizeof(LmseClientEntsApi) */

    /* Client-Side Visual Entity Lifecycle (zero server g_entities cost) */
    uint32_t (LMSE_CALL* Spawn)(const char* modelName, const float origin[3], const float angles[3]);
    int      (LMSE_CALL* Delete)(uint32_t id);
    int      (LMSE_CALL* DeleteAll)(void);

    /* Transform, Model, Interpolation & Presentation */
    int      (LMSE_CALL* SetModel)(uint32_t id, const char* modelName);
    int      (LMSE_CALL* SetOrigin)(uint32_t id, const float origin[3]);
    int      (LMSE_CALL* SetAngles)(uint32_t id, const float angles[3]);
    int      (LMSE_CALL* SetScale)(uint32_t id, float scale);
    int      (LMSE_CALL* MoveTo)(uint32_t id, const float dest[3], float timeSec, float accelSec, float decelSec);
    int      (LMSE_CALL* RotateTo)(uint32_t id, const float angles[3], float timeSec);
    int      (LMSE_CALL* PlayAnim)(uint32_t id, const char* animName, float rate, int loop);
    int      (LMSE_CALL* SetOutline)(uint32_t id, const float rgb[3], float alpha, float width, int throughWalls);
    uint32_t (LMSE_CALL* GetCount)(void);

    /* NavMesh & Spatial Query Hooks */
    int      (LMSE_CALL* NavBuildBoxGrid)(const float mins[3], const float maxs[3], float cellSize);
    uint32_t (LMSE_CALL* NavAddObstacle)(const float center[3], const float halfExtents[3]);
    int      (LMSE_CALL* NavRemoveObstacle)(uint32_t obstacleId);
    int      (LMSE_CALL* NavFindPath)(const float start[3], const float goal[3],
                                      float* outWaypointsXYZ, uint32_t maxWaypoints, uint32_t* outCount);
    uint32_t (LMSE_CALL* SpatialQueryRadius)(const float center[3], float radius,
                                             uint32_t* outEntityIds, uint32_t maxResults);
} LmseClientEntsApi;

#ifdef __cplusplus
}
#endif
