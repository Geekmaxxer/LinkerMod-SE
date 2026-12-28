#pragma once

#include <cstdint>

struct LmseHostApi;

void SE_LoadPlugins();
void SE_FlushPluginCommands();
void SE_UnloadPlugins(bool processTerminating);
void SE_PrintPluginsToConsole();

const LmseHostApi* SE_GetPluginHostApiV1();
const LmseHostApi* SE_GetPluginHostApiV2();
const LmseHostApi* SE_GetPluginHostApiV3();

// Fast-path native plugin event dispatchers (zero-overhead atomic check when no plugin subscribed)
void SE_PluginDispatchMapLoad(const char* mapName);
void SE_PluginDispatchMapShutdown(int scriptInstance, int systemShutdown);
void SE_PluginDispatchPreMapRestart();
void SE_PluginDispatchFrameTick(float dtSec);
void SE_PluginDispatchPmovePre(void* pm, void* ps, int clientNum, int isClient);
void SE_PluginDispatchPmovePost(void* pm, void* ps, int clientNum, int isClient);
void SE_PluginDispatchCalcView(int localClientNum, float viewOrg[3], float viewAngles[3], float* fovOverride);
void SE_PluginDispatchCalcViewmodel(int localClientNum, float gunOrientation[7], void* ps);
void SE_PluginDispatchBulletFire(int attackerEntNum, std::uint32_t weaponIndex, float* damageScale, float* spreadScale);
void SE_PluginDispatchNetMessage(int fromServer, int clientNum, const char* channel, const char* payload);

bool SE_PluginHasDrawCallbacks();
void SE_PluginDispatchD3D9Draw(void* d3d9Device, std::uint32_t vpWidth, std::uint32_t vpHeight, float timeSec, float dtSec);
void SE_PluginDispatchD3D9DeviceLost(void* d3d9Device);
void SE_PluginDispatchD3D9DeviceReset(void* d3d9Device);

// Cross-bridge plugin attribution & SEH fault isolation helpers
std::uint32_t SE_ResolvePluginIdFromAddress(const void* addr);
void SE_MarkPluginFaultedWithAddress(std::uint32_t pluginId, const char* context,
                                     unsigned long excCode, const void* excAddr);
