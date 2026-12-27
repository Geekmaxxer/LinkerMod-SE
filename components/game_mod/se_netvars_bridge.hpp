#pragma once

#include "cscr_main.h"

#include <cstdint>

void SE_RegisterNetVarsBuiltins();
void SE_InstallNetVarsHooks();
void SE_UninstallNetVarsHooks();
void SE_ShutdownNetVars(scriptInstance_t inst);

// Periodic server/client tick (lock-free fast-path skip when inactive/clean)
void SE_NetVarsTick();

// Optional client join/disconnect lifecycle hooks (safe to call from SV_DirectConnect/SV_DropClient)
void SE_NetVarsOnClientConnect(int clientNum);
void SE_NetVarsOnClientDisconnect(int clientNum);

// Channel handlers for Wave 9 chunked NetBus (__lmse_nv, __lmse_hs, __lmse_ab)
bool SE_NetVarsHandleServerCmd(int clientNum, const char* channel, const char* payload);
bool SE_NetVarsHandleClientCmd(const char* channel, const char* payload);

// Force immediate delta/ability flush from server to clients
bool SE_NetVarsSyncNow();

// Notify bridge that BG_Pmove / ability config changed and should replicate
void SE_NetVarsNotifyAbilityChanged();
