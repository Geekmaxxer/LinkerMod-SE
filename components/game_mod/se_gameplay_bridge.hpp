#pragma once

#include "cscr_main.h"

void SE_InstallGameplayHooks();
void SE_RegisterGameplayBuiltins();
void SE_ShutdownGameplay(scriptInstance_t inst);
void SE_RevertGlobalWeaponDefEdits();
