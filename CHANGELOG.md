# Changelog

All notable changes in **LinkerMod-SE** compared to upstream [LinkerMod](https://github.com/Nukem9/LinkerMod) (`72ee05b`).

## [2.1.1] - 2026-12-28

Stability, memory-safety, concurrency, compatibility, and defect-hardening release across the runtime, renderer, networking, audio DSP, debugger, plugin host, and script bridges (`LMSE_API_VERSION = 3` unchanged; full `v1` + `v2` + `v3` binary plugin compatibility preserved).

### Fixed
- **Retail 2-Slot Spotlight Buffer Overflow (`R_AddDynamicSpotLight`):** Clamped dynamic spotlight writes to the retail 2-slot `scene.dynamicSpotLights` array at `0x03ACDF18` (preventing heap/BSS corruption beyond index 1), preserving weapon-attached spotlights cleanly across scene frames.
- **Client-Thread NetBus Race (`EXE_LOSTRELIABLECOMMANDS`):** Moved outbound client-to-server chunked NetBus command draining out of `SV_PostFrame` (server thread) into `SE_CoopTickClient` on the client main thread inside `CL_FinishMove`, eliminating the race on `clc.reliableSequence` (`0x028D9F20`) with `CL_WritePacket` and adding per-server-tick reliable-command pacing so sustained 64 KiB bursts complete cleanly without dropped commands.
- **High-FPS Poll-Loop Delta & Doppler Timing (`hk_SV_MapRestart`):** Replaced hardcoded `0.05s` frame deltas inside `hk_SV_MapRestart` with clamped `steady_clock` wall-clock deltas for client entities, custom projectiles, and 3D Audio Engine v3, and added a 20 Hz step accumulator in `SE_AudioV3UpdateOnGameFrame` so 10-20 Hz scripted 3D emitters preserve accurate Doppler pitch shifts at 250+ FPS.
- **`SpawnStruct()` Runtime Type Handling (`VAR_OBJECT` `0x11`):** Accepted `VAR_OBJECT` (`0x11`) alongside `VAR_ARRAY` and `VAR_STRUCT` across 7 script bridges (`se_assets_v3_bridge`, `se_debug_bridge`, `se_gameplay_bridge`, `se_geom3d_bridge`, `se_projectile_v2_bridge`, `se_stdlib_bridge`, `se_ui_bridge`) so `SpawnStruct()` descriptors work reliably with `SE_CreateWeaponProfile` and related struct-taking builtins.
- **Canonical Entity Field Inspection Under `developer 1`:** Prioritized `gScrCompilePub[inst].canonicalStrings` reverse lookup before `child.isStringKey` in `FillVarInfoFromChild` (`se_debug_bridge.cpp`) so `developer 1` source-line SL strings cannot shadow entity or struct field names during live debugging.
- **VM Debugger `IsDefined`, Stepping & SEH Deadlock Safety:** Fixed `se::vm::IsDefined` binding, hardened breakpoint stepping and entity inspection, and added automatic `RequestEmergencyResume()` in `DebuggerState::DispatchBreakpointHit` if an `OnBreakpointHit` plugin callback faults under SEH and leaves zero remaining listeners (preventing permanent VM pause deadlocks).
- **Plugin SEH Isolation & Canonical Fault Reporting:** Hardened SEH guards across all 21 plugin callback paths (`OnLoad`, `OnUnload`, `OnMapLoad`, `OnMapShutdown`, `OnPreMapRestart`, `OnFrameTick`, `OnD3D9Present`, `OnImGuiDraw`, `OnPmovePre`/`Post`, `OnCalcView`, `OnCalcViewmodel`, `OnBulletFire`, `OnNetMessage`, `OnBreakpointHit`, `OnConsoleOutput`, `OnScriptReload`, GSC/CSC builtins, divide-by-zero, and custom commands) and removed duplicate error logging on `OnImGuiDraw` eviction so only the faulted plugin is cleanly evicted while BO1 and healthy sibling plugins continue uninterrupted.
- **`SE_SpawnProjectile` Speed Overload Restoration:** Restored the `(weapon, origin, dirVec, speed[, owner[, target]])` argument form alongside `(weapon, origin, velocityVec[, owner[, target]])` in `GScr_SE_SpawnProjectile`.
- **Parsers, Sandbox FS, Audio DSP, NavMesh & D3D9 Hardening:**
  - Validated SFNT/TTC font tables before passing buffers to `stb_truetype`; hardened RFC 8259 JSON recursion bounds and iterative destruction against stack overflow; fixed UTF-8 wide-path conversion and Windows reserved device-name checks in sandboxed `userdata/` File I/O.
  - Hardened `stb_vorbis`, biquad/reverb/occlusion/Doppler audio DSP, Detour NavMesh queries, `BG_Pmove` v2, and RTT cameras against `NaN`/`Inf`, zero-length vectors, and malformed binary inputs while preserving 0 heap allocations on the audio DSP thread.
  - Hardened D3D9 resource lifecycle across repeated `vid_restart`, resolution changes, Alt-Tab focus loss, and ESC pause cycling with RTT cameras, multi-pass HLSL shaders, live `.hlsl` hot-watch, ImGui, 3D outlines, spotlights, animated images, and `.ttf` fonts active simultaneously.
  - Hardened `winmm.dll` proxy initialization and crash report archiving (`crash_<timestamp>.txt` + minidump persistence).
  - Hardened all ~907 GSC and CSC builtins against hostile wrong-type, freed-entity, out-of-range, `NaN`, and invalid-name arguments.

## [2.1.0] - 2026-12-27

### Fixed
- **Universal Steam CEG & 4GB LAA Retail Verification:** Replaced whole-file `BlackOps.exe` SHA-256 gating with PE header invariant checks (`Machine=0x014C`, `ImageBase=0x00400000`, `TimeDateStamp=0x4E601011`, `AddressOfEntryPoint=0x0056DA57`, `SizeOfImage=0x04277000`, German binary exclusion) plus 4 retail engine code/data memory anchors (`Com_Init` arena site, `DB_InitAssetEntryPool`, `CL_ParseSnapshot`, and `g_poolSize[0..7]`). Every legitimate Steam CEG copy (including 4GB LAA-patched executables) now receives full XAsset pool expansion (all 23 pools, including 254 weapons), the 64 MiB script compiler arena, and all runtime guards while still failing closed on modified or unsupported binaries.
- **Persistent Lighting Handle Storage for Client Entities:** Replaced stack-local `cachedLightingHandle` pointers passed to retail `R_AddXModelToScene` (`0x006B2A70`) with persistent 64-byte-aligned per-slot storage so asynchronous lighting worker threads never dereference reclaimed stack memory when rendering large client-entity scenes.
- **`Bullet_Process` Detour Stack Alignment:** Renamed the inline-assembly parameter `bp` to `fireParams` inside `CallBulletProcessOriginal` so MSVC x86 inline assembly pushes the 32-bit pointer rather than the 16-bit `BP` register (`66 55`).
- **Crash Report Flush Ordering:** Flush `crash_<timestamp>.txt` (including native registers, stack trace, and active GSC `file:line:col` provenance) and `linkermod-se.log` immediately before invoking `MiniDumpWriteDump` (`MiniDumpNormal`) so actionable text diagnostics are always persisted cleanly on disk.

### Added
- **Zero-Rebuild Runtime Asset Overrides:**
  - **Runtime SoundAlias Hijacking:** Added `SE_OverrideSoundAlias`, `SE_ClearSoundAliasOverride`, `SE_ClearAllSoundAliasOverrides`, and `SE_HasSoundAliasOverride` hooking retail `SND_PlayInternal` to route any stock or custom sound alias directly to loose `.wav`/`.ogg`/`.mp3`/`.flac` files in the active mod through LinkerMod-SE's 2D/3D DSP audio engine.
  - **Loose Weapon Overrides & Virtual Weapon Profiles:** Added `SE_LoadWeaponOverride`, `SE_CreateWeaponProfile`, `SE_ApplyWeaponProfile`, `SE_ClearWeaponProfile`, and `SE_GetWeaponProfile` (plus player methods) for runtime JSON/scripted weapon stat/display/audio/camo profiles with automatic revert on map shutdown.
  - **Runtime LocalizedStrings & StringTables:** Added `SE_SetLocalizedString`, `SE_ClearLocalizedString`, `SE_LoadLocalizedFile` (`.str` / `KEY=VALUE`), `SE_LoadStringTable`, `SE_UnloadStringTable`, and `SE_TableLookup` with live hooks into retail `SEH_StringEd_GetString_FastFile` and `StringTable_GetAsset_FastFile` (making virtual CSV tables transparently readable through stock `TableLookup`).
  - **FX Modulation & TrueType Font Rendering:** Added `SE_PlayFxEx`, `SE_SetFxTint`, `SE_ClearFxTint` (RGB tint, alpha, size/speed scaling) and vendored `stb_truetype` `.ttf`/`.otf` font loading and GPU overlay rendering (`SE_LoadFont`, `SE_UnloadFont`, `SE_HasFont`, `SE_DrawFontText`, `SE_ClearFontText`).
- **4,096+ Client-Side Visual Entities (`SE_ClientEnt*` & `lmse_client_ents.h`):**
  - Added 4,096-slot native client-side visual entities (`SE_ClientEntSpawn`, `Delete`, `DeleteAll`, `SetModel`, `SetOrigin`, `SetAngles`, `SetScale`, `MoveTo`, `RotateTo`, `Attach`, `PlayAnim`, `SetOutline`, `SetRadiusTrigger`, `GetCount`) injected directly into `R_AddXModelToScene` / `R_AddDObjToScene` with zero `g_entities` consumption, widened GPU silhouette outline support (`entnum < 1536`), and `sdk/include/lmse/lmse_client_ents.h` for native plugins.
- **Off-VM Collections, Spatial Queries, World Anchors & Async LZ4 Worker Pool:**
  - Added zero-`scrVarGlob` off-VM collections (`SE_Map*`, `SE_List*`, `SE_Set*`, `SE_PQueue*`), O(1) cell spatial hash queries (`SE_SpatialRebuild`, `SE_SpatialQueryRadius`, `SE_SpatialGetNearest`, `SE_SpatialGetVisibleInFov`), map-agnostic Zombies anchor classification (`SE_GetWorldAnchors`), capsule-traced safe placement (`SE_FindSafePlacementNear`), and `SE_GetLoadedWeaponRoster`.
  - Vendored BSD LZ4 (`SE_CompressLZ4`, `SE_DecompressLZ4`) and added a bounded, sandboxed 2-thread background async worker pool (`SE_AsyncWriteFile`, `SE_AsyncReadFile`, `SE_AsyncJsonParse`, `SE_AsyncJsonStringify`, `SE_AsyncHashFile`, `SE_AsyncCancelAll`) with automatic VM-thread callback dispatch and map-shutdown epoch cancellation.

- **Renderer Peak v3 (RTT Secondary 3D Cameras, HLSL v2 Samplers & Hot-Watch, Spotlights, Atmosphere Lerp & 3D World Geometry):**
  - Added Render-to-Texture secondary 3D cameras (`SE_CreateCameraRT`, `SE_SetCameraRTPose`, `SE_AttachCameraRT`, `SE_BindCameraRTToImage`, `SE_OverlayCameraRT`, `SE_DestroyCameraRT`, `SE_GetCameraRTStats`) powered by BO1's native ExtraCam pass with full `vid_restart` device-reset recovery.
  - Added custom HLSL v2 texture samplers (`SE_SetShaderTexture`, `SE_ClearShaderTexture` binding disk images/LUTs or `"rt:<camId>"` cameras to `s2..s7`) and `ReadDirectoryChangesW` `<50ms` live asset hot-reloading (`se_hotwatch`, `SE_WatchAsset`, `SE_UnwatchAsset`, `SE_GetHotWatchStats`) with source-preserving shader reload.
  - Added dynamic spotlights with light curves (`SE_AddDynamicSpotLight`, `SE_AttachSpotLight`, `SE_ClearDynamicSpotLights`), smooth atmosphere lerping (`SE_LerpFog`, `SE_LerpSun`, `SE_LerpFilmTweak`, `SE_ResetFilmTweak`), depth-tested 3D world geometry (`SE_WorldDrawArc`, `SE_WorldDrawRibbon`, `SE_WorldDrawRing`, `SE_WorldDrawDecal`, `SE_WorldDrawText3D`, `SE_WorldClearGeom3D`), and animated runtime textures (`SE_LoadAnimatedImage`, `SE_UnloadAnimatedImage`).
- **`BG_Pmove` v2 Movement Kit, Sidecar Detour NavMesh, Custom Projectiles, Cryo AI, Ragdoll & Weapon Lifecycle Bus:**
  - Added client-predicted `BG_Pmove` v2 movement mechanics (`SE_SetMoveV2Config`, `SE_GetMoveV2Config`, `SE_ResetMoveV2`, `SE_ApplyDash`, `SE_ApplyImpulse`, `SE_StartGrapple`, `SE_StopGrapple`, `SE_AddPhysicsZone`, `SE_RemovePhysicsZone`, `SE_ClearPhysicsZones`, `SE_OnWallrunStart`, `SE_OnWallrunEnd`, `SE_GetPmoveV2Stats`) for wallrunning, grappling hooks, directional dashes, jetpacks, and custom gravity/jump/bounce volumes.
  - Vendored zlib Recast/Detour for sidecar NavMesh pathfinding and dynamic obstacle carving (`SE_NavLoadMesh`, `SE_NavBuildBoxGrid`, `SE_NavAddObstacle`, `SE_NavRemoveObstacle`, `SE_NavClearObstacles`, `SE_NavFindPath`, `SE_NavRaycast`, `SE_NavFindNearestPoint`, `SE_NavGetStats`).
  - Added 60+ FPS custom projectile physics (`SE_SetProjectileBehavior`), proportional cryo/sprint AI speed scaling (`SE_SetAISpeedScale`/`Get`/`Clear`), ragdoll impulses (`SE_StartRagdollEx`, `SE_ApplyRagdollImpulse`), and deterministic weapon lifecycle callbacks (`SE_OnWeaponFirePre`, `SE_OnBulletImpact`, `SE_OnReloadStart`, `SE_OnReloadEnd`, `SE_OnAdsChanged`, `SE_OnMeleeHit`, `SE_OnWeaponSwitch`).
- **Replicated Co-op NetVars, Join Handshake, Ability Sync & `server_mod` Parity:**
  - Added delta-compressed replicated global and per-entity state tables (`SE_SetNetVar`, `SE_GetNetVar`, `SE_HasNetVar`, `SE_DeleteNetVar`, `SE_ClearNetVars`, `SE_OnNetVarChanged`, `SE_RemoveNetVarListener`, `SE_SyncNetVarsNow`) with automatic late-join full snapshot sync and gap-detected resync over the chunked reliable NetBus.
  - Added co-op join version/mod handshake verification (`SE_GetCoopHandshakeStatus`), remote client `BG_Pmove` v2 movement config/zone replication, and `se_core` NetVars/chunked-NetBus parity in `server_mod.dll`.
- **Audio Engine v3 (Wall/Water Occlusion & Doppler) & First-Class Gamepad/Controller Layer:**
  - Added zero-allocation Audio Engine v3 inline DSP occlusion (`SE_AudioSetOcclusion`, raycasted wall/water LPF & gain smoothing) and real-time velocity-tracked Doppler pitch shift (`SE_AudioSetDoppler`, `SE_AudioGetV3State`).
  - Added dynamically loaded XInput + RawInput gamepad support (`SE_GetGamepadConnected`, `SE_GetGamepadType`, `SE_GetGamepadAxis`, `SE_GetGamepadButton`, `SE_SetRumble`, `SE_StopRumble`, `SE_SetGamepadAimAssist`), automatic KB+M/Xbox/PlayStation glyph switching, ImGui gamepad navigation, analog-stick radial wheel selection, and `sdk/include/lmse/lmse_gamepad.h`.
- **Live GSC/CSC Flamegraph Profiler, `LmseDebugApi v3`, Freecam/Replay & Native World Snapshot SDK:**
  - Added a zero-overhead QPC GSC/CSC flamegraph profiler (`se_profiler 0/1`, `SE_ProfileStart`/`Stop`/`Reset`/`Mark`/`GetReport`, plus a 7th `"Profiler"` tab in `se_devoverlay` with rolling 120-frame histogram and per-function call/self/inclusive/max microsecond breakdown).
  - Extended `sdk/include/lmse/lmse_debug.h` (`LmseDebugApi v3`, backwards-compatible with v2 offsets) with 8 tail-appended live tooling endpoints (`SetEntityPose`, `SetEntityModel`, `SpawnTempEntity`, `DeleteEntity`, `TriggerFx`, `PlaySoundAlias`, `HotReloadAsset`, `GetProfilerSnapshot`), and added Catmull-Rom freecam splines (`SE_Freecam*`) and deterministic input/pose replay (`SE_Replay*`).
  - Added native server-frame pause/step fence and world snapshot primitives (`sdk/include/lmse/lmse_snapshot.h`, `SE_PauseServerFrame`, `SE_StepServerFrame`, `SE_CapturePlayerSnapshot`/`Restore`, `SE_CaptureActorSnapshot`/`Restore`, `SE_CaptureClockSnapshot`/`Restore`) enabling save-state and checkpoint plugins directly on top of LinkerMod-SE.
- **Plugin SDK v3 (`LMSE_API_VERSION = 3`) with Simultaneous `v1` + `v2` + `v3` Shims & New Starter Examples:**
  - Promoted the native C/C++ Plugin SDK to **`LMSE_API_VERSION = 3`** across **15 zero-warning C11/C++20 headers** (adding `lmse_client_ents.h`, `lmse_gamepad.h`, and `lmse_snapshot.h` to `LmseHostApi`) while preserving simultaneous binary-compatible `api=1` and `api=2` host shims so existing plugins continue loading alongside v3 plugins without recompilation.
  - Expanded total runtime-registered builtins to **907** (**470** server GSC functions, **77** server methods, **350** client CSC functions, **10** client methods), updated `tools/data/t5_builtins.json` and `lmse_gsc_audit.py`, and added two new v2.1.0 starter example mods (`examples/rtt_scope_and_nav_mod` and `examples/runtime_assets_and_audio_v3_mod`).

## [2.0.0] - 2026-12-26

### Added

#### Live Script Hot-Reload & Zero-Overhead VM Debugger
- **Live Loose-Script Hot-Reload (`se_reloadscript` / `SE_ReloadScript`):** Recompiles edited loose `.gsc` and `.csc` files mid-match into the expanded compiler arena and automatically rebinds live function entries and `ReplaceFunc` / `HookFunc` chains without restarting the map. Fails closed on syntax or compile errors with exact `file:line:col` diagnostics while leaving previously running bytecode intact.
- **Zero-Overhead Live VM Debugger & Introspection:** Atomic fast-path (`0%` cost when detached) opcode hook with `file:line` breakpoints, `Continue` / `StepOver` / `StepInto` / `StepOut` stepping, safe paused Win32 message pump, live thread/stack/local-variable/entity-field readback (`SE_DebugGetThreadCount`, `SE_DebugInspectEntity`), and real-time console output tapping.
- **Debugger SDK Contract (`sdk/include/lmse/lmse_debug.h`):** Exposes `LmseDebugApi` for external IDE and debugger bridge plugins (breakpoints, stepping, hot-reload, local/entity inspection, console output callbacks, and live telemetry snapshots).

#### Native Dear ImGui Mod UI Framework (`SE_UI_*` & `LmseUiApi`)
- Integrated **Dear ImGui v1.91.8** (D3D9 + Win32 backends) strictly after clean pre-overlay screenshots and post-process shaders, with full `R_ResetDevice` (`vid_restart`) device-reset safety and a zero-overhead fast path when all UI windows and inspectors are closed.
- Added 23 declarative GSC & CSC UI builtins (`SE_UI_CreateWindow`, `DestroyWindow`, `SetVisible`, `SetRect`, `SetTitle`, `SetTheme`, `AddText`, `AddButton`, `AddSlider`, `AddCheckbox`, `AddCombo`, `AddProgressBar`, `AddImage`, `AddSeparator`, `AddTabBar`, `AddTab`, `AddRadialWheel`, `SetWidgetText`, `SetWidgetValue`, `GetWidgetValue`, `RemoveWidget`, `ClearAll`, `OnEvent`) with automatic cursor capture, ESC pause menu interoperability, and map-shutdown teardown.
- Upgraded `se_devoverlay` to a 6-tab live ImGui **Dev Inspector** (`Overview`, `Asset Pools`, `Entities`, `GSC Threads`, `DVAR Explorer`, `Plugins`) and exposed shared ImGui context access to C++ plugins via `sdk/include/lmse/lmse_ui.h` (`LmseUiApi`).

#### Next-Gen Co-op Networking & Per-Client Targeting
- **Chunked Reliable 64 KiB Co-op NetBus (`SE_SendToClientLarge`, `SE_BroadcastToClientsLarge`, `SE_SendToServerLarge`):** Supports reliable payloads up to 64 KiB across BO1's 512-byte reliable command cap using sequence IDs, CRC32 validation, closed-loop client ACK pacing, per-client quotas, and timeout eviction.
- **Per-Client UI, Overlay, Shader & HUD Targeting:** Added player methods (`player SE_Overlay*`, `player SE_UI_CreateWindow` / `SetVisible`, `player SE_SetShaderEnabled` / `SetShaderParam`, `player SE_SetStockHudHidden`) to route visual updates to individual co-op clients cleanly.
- **Co-op Session Queries & `lmse_net.h`:** Added `SE_GetClientCount`, `SE_GetMaxClients`, `SE_GetClientPing`, `SE_GetClientName`, and `player SE_IsHost`, plus `sdk/include/lmse/lmse_net.h` (`LmseNetApi`) for native plugins.

#### AI/XAnim Blending, Custom Projectiles, Per-Hitloc Damage, Swept Traces & Atmosphere
- **AI & XAnim Control:** Added `SE_PlayAnim`, `SE_SetAnimRate`, `SE_SetAnimTime`, `SE_GetAnimLength`, `SE_ClearAnim`, `SE_SetAISightRange`, `SE_GetAISightRange`, and `SE_SetAIGoalRadius`.
- **Custom Projectiles & Callbacks:** Added `SE_SpawnProjectile` with `SE_OnProjectileSpawn` and `SE_OnProjectileExplode` event hooks.
- **Per-Hitloc Damage Scaling & Swept Volume Traces:** Added per-entity hitloc multipliers (`SE_SetHitlocDamageScale`, `SE_GetHitlocDamageScale`, `SE_ClearHitlocDamageScales`) integrated into `G_Damage`, plus swept `SE_TraceBox`, `SE_TraceSphere`, and `SE_TraceAllEntities`.
- **Dynamic Omni Lights, Tag Origins & Atmosphere:** Exposed `SE_AddDynamicLight`, `SE_ClearDynamicLights`, `SE_AttachDynamicLight`, `SE_DetachDynamicLight`, and `SE_GetTagOrigin` to both GSC and CSC, alongside auto-reverting `SE_SetFog`/`ResetFog`, `SE_SetSunColor`/`Direction`/`ResetSun`, and `SE_SetTimescaleSmooth`.

#### Real-Time Audio DSP v2 & Visual/Renderer Peak
- **Zero-Allocation Audio DSP Pipeline:** Added lock-free biquad LPF/HPF/BPF filters (`SE_AudioSetFilter`/`ClearFilter`), Schroeder/FDN reverb and 3D spatial reverb zones (`SE_AudioSetReverb`/`ClearReverb`/`AddReverbZone`/`ClearReverbZones`), smooth volume and pitch fades (`SE_AudioFadeVolume`/`FadePitch`), sample-accurate synchronized multi-stem music crossfading (`SE_AudioMusicCreateGroup`/`SetStemVolume`/`Crossfade`/`Stop`), and live RMS/peak metering (`SE_AudioGetPeakLevel`).
- **Multi-Pass HLSL, Depth Buffer, Flipbook Sprites & 3D XModel Outlines:** Added multi-pass ping-pong HLSL `ps_3_0` shader chaining with `passOrder` and optional depth-buffer (`$floatz`/`INTZ` bound to `s1`) sampling, animated flipbook sprite sheets (`SE_OverlaySprite`, `SE_OverlaySetUV`), and GSC/CSC 3D XModel silhouette outlines (`SE_SetEntityOutline`, `SE_ClearEntityOutline`, `SE_ClearAllEntityOutlines`).

#### Plugin SDK v2 (`LMSE_API_VERSION = 2`) with Binary-Compatible `v1` Shim
- Promoted the native C/C++ Plugin SDK to **`LMSE_API_VERSION = 2`** across **12 C11/C++20 headers** (`lmse_debug.h`, `lmse_ui.h`, `lmse_net.h` added; `lmse_render.h` and `lmse_audio.h` extended via `structSize`), while maintaining a full backwards-compatible **`LMSE_API_VERSION = 1` shim** so existing v1.0.x native plugins continue loading alongside v2 plugins without recompilation.
- **Plugin Render Context & Per-Frame Entity Queries (`LmseRenderApi`):** Appended backwards-compatible `connState`, `isPaused`, and `keyCatchers` fields to `LmseRenderDrawInfo`, plus `GetEntityOrigin`, `GetEntityTagOrigin`, `GetLocalPlayerViewState`, `AddDynamicLight`, and `ClearDynamicLights`.
- Expanded total registered builtins to **277 server GSC functions**, **63 server methods**, **200 client CSC functions**, and **9 client methods** (`549` total).

### Fixed
- **Graphical `CG_OwnerDraw` HUD Suppression:** Hooked retail graphical `CG_OwnerDraw` (`0x005ACCB0`) alongside `CG_OwnerDrawText` (`0x004CBF70`) and mapped graphical scorebar (`288`, `354`), action-slot (`290..297`), and compass (`150..159`, `170`, `180..188`) ownerDraw IDs so `SE_SetStockHudHidden` suppresses graphical widgets completely.
- **`SE_OverlayText` Font Scaling:** Honored `font_scale` via a quantized, device-reset-safe `ID3DXFont` cache (`10..128px`) instead of drawing every text overlay at one fixed size.
- **Active-Gameplay Overlay Gating:** Gated retained `SE_Overlay*` drawing on active unpaused gameplay (`CA_ACTIVE`, `cl_paused == 0`, `KEYCATCH_UI == 0`) so in-game overlays never bleed over main menus, loading screens, or the pause menu.
- **Map-Specific Autoload Filtering:** Added `ShouldAutoloadScriptForMap` so map-prefixed autoload scripts only compile when their target map is active.

## [1.0.0] - 2026-12-20

### Added

#### Script Extender Core (GSC & CSC)
- Dynamic, unlimited server and client builtin/method registries exposing **212 server GSC functions**, **33 server methods**, **150 client CSC functions**, and **4 client methods** with stock-collision protection.
- Runtime script function detouring: `ReplaceFunc`, chainable `HookFunc` / `CallOriginal` / `UnhookFunc`, and `SE_BypassNextDetour` on both GSC and CSC.
- Self-declaring mod manifests (`mods/<active_mod>/lmse.json`) supporting `min_lmse_version` checks, bounded `pool_requests`, `autoload_scripts`, and mod-scoped `plugins`, plus automatic discovery of loose scripts in `scripts/zm/`, `scripts/sp/`, and `clientscripts/`.
- 13-event typed callback bus (`SE_OnClientCommand`, `SE_OnChat`, `SE_OnDvarChanged`, `SE_OnKeyEvent`, `SE_OnMapShutdown`, `SE_OnPreMapRestart`, `SE_OnPerkChange`, `SE_OnActorSpawn`, `SE_OnWeaponFire`, `SE_OnMantleStart`, `SE_OnMantleEnd`, and mutable `SE_OnPlayerDamagePre` / `SE_OnActorDamagePre` returning modified damage or `0` to cancel before HP loss) with automatic cleanup on map unload.
- Lossless `~`-escaped **Co-op Server <-> Client Network Message Bus** (`SE_SendToClient`, `SE_BroadcastToClients`, `SE_SendToServer`, `SE_OnServerMessage`, `SE_OnClientMessage`).
- Live VM provenance diagnostics (`SE_DumpActiveThreads`, `se_dumpthreads`, `SE_PrintStackTrace`, `SE_GetVMStats`) resolving exact 1-based `file:line:col` script coordinates and feeding active call stacks into crash reports.

#### Standard Library, Rendering, Input & Audio
- Sandboxed 64-handle File I/O confined to `mods/<active_mod>/userdata/` with atomic temp-file + rename writes and strict traversal/reparse-point/executable-extension blocking.
- Native RFC 8259 JSON codec (`JSON_Parse`, `JSON_Stringify`, `JSON_LoadFile`, `JSON_SaveFile`), off-VM `SE_Doc*` handle store, and cross-map/cross-restart persistent storage (`SE_Storage*`).
- Extended string, regex, Base64, CRC32, SHA-256, bitwise, float-bit, math, real-world/high-res time, and independent seeded `Xoshiro256**` PRNG builtins on both GSC and CSC.
- Runtime DVAR (`DVAR_EXTERNAL` / `DVAR_ARCHIVE`) and 64-slot custom console command registration (`SE_RegisterDvar*`, `SE_RegisterCommand`, `DvarExists`, `DvarReset`, `DvarGetType`, `GetClientDvar`).
- Direct3D9 runtime 2D & 3D `GfxImage` texture swapping (`SE_LoadImage` / `SE_UnloadImage`, `Image_Release` & `R_ResetDevice` device-reset safe across `vid_restart`), custom `ps_3_0` HLSL post-process pixel shaders (`SE_LoadPostShader` / `SE_SetShaderParam`), clean MSAA-resolved pre-overlay and post-shader screenshots (`SE_CaptureScreenshot`), retained 2D overlays (`SE_Overlay*`), `SE_WorldToScreen`, 3D world primitives (`SE_WorldDrawBeam` / `Billboard` / `Box3D`), through-wall entity highlighting (`SE_SetEntityHighlight`), granular stock HUD suppression (`SE_SetStockHudHidden`), `SetTextUnlimited`, non-dev 3D debug draw, and toggleable in-game dev inspector (`se_devoverlay`).
- Full custom input & cursor mode (`SE_SetCursorMode`, `SE_GetCursorPos`, `SE_GetMouseDelta`, `SE_GetMouseScroll`, `SE_IsKeyDown`, `SE_GetAxis`, `SE_ConsumeInput`, `player GetInputDevice()`).
- Retail audio mixer controls (`SE_SetMasterMute`, `SE_SetMasterVolumeScale`, `SE_SetCinematicVolumeScale`, `SE_StopAllSounds`) without mutating user DVARs, plus a 32-voice external 2D & 3D spatialized audio engine supporting WAV, built-in Ogg Vorbis (`stb_vorbis`), MP3, and FLAC.

#### Gameplay Physics, Gunplay, Camera/Viewmodel, Perks & AI
- Opt-in client-predicted `BG_Pmove` movement physics and dynamic raycast ledge-mantling (`SE_SetMovePhysics`, `player SE_SetPlayerMovePhysics`) with zero-overhead pass-through when inactive and read-only live gameplay telemetry (`SE_GetGameplayStats`).
- Deterministic shot-index weapon recoil spray patterns (`SE_SetWeaponSprayPattern`), custom ballistics (`SE_SetWeaponBallistics`), global auto-reverting weapon props (`SE_GetWeaponProp` / `SE_SetWeaponProp` / `SE_ResetWeaponDef`), co-op-safe per-player weapon stat and camo overrides (`player SE_SetPlayerWeaponMod`, `player SE_SetWeaponCamo`), and left/right dual-wield clip helpers (`GetWeaponClipAmmoHand` / `SetWeaponClipAmmoHand`).
- Frame-rate native camera and viewmodel rig overrides with 7 eased lerp curves (`SE_SetCamera*`, `SE_LerpCamera`, `SE_SetViewmodel*`, `SE_LerpViewmodel`) and dynamic viewmodel part hiding and tag model attachments (`SE_ViewmodelHidePart` / `ShowPart` / `AttachModel` / `DetachModel`).
- Unlimited script-registered custom perks (`SE_RegisterPerk`, `SE_SetPerkModifier`, `player GetPerks()`), per-actor brain freezing (`actor SetActorFrozen`), XAnim/move-mode inspection, bounding-box/tag queries, and bounds-checked dynamic pathnode linking (`SE_GetAllPathNodes`, `SE_ConnectPathNodes`, `SE_DisconnectPathNodes`).

#### Engine Ceilings, Telemetry & Native Plugin SDK
- Universal **64 MiB** script compiler debug arena (`32..128 MiB` configurable via `linkermod-se.ini` or `+set se_compiler_arena_mb`).
- Relocated `g_assetEntryPool` from `32,767` to **`65,533`** usable entries and safely expanded **23 XAsset pools** (`rawfile`, `fx`, `xanim`, `xmodel`, `material`, `image`, `localize`, `stringtable`, `menu`, `menufile`, `ddl`, `techset`, `sound`, `lightdef`, and more).
- Expanded mod zone support to **16 logical zones** (`mod.ff` .. `mod15.ff`) with OpenAssetTools (OAT) interoperability.
- Live console telemetry commands: `se_poolstats`, `se_entstats`, `se_stringstats`, `se_memstats`, `se_dumpthreads`, `se_plugins`, and `se_onactive`.
- Versioned **Native C/C++ Plugin SDK (`LMSE_API_VERSION = 1`)** under `sdk/include/lmse/` (9 C11/C++20 headers with explicit `structSize` versioning, MSVC SEH fault isolation, global & mod-scoped plugin discovery, and a standalone CMake + Visual Studio starter template in `sdk/templates/native_plugin_template/`).

#### Authoring Tools & Configuration
- Upgraded `linker_pc.dll` with pinned `linker_pc.exe` verification, active CSV & recent-file crash/error context, DbgHelp crash minidumps, and deduplicated missing-asset summaries.
- Added `linkermod-se.ini` configuration loader and structured logging (`logs/linkermod-se.log`).
- Modernized `LinkerMod-SE.sln` and all component `.vcxproj` projects to MSVC C++20 (`Win32`), including fixing `components/gsc_parser/parser.vcxproj` to build `gsc_parser.exe` cleanly.

### Fixed
- **Retail breakable-glass `map_restart` crash:** Discards stale pre-primed loopback snapshots before `CA_PRIMED` to prevent `CL_ParseServerMessage: Illegible server message 202`.
- **Silent `zone/Common/mod.ff` shadowing:** Logical mod zone routing ensures `mods/<fs_game>/mod.ff` always takes precedence over unrelated global FastFiles.
- **Upstream `com_developer` nullptr crashes:** Replaced broken `com_developer` dereferences with the verified retail `developer` DVAR across `common.cpp`, `cscr_parser.cpp`, `cscr_vm.cpp`, and `scr_cmds.cpp`.
- **Upstream `scr_cmds.cpp` bugs:** Fixed missing `return;` statements after error/path-traversal checks, tightened traversal guards, fixed off-by-one handle bounds, and guarded `GScr_ChangeLevel`.
- **Weapon definition persistence across map reloads:** Added `BG_RevertPatchedWeaponDefs()` on `BG_ClearWeaponDef()`, `Com_FreeWeaponInfoMemory()`, and `DB_LoadXAssets`.
- **Upstream pool alignment & stride bugs:** Fixed `+4` vs `+8` pool header offset issues on `material` and `menu` pools and verified the 28-byte `ddl` stride.
- **Borderless fullscreen & D3D9Ex leaks:** Fixed `(3, 22)` borderless window offsets with proper `ScreenToClient` scaling and fixed D3D9Ex swapchain `QueryInterface` COM leaks.
- **Tooling & loader bugs:** Fixed `cod2map` `ConvertBSP_Post` heap buffer leak, hardened `Detours::X86` with exact modulo-32-bit `rel32` branch verification, updated `launcher_ldr.exe` to `AsInvoker` with injection timeout and Win32 error reporting, and fixed `proxy` (`winmm.dll`) filename copying, System32 forwarding, and clean opt-out (`LINKERMOD_SE_DISABLE=1`).
- **Runtime safety & crash reports:** Added `se::PatchGuard` retail byte verification before patching (fail-closed on mismatch) and upgraded `win_exception.cpp` to emit minidumps and readable traces (including active GSC call stacks) to `logs/crashes/`.
