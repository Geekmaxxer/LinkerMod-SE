#pragma once

#include "cscr_main.h"

void SE_RegisterWorldBuiltins();
void SE_InstallWorldHooks();
void SE_UninstallWorldHooks();
void SE_ShutdownWorld(scriptInstance_t inst);
void SE_TickWorldFrame();
int SE_WorldApplyHitlocDamageScale(int entNum, int hitLoc, int damage);
void SE_WorldSubmitAttachedLights();
