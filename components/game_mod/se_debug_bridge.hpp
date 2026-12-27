#pragma once

#include "cscr_main.h"
#include "../../sdk/include/lmse/lmse_debug.h"

#include <cstdint>

void SE_RegisterDebugBuiltins();
void SE_RegisterDebugCommands();
void SE_InstallDebugHooks();
void SE_UninstallDebugHooks();
void SE_ShutdownDebug(scriptInstance_t inst);
const LmseDebugApi* SE_GetDebugApi();
void SE_DebugRecordScriptFunction(int inst, const char* scriptPath, const char* funcName, std::uintptr_t codePos);
void SE_DebugRecordFrameDelta(float dtSeconds);
