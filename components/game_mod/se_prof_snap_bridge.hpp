#pragma once

#include "cscr_main.h"
#include "../../sdk/include/lmse/lmse_debug.h"

#include <cstdint>

// Coordinator registration, hook installation, and lifecycle hooks
void SE_RegisterProfilerBuiltins();
void SE_RegisterProfilerCommands();
void SE_InstallProfilerHooks();
void SE_UninstallProfilerHooks();
void SE_ShutdownProfiler(scriptInstance_t inst);

// Zero-overhead VM call/exit and per-frame hooks
void SE_ProfilerOnVmCallEnter(int inst, std::uintptr_t codePos);
void SE_ProfilerOnVmCallExit(int inst);
void SE_ProfilerOnFrameEnd();

// 7th "Profiler" tab inside se_devoverlay ImGui Dev Inspector
void SE_ProfilerRenderImGuiTab();

// Freecam / Catmull-Rom spline camera override hook (returns true when freecam overrides view)
bool SE_FreecamApplyToCalcView(float origin[3], float angles[3], float& fov, float dtSec);

// LmseDebugApi v3 tail callback implementations (to be wired into g_debugApi)
int     LMSE_CALL SE_DebugApi_SetEntityPose(int32_t entNum, const float origin[3], const float angles[3]);
int     LMSE_CALL SE_DebugApi_SetEntityModel(int32_t entNum, const char* modelName);
int32_t LMSE_CALL SE_DebugApi_SpawnTempEntity(const float origin[3], int32_t eventId, uint32_t eventParm);
int     LMSE_CALL SE_DebugApi_DeleteEntity(int32_t entNum);
int     LMSE_CALL SE_DebugApi_TriggerFx(const char* fxName, const float origin[3], const float angles[3]);
int     LMSE_CALL SE_DebugApi_PlaySoundAlias(const char* aliasName, const float origin[3], int32_t entNum);
int     LMSE_CALL SE_DebugApi_HotReloadAsset(int32_t assetType, const char* assetName, const char* filePath,
                                             char* outErrorBuf, uint32_t outErrorCap);
int     LMSE_CALL SE_DebugApi_GetProfilerSnapshot(int32_t scriptInstance, LmseProfilerSnapshot* outSnapshot,
                                                  uint32_t maxEntries);
