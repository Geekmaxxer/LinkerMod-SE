#pragma once

#include "cscr_main.h"

struct GfxImage;
struct IDirect3DDevice9;

// Registers all Wave 15C GSC & CSC builtins and entity methods.
void SE_RegisterGeom3dBuiltins();

// Submits active custom spotlights directly into retail scene.addedLight (0x03AC3070).
// Call inside hk_R_RenderScene for the main view. Lock-free fast-path skip when dormant.
void SE_Geom3dSubmitSpotLights();

// Ticks light curves, smooth atmosphere lerps, Text3D rise, animated GfxImage frames,
// and renders 3D world geometry primitives via D3D9 DrawPrimitiveUP.
// Lock-free fast-path skip when dormant.
void SE_Geom3dRenderOnPresent(IDirect3DDevice9* dev, const float viewProj[16], float dtSec);

// Releases D3D9 resources and restores swapped GfxImage pointers before device reset.
void SE_Geom3dOnDeviceLost();

// Marks animated textures for recreation after device reset.
void SE_Geom3dOnDeviceReset();

// Optional hook-in from hk_Image_Release so animated GfxImage pointers are restored before release.
void SE_Geom3dOnImageRelease(GfxImage* image);

// Complete automatic cleanup & atmosphere baseline revert on map shutdown / restart / disconnect.
void SE_ShutdownGeom3d(scriptInstance_t inst);
