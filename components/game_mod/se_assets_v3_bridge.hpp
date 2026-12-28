#pragma once

#include "cscr_main.h"

struct IDirect3DDevice9;

// Installs verified PatchGuard detours for SND_PlayInternal, SEH_StringEd_GetString_FastFile,
// StringTable_GetAsset_FastFile, and FX_SpawnEffect.
void SE_InstallAssetsV3Hooks();

// Registers all Wave 13B GSC/CSC builtins and methods (SoundAlias overrides, Weapon Profiles,
// LocalizedStrings, StringTables, FX modulation, and TrueType font atlas overlays).
void SE_RegisterAssetsV3Builtins();

// Reverts all live WeaponVariantDef/WeaponDef field edits and resets all Wave 13 runtime asset
// state on map shutdown / map_restart / disconnect.
void SE_ShutdownAssetsV3(scriptInstance_t inst);

// D3D9 device lifecycle hooks for cached TrueType font atlas textures and stateblocks.
void SE_AssetsV3OnDeviceLost();
void SE_AssetsV3OnDeviceReset();

// Renders queued SE_DrawFontText screen-space overlays using rasterized stb_truetype atlases.
// Lock-free atomic fast-path returns immediately with zero overhead when no text is active.
bool SE_AssetsV3HasFontOverlays() noexcept;
bool SE_AssetsV3HasPendingCleanup();
void SE_AssetsV3RenderFontOverlays(IDirect3DDevice9* dev);
