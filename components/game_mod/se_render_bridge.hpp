#pragma once

#include "cscr_main.h"

#include <cstdint>

struct GfxCmdBufContext;
struct GfxImage;
struct IDirect3DDevice9;
struct XSurface;

using SeUiRenderFn = void(*)(IDirect3DDevice9*);
using SeUiDeviceEventFn = void(*)();
using SeWorldLightsFn = void(*)();

void SE_InstallRenderHooks();
void SE_RegisterRenderBuiltins();
void SE_ShutdownRender(scriptInstance_t inst);

bool SE_HasActiveOutlineDraws();
void SE_OnPostDrawXModelSurf(GfxCmdBufContext context, const XSurface* xsurf, bool isSkinned, bool uncached);
void SE_ClearTagAtomCache();

// Wave 11 decoupled integration hooks & C++ helpers
void SE_RenderRegisterUiCallbacks(SeUiRenderFn onRender, SeUiDeviceEventFn onLost, SeUiDeviceEventFn onReset);
void SE_RenderRegisterWorldLightsCallback(SeWorldLightsFn onSubmitLights);
bool SE_RenderIsDepthSamplingAvailable();
bool SE_RenderSetEntityOutline(int entNum, float r, float g, float b, float a, float width, bool throughWalls);
void SE_RenderClearEntityOutline(int entNum);
void SE_RenderClearAllEntityOutlines();
bool SE_RenderLoadPostShaderOrdered(const char* id, const char* relPath, int passOrder);
std::uint64_t SE_GetTotalPresentFrames();
bool SE_IsActiveGameplayForOverlays();
void SE_RenderRestoreSwappedImageIfOwned(GfxImage* image);
