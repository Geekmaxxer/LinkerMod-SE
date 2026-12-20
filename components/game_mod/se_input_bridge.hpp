#pragma once

#include "cscr_main.h"

void SE_InstallInputHooks();
void SE_RegisterInputBuiltins();
void SE_OnInputKeyEvent(int key, bool down);
void SE_ShutdownInput(scriptInstance_t inst);
