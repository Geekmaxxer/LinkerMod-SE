#pragma once

#include "cscr_main.h"

struct IDirect3DDevice9;
struct IDirect3DTexture9;

// Decoupled callbacks registered by Coordinator so Wave 15B compiles cleanly
// without circular dependencies on se_render_bridge.cpp or RTT camera bridges.
using SeHotWatchReloadShaderFn = bool(*)(const char* targetId, const char* relPath, const char* absPath);
using SeHotWatchReloadImageFn  = bool(*)(const char* targetId, const char* relPath, const char* absPath);
using SeHotWatchReloadAudioFn  = bool(*)(const char* targetId, const char* relPath, const char* absPath);
using SeHotWatchResolveRtTexFn = IDirect3DTexture9*(*)(const char* rtCamId);

struct SeHotWatchCallbacks {
    SeHotWatchReloadShaderFn on_reload_shader = nullptr;
    SeHotWatchReloadImageFn  on_reload_image  = nullptr;
    SeHotWatchReloadAudioFn  on_reload_audio  = nullptr;
    SeHotWatchResolveRtTexFn resolve_rt_tex   = nullptr;
};

// Registers GSC/CSC builtins (SE_SetShaderTexture, SE_ClearShaderTexture,
// SE_WatchAsset, SE_UnwatchAsset, SE_GetHotWatchStats) and feature flags.
void SE_RegisterHotWatchBuiltins();

// Registers the se_hotwatch DVAR (0/1, default 0). Also lazily ensured on use.
void SE_RegisterHotWatchDvars();

// Registers decoupled reload and RTT texture resolver callbacks.
void SE_HotWatchSetCallbacks(const SeHotWatchCallbacks& callbacks);

// Drains debounced dirty asset events on the render thread and dispatches hot-reloads.
// Fast-path lock-free no-op when se_hotwatch == 0 and no pending purge.
void SE_HotWatchTickOnRenderThread(IDirect3DDevice9* dev);

// Binds custom shader texture samplers (s2..s7) for shaderId prior to post-shader draw.
// Fast-path lock-free no-op when no custom shader textures are bound.
void SE_HotWatchBindSamplers(IDirect3DDevice9* dev, const char* shaderId);

// Unbinds slots s2..s7 after post-shader draw so no D3D9 texture leaks across passes.
void SE_HotWatchUnbindSamplers(IDirect3DDevice9* dev);

// Releases all cached D3D9 sampler textures on device lost and prepares for reset.
void SE_HotWatchOnDeviceLost();
void SE_HotWatchOnDeviceReset();

// Complete reset on map shutdown / map_restart / disconnect.
void SE_HotWatchShutdown();
void SE_ShutdownHotWatch(scriptInstance_t inst);
