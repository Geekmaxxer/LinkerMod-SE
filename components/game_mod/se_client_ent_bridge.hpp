#pragma once

#include "cscr_main.h"
#include "../../sdk/include/lmse/lmse_client_ents.h"

#include <cstdint>

struct SeClientEntNavHooks {
    int      (LMSE_CALL* navBuildBoxGrid)(const float mins[3], const float maxs[3], float cellSize) = nullptr;
    uint32_t (LMSE_CALL* navAddObstacle)(const float center[3], const float halfExtents[3]) = nullptr;
    int      (LMSE_CALL* navRemoveObstacle)(uint32_t obstacleId) = nullptr;
    int      (LMSE_CALL* navFindPath)(const float start[3], const float goal[3],
                                      float* outWaypointsXYZ, uint32_t maxWaypoints, uint32_t* outCount) = nullptr;
};

void SE_RegisterClientEntBuiltins();
void SE_ClientEntsSubmitToScene(const float viewOrigin[3], float dtSec);
void SE_ClientEntsTickServer(float dtSec);
void SE_ShutdownClientEnts(scriptInstance_t inst);
void SE_ClientEntsBindNavHooks(const SeClientEntNavHooks& hooks);
const LmseClientEntsApi* SE_GetClientEntsApi();
