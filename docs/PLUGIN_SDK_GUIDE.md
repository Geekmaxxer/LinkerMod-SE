# LinkerMod-SE Native C/C++ Plugin SDK Guide

LinkerMod-SE includes a versioned C11/C++20 native plugin ABI (**`LMSE_API_VERSION = 3`**, with simultaneous backwards-compatible **`LMSE_API_VERSION = 1`** and **`LMSE_API_VERSION = 2`** shims) modeled after SKSE/F4SE. Native plugins compile as **32-bit x86 (Win32) DLLs** against only the public headers under `sdk/include/lmse/`, with zero dependency on LinkerMod-SE internal sources. Existing v1.0.x (`api=1`) and v2.0.0 (`api=2`) plugins continue to load side by side with v2.1.0 (`api=3`) plugins without recompilation.

## 1. Public SDK Headers (`sdk/include/lmse/`)

All **15 headers** compile cleanly under both C11 (`-std=c11 -Wall -Wextra -Werror`) and C++20 (`-std=c++20 -Wall -Wextra -Werror`):

| Header | Contents |
| --- | --- |
| `lmse_api.h` | Master `LmseHostApi` table, `LMSE_API_VERSION = 3` (`LMSE_API_VERSION_MIN = 1`), logging, and all 13 sub-API pointers |
| `lmse_plugin.h` | `LmsePluginInfo`, `LMSE_PluginQuery`, `LMSE_PluginLoad`, `LMSE_PluginUnload`, flags, `LMSE_CALL` / `LMSE_EXPORT` |
| `lmse_script.h` | Register GSC/CSC builtins & methods, typed arg getters/return setters, `ExecThread` |
| `lmse_events.h` | Lifecycle & gameplay hooks: `OnMapLoad`, `OnMapShutdown`, `OnPreMapRestart`, `OnServerFrame`, `OnClientFrame`, `OnPmovePre`/`Post`, `OnCalcView`, `OnCalcViewmodel`, `OnBulletFire`, `OnNetMessage` |
| `lmse_render.h` | D3D9 draw callback (`connState`, `isPaused`, `keyCatchers`), `WorldToScreen`, `GetEntityOrigin`, `GetEntityTagOrigin`, `GetLocalPlayerViewState`, `AddDynamicLight`, `ClearDynamicLights`, 2D/3D texture swaps, multi-pass HLSL shaders + depth access, 2D overlays, flipbook sprites, 3D primitives, 3D XModel silhouette outlines, stock HUD suppression, screenshots |
| `lmse_ui.h` | Shared Dear ImGui context registration (`RegisterDrawCallback`, `UnregisterDrawCallback`, `GetImGuiContext`, `WantCaptureMouse`, `WantCaptureKeyboard`) so plugins render custom ImGui windows cleanly on the shared D3D9 lifecycle |
| `lmse_debug.h` | Live debugger, hot-reload & profiler contract (`LmseDebugApi v3`, binary-compatible with v2): `ReloadScript`, `ListThreads`, `GetStackTrace`, `InspectLocalVars`, `InspectEntityFields`, breakpoints, `Continue`/`StepOver`/`StepInto`/`StepOut`, console output tap, live entity/FX/sound/asset mutation endpoints, and profiler snapshots |
| `lmse_net.h` | Co-op networking contract (`LmseNetApi`): chunked reliable 64 KiB `SendToClientLarge` / `BroadcastToClientsLarge` / `SendToServerLarge`, client count/max/ping/name/host queries, and message callbacks |
| `lmse_client_ents.h` | 4,096-slot native Client-Side Visual Entities & sidecar Detour NavMesh contract (`LmseClientEntsApi`): zero-`g_entities` model spawning/movement/outlines, box-grid/mesh NavMesh queries, and dynamic obstacle carving |
| `lmse_gamepad.h` | Gamepad & controller contract (`LmseGamepadApi`): XInput + RawInput connection/type/glyph queries, normalized stick/trigger axes, button states, dual-motor rumble, and aim-assist control |
| `lmse_snapshot.h` | Native world & VM snapshot contract (`LmseSnapshotApi`): server-frame pause/step fence, player/actor/clock snapshot capture & restore, and JSON serialization for save-state plugins |
| `lmse_audio.h` | Retail mixer mute/volume scaling + external 2D & 3D spatialized audio playback + real-time DSP (biquad filters, reverb & spatial reverb zones, occlusion, Doppler, smooth fades, synchronized multi-stem music crossfading, peak metering) |
| `lmse_assets.h` | XAsset lookup, pool telemetry, and pre-load pool size requests |
| `lmse_dvar.h` | Runtime DVAR & console command registration, DVAR getters/setters |
| `lmse_memory.h` | Verified retail binary info, `VerifyBytes`, `VerifyAndPatch`, `DetourFunction`, `PatchCall` |

Every interface struct begins with `uint32_t structSize` so future API revisions remain backwards-compatible without breaking existing plugins. Plugins compiled for `LMSE_API_VERSION = 1` or `LMSE_API_VERSION = 2` automatically receive their matching `LmseHostApi` shim view and keep working unchanged alongside `LMSE_API_VERSION = 3` plugins.

---

## 2. Plugin Discovery & Load Order

LinkerMod-SE discovers and loads plugins in deterministic sorted order:

1. **Global plugins:** `<Black Ops>\linkermod-se\plugins\*.dll`
2. **Manifest-declared mod plugins:** `mods\<active_mod>\lmse.json` `"plugins": ["plugins/my_plugin.dll"]`
3. **Mod folder plugins:** `mods\<active_mod>\plugins\*.dll`

Security and validation rules:
- Paths are canonicalized and confined to the plugin root (path traversal `..` and non-`.dll` extensions are rejected).
- Every loaded plugin's SHA-256 hash, name, version, API level, and scope (`global` or `mod`) are logged to `logs/linkermod-se.log`.
- Duplicate plugin names and incompatible `apiVersion` / `structSize` values are rejected cleanly before `LMSE_PluginLoad` is called.
- Use console command `se_plugins` at runtime to inspect all loaded plugins and fault states.

---

## 3. SEH Fault Isolation & Zero-Overhead Fast Paths

- `LMSE_PluginQuery`, `LMSE_PluginLoad`, `LMSE_PluginUnload`, and every registered plugin callback are wrapped in Win32 Structured Exception Handling (`__try` / `__except`).
- If a plugin triggers an access violation or other fatal SEH exception, LinkerMod-SE logs the plugin name, exception code, and address, marks the plugin faulted (`MarkPluginFaulted`), and evicts its callbacks so the game continues running cleanly.
- Callback dispatch checks an atomic subscriber counter before entering any lock or loop, preserving zero overhead when no plugin subscribes to an event.

---

## 4. Minimal Plugin Walkthrough (`sdk/templates/native_plugin_template/`)

```cpp
#include <lmse/lmse_api.h>

static const LmseHostApi* g_api = nullptr;
static uint32_t g_mapLoadHandle = 0;

static void LMSE_CALL OnMapLoad(const char* mapName, void*) {
    if (g_api && g_api->Log) {
        g_api->Log(LMSE_LOG_INFO, "my_lmse_plugin", mapName ? mapName : "<unknown>");
    }
}

static void LMSE_CALL GScr_MyPluginMultiply() {
    const auto* s = g_api->script;
    int32_t a = s->GetNumParam(LMSE_SCRIPT_SERVER) >= 1 ? s->GetInt(0, LMSE_SCRIPT_SERVER) : 0;
    int32_t b = s->GetNumParam(LMSE_SCRIPT_SERVER) >= 2 ? s->GetInt(1, LMSE_SCRIPT_SERVER) : 0;
    s->AddInt(a * b, LMSE_SCRIPT_SERVER);
}

extern "C" {

LMSE_EXPORT int LMSE_CALL LMSE_PluginQuery(LmsePluginInfo* outInfo) {
    if (!outInfo || outInfo->structSize < sizeof(LmsePluginInfo)) return 0;
    outInfo->structSize  = sizeof(LmsePluginInfo);
    outInfo->apiVersion  = LMSE_API_VERSION;
    outInfo->name        = "my_lmse_plugin";
    outInfo->author      = "Your Name";
    outInfo->version     = "1.0.0";
    outInfo->description = "Starter native plugin for LinkerMod-SE";
    outInfo->flags       = LMSE_PLUGIN_FLAG_NONE;
    return 1;
}

LMSE_EXPORT int LMSE_CALL LMSE_PluginLoad(const LmseHostApi* api) {
    if (!api || api->structSize < sizeof(LmseHostApi) || api->apiVersion != LMSE_API_VERSION) return 0;
    g_api = api;
    api->script->RegisterServerFunction("myplugin_multiply", &GScr_MyPluginMultiply);
    g_mapLoadHandle = api->events->OnMapLoad(&OnMapLoad, nullptr);
    return 1;
}

LMSE_EXPORT void LMSE_CALL LMSE_PluginUnload(void) {
    if (g_api && g_api->events && g_mapLoadHandle) {
        g_api->events->Unregister(g_mapLoadHandle);
    }
    g_api = nullptr;
}

} // extern "C"
```

## 5. Building a Plugin (32-bit x86 Win32 Required)

Because retail `BlackOps.exe` is a 32-bit x86 process, plugins **must** target `Win32` (`x86`):

```powershell
# Visual Studio / MSBuild
msbuild sdk\templates\native_plugin_template\native_plugin_template.vcxproj /p:Configuration=Release /p:Platform=Win32

# Or CMake (32-bit generator)
cmake -S sdk/templates/native_plugin_template -B build_plugin -A Win32
cmake --build build_plugin --config Release
```

Copy the resulting `.dll` into `mods/<your_mod>/plugins/` (or global `linkermod-se/plugins/`) and list it in `lmse.json` if mod-scoped.
