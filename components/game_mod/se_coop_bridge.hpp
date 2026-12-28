#pragma once

#include "cscr_main.h"
#include "../../sdk/include/lmse/lmse_net.h"

#include <cstdint>

void SE_RegisterCoopBuiltins();
void SE_InstallCoopHooks();
void SE_UninstallCoopHooks();
void SE_ShutdownCoop(scriptInstance_t inst);
bool SE_CoopHandleServerCmd(int clientNum, const char* channel, const char* payload);
bool SE_CoopHandleClientCmd(const char* channel, const char* payload);
void SE_CoopTickTimeouts();
void SE_CoopTickClient();
const LmseNetApi* SE_GetNetApi();

// Optional Wave 8 ImGui UI handler wiring for per-client targeted UI methods
using SE_CoopUiCreateWindowFn = bool(*)(const char* id, const char* title,
                                        float x, float y, float w, float h, std::uint32_t flags);
using SE_CoopUiSetVisibleFn = bool(*)(const char* id, bool visible);
void SE_CoopSetUiHandlers(SE_CoopUiCreateWindowFn createWinFn, SE_CoopUiSetVisibleFn setVisFn);
