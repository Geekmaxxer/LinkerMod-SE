#pragma once

#include "cscr_main.h"

#include <cstdint>

struct GfxImage;
struct IDirect3DDevice9;
struct IDirect3DTexture9;

void SE_InstallRenderV3Hooks();
void SE_RegisterRenderV3Builtins();

// Submit one scheduled RTT camera via BO1's native ExtraCam pass right after main R_RenderScene.
void SE_RttSubmitExtraCamOnMainFrame(const void* mainRefdefPtr, std::uint64_t nowMs);

// Copy $missilecam RT 22 into active camera's D3DPOOL_DEFAULT texture, sync GfxImage binds,
// and draw SE_OverlayCameraRT quads. Safe to call on render thread in OnPrePresent.
bool SE_RttNeedsPresentWork() noexcept;
void SE_RttCaptureAndDrawOnPresent(IDirect3DDevice9* dev);

// Non-owning render-thread texture accessor for post-shader samplers (e.g. "rt:<camId>").
IDirect3DTexture9* SE_RttGetCameraTexture(const char* camId);

// Restore any RTT-bound GfxImage before retail Image_Release destroys it or another swapper binds it.
void SE_RttOnImageRelease(GfxImage* image);
void SE_RttRestoreBoundImageIfOwned(GfxImage* image);

// D3D9 device reset lifecycle hooks (called from R_ResetDevice / OnDeviceLost / OnDeviceReset).
void SE_RttOnDeviceLost();
void SE_RttOnDeviceReset();

// Complete reset on map shutdown / map_restart / disconnect.
void SE_ShutdownRenderV3(scriptInstance_t inst);
