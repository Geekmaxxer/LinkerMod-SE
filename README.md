# LinkerMod-SE (LinkerMod Script Extender)

A modernized, backwards-compatible Script Extender, engine limit expander, and native C/C++ plugin platform for retail Steam PC **Call of Duty: Black Ops (T5)**, built on top of Nukem9 and SE2Dev's upstream [LinkerMod](https://github.com/Nukem9/LinkerMod) (`72ee05b`).

Upstream LinkerMod opened the door to custom maps and mods in Black Ops 1, but it is years old and still leaves mappers and scripters running into 2010 engine ceilings, retail crashes, and stock GSC limits. **LinkerMod-SE** keeps every existing LinkerMod map and mod working as-is, fixes long-standing retail and upstream bugs, lifts a huge number of hardcoded engine limits, and exposes hundreds of new scripting, rendering, audio, movement, weapon, and native plugin hooks without requiring game decompilation.

---

## What Changed Compared to Upstream LinkerMod

| Area | Upstream LinkerMod (`72ee05b`) | LinkerMod-SE (`v2.0.0`) |
| --- | --- | --- |
| **Backwards Compatibility** | Baseline | 100% drop-in compatible with upstream LinkerMod mods, v1.0.x mods, and `LMSE_API_VERSION = 1` native plugins; all new hooks stay dormant until a mod opts in |
| **Script Compiler Debug Arena** | 23 MiB (crashes on large script graphs) | **64 MiB default** (configurable `32..128 MiB`) |
| **Asset Entry Pool (`g_assetEntryPool`)** | 32,767 | **65,533** (matching `linker_pc.exe`'s 65,536-slot table) |
| **Expanded XAsset Pools** | 4 pools (`weapon`, `xmodel`, `material`, `image`) | **23 expanded pools** (including `rawfile`, `fx`, `xanim`, `localize`, `stringtable`, `menu`, `ddl`, and more) + `lmse.json` per-mod requests |
| **Mod FastFiles** | `mod.ff` .. `mod7.ff` (vulnerable to `zone/Common/mod.ff` shadowing) | **`mod.ff` .. `mod15.ff`** routed cleanly so global zones never shadow your mod |
| **Custom GSC & CSC Builtins** | 4 broken/dev-only file I/O slots | **277 server GSC functions, 63 server methods, 200 client CSC functions, 9 client methods** |
| **Mod Stacking & Live Iteration** | Must overwrite entire stock `.gsc` files and rebuild `mod.ff` | **`ReplaceFunc`**, chainable **`HookFunc` / `CallOriginal`**, loose script autoloading via `lmse.json`, **`se_reloadscript` live mid-match hot-reload**, and a zero-overhead live VM debugger |
| **Mod UI & HUD Framework** | Vanilla `.menu` & 31-HUD-elem limits | **Built-in Dear ImGui (`SE_UI_*` widgets, tabs, radial wheels, theming, 6-tab Dev Inspector) + shared `LmseUiApi` for C++ plugins**, retained 2D overlays, flipbook sprites, and granular stock HUD suppression |
| **Rendering, Shaders & Outlines** | Vanilla post-FX & static materials | **2D/3D runtime texture swaps, multi-pass chained HLSL `ps_3_0` shaders with depth buffer (`$floatz`/`INTZ`), 3D XModel silhouette outlines, dynamic omni lights, `WorldToScreen`, 3D world primitives** |
| **Custom Audio & Real-Time DSP** | Soundalias / `.sabs` / `.sabl` pipeline only | **Retail audio mixer controls + 32-voice external 2D & 3D audio engine** (WAV, built-in Ogg Vorbis, MP3, FLAC) with **zero-allocation DSP (biquad filters, spatial reverb zones, smooth fades, synchronized multi-stem music crossfading, peak metering)** |
| **Gameplay, AI, Projectiles & World** | 20 Hz server GSC only | **Client-predicted `BG_Pmove` movement & dynamic mantling, recoil spray patterns, co-op-safe per-player weapon/camo overrides, camera/viewmodel rigs, XAnim blending, custom projectiles, per-hitloc damage scales, swept traces, and runtime fog/sun/timescale** |
| **Co-op Networking** | 512-byte single server/client commands | **Chunked reliable 64 KiB Server <-> Client NetBus (`SE_SendTo*Large`)**, per-client UI/overlay/shader targeting, and live session/client queries |
| **Native Mod Extensions** | Requires forking and replacing `game_mod.dll` | **Versioned C/C++ Plugin SDK (`LMSE_API_VERSION = 2` with full `v1` binary compatibility shim, 12 headers)** and SEH crash isolation so multiple native plugins run side by side |
| **Diagnostics & Debugging** | Raw hex crash popups | **Crash minidumps with `file:line:col` GSC stack traces**, live pool/entity/string/memory/thread console commands, **`LmseDebugApi` live debugger/inspector**, and tabbed ImGui Dev Inspector |
| **Build & Launch Experience** | Mixed VS2013/VS2019 toolsets, UAC elevation prompts, basic `linker_pc` errors | **Modern MSVC C++20 solution**, `AsInvoker` `launcher_ldr.exe` + hardened drop-in `winmm.dll` proxy, and upgraded `linker_pc.dll` CSV/asset error reporting |

---

## Engine Limitations Fixed & Lifted

A lot of ambitious BO1 projects end up cutting features just to stay under 2010 limits. LinkerMod-SE audits and raises the ceilings that actually block mappers and scripters:

- **Script Compiler Debug Arena (`23 MiB -> 64 MiB`, up to `128 MiB`):** Fixes the out-of-memory crash when compiling large multi-file script graphs or heavy custom map logic.
- **Asset Entry Pool (`32,767 -> 65,533`) & 23 Expanded XAsset Pools:** Raises stock caps across `rawfile` (`1,024 -> 4,096`, max `8,192`), `fx` (`500 -> 1,024`, max `2,048`), `xanim` (`6,000 -> 8,192`, max `16,384`), `xmodel` (`1,000 -> 4,096`), `material` (`2,800 -> 4,096`), `image` (`3,200 -> 8,192`), `localize` (`10,240 -> 16,384`, max `32,768`), `stringtable` (`80 -> 256`, max `1,024`), `menu` (`850 -> 2,048`, max `4,096`), `menufile` (`164 -> 512`), `ddl` (`24 -> 128`), `techset` (`2,048 -> 4,096`), `sound` (`32 -> 128`), `lightdef` (`32 -> 128`), and more. Maps can declare their own safe pool requests right in `mods/<mod>/lmse.json` without asking players to edit config files.
- **16 Mod FastFiles & OAT Compatibility:** Supports `mod.ff` through `mod15.ff` with logical zone routing and full compatibility with OpenAssetTools (OAT)-built FastFiles and external IWIs.
- **Off-VM Overlays, Unlimited Text & Off-VM Documents:** Hardware-accelerated D3D9 2D overlays, `SetTextUnlimited()`, and native `SE_Doc*` / JSON storage let you build complex UIs, dynamic counters, and large data tables without burning BO1's 1,024-entity limit, 31-HUD-elem cap, or 3,112-configstring cap.
- **Live Leak & Ceiling Telemetry:** Run `se_poolstats`, `se_entstats`, `se_stringstats`, `se_memstats`, `se_dumpthreads`, or `se_devoverlay 1` in-game to see exactly which assets, entities, configstrings, or script threads are filling up before a map crashes.

> **Honest retail boundaries:** Some core netcode/struct sizes remain fixed by the engine (`1,024` simultaneous entities in `g_entities`, `254` distinct weapon indices in `playerState_s`, `16` fonts, `4,096` sorted materials, and `96` local variables per GSC function). LinkerMod-SE documents every ceiling clearly in [Asset Limits & Pools](docs/ASSET_LIMITS_AND_POOLS.md) and gives you off-entity overlays, per-player weapon overrides, and live telemetry so you rarely need to fight those caps.

---

## New Possibilities for Map & Mod Makers

Because LinkerMod-SE hooks directly into gameplay, rendering, audio, input, and networking while staying 100% opt-in, creators can build systems that used to require either ugly 20 Hz workarounds or a full engine decompilation:

- **Stackable Mods & Live Mid-Match Hot-Reload:** Hook into stock functions with `ReplaceFunc` or chainable `HookFunc` / `CallOriginal`, drop loose `.gsc` and `.csc` files into `mods/<mod>/`, declare them in `lmse.json`, and run `se_reloadscript <path>` mid-match to recompile and rebind functions live without restarting the map (with automatic syntax-error rollback).
- **Native Dear ImGui Mod UI & 6-Tab Dev Inspector:** Build interactive menus, shops, crafting stations, perk/skill trees, and radial wheels straight from GSC/CSC (`SE_UI_*`) or C++ plugins (`LmseUiApi`) with automatic cursor handling, custom theming, `vid_restart` safety, and zero overhead when hidden. Open `se_devoverlay 1` for a live tabbed inspector covering FPS, Asset Pools, Entities, GSC Threads, DVAR Explorer, and Plugins.
- **Multi-Pass HLSL Shaders, Depth Access, Flipbooks & 3D Outlines:** Hide individual vanilla HUD pieces (`ammo`, `crosshair`, `hitmarker`, `compass`, `stance`, `health`, `score`), render hardware-accelerated 2D overlays and animated flipbook sprite sheets (`SE_OverlaySprite`), project 3D coordinates with `SE_WorldToScreen`, draw 3D beams/billboards/boxes, render 3D XModel silhouette outlines (`SE_SetEntityOutline`) and dynamic omni lights (`SE_AddDynamicLight`), swap 2D/3D textures at runtime, and chain multi-pass HLSL `ps_3_0` post-processing shaders with depth buffer (`s1` `$floatz`/`INTZ`) sampling.
- **Interactive Input & Cursor Control:** Switch into free mouse-cursor mode, read raw mouse movement, scroll wheel, key events, and gamepad stick/trigger axes, and selectively consume vanilla inputs (`attack`, `move`, `use`, etc.).
- **Drop-In 2D/3D Audio & Zero-Allocation DSP Engine:** Play `.wav`, `.ogg` (built-in Ogg Vorbis decoder, works on any Windows PC), `.mp3`, or `.flac` files straight from disk in 2D or 3D world space with real-time biquad LPF/HPF/BPF filters, spatial reverb zones, smooth volume/pitch fades, sample-accurate synchronized multi-stem music crossfading, live RMS/peak metering, and retail audio mixer scaling.
- **Native-Speed Movement, Gunplay, AI, Projectiles & Atmosphere:** Tune client-predicted movement physics directly inside `BG_Pmove` (air acceleration, friction, sliding, double-jumping, custom gravity vectors, dynamic ledge-mantling), attach deterministic recoil spray patterns and custom ballistics, override weapon stats and camos per player in co-op, hide/attach viewmodel parts dynamically, drive smooth render-rate camera and viewmodel transitions, control AI XAnim blending, sight range, and goal radius, spawn custom projectiles with spawn/explode callbacks, configure per-hitloc damage multipliers, run swept box/sphere/multi-entity traces, and adjust fog, sun color/direction, and smooth timescale ramps at runtime.
- **Persistent Multi-Map Campaigns & 64 KiB Co-op NetBus:** Read and write structured JSON, files, and namespaced key-value storage (`SE_Storage*`) safely inside `mods/<mod>/userdata/`. Sync small or chunked reliable payloads up to 64 KiB (`SE_SendToClientLarge` / `SE_BroadcastToClientsLarge` / `SE_SendToServerLarge`) and route per-client overlays, UI windows, shaders, and HUD visibility cleanly across co-op players.
- **Custom Perks, Mutable Damage & Deep AI Control:** Register unlimited custom perks with real stat modifiers, intercept and modify or cancel player/actor damage *before* HP drops, freeze individual actors without pausing global AI, read bone/tag world origins (`SE_GetTagOrigin`), and dynamically connect or disconnect pathnodes for transforming arenas.
- **Native C/C++ Plugins (`LMSE_API_VERSION = 2` + Full `v1` Compatibility):** Ship standalone 32-bit x86 plugin DLLs built against `sdk/include/lmse/` (12 headers covering scripting, events, render, UI, audio DSP, networking, live debugging, assets, DVARs, and safe memory patching) with automatic SEH crash isolation and full binary compatibility with existing `v1` plugins.

---

## Retail & Upstream Bugs Fixed

Even if you never call a single new Script Extender function, LinkerMod-SE fixes a long list of crashes and headaches present in vanilla BO1 and upstream LinkerMod:

- **Breakable-Glass `map_restart` Crash (`Illegible server message 202`):** Discards stale pre-primed loopback snapshots during same-map restarts so maps with breakable glass stop crashing on `map_restart`.
- **Silent `zone/Common/mod.ff` Shadowing:** Routes active mod zones through unique logical names (`lmse_mod0..lmse_mod15`), guaranteeing your active mod's `mod.ff` is never silently overridden by a stray global file.
- **Upstream `com_developer` Null-Pointer Crashes:** Fixed null dereferences across `common.cpp`, `cscr_parser.cpp`, `cscr_vm.cpp`, and `scr_cmds.cpp` by binding the actual retail `developer` DVAR.
- **Upstream `scr_cmds.cpp` File I/O Bugs:** Fixed missing `return;` statements on developer/path-traversal failures and an off-by-one handle bounds overflow.
- **Weapon Def Drift Across Map Reloads:** Automatically reverts patched `WeaponDef` / `WeaponVariantDef` mutations on `DB_LoadXAssets`, `BG_ClearWeaponDef`, and `Com_FreeWeaponInfoMemory`.
- **XAsset Pool Alignment & Stride Bugs:** Fixed upstream `+4` vs `+8` pool header offset issues on `material` and `menu` pools and verified the 28-byte `ddl` pool stride.
- **Modern Windows Display & D3D9Ex Stability:** Full-panel borderless window snapping (`r_noborder 1` removes the `(3, 22)` frame offset with corrected mouse `ScreenToClient` scaling) and fixed D3D9Ex swapchain `QueryInterface` COM reference leaks.
- **Mod Tools & Loader Fixes:** Fixed `cod2map`'s `ConvertBSP_Post` heap buffer leak, hardened `Detours::X86` with exact `rel32` branch verification, made `launcher_ldr.exe` default to `AsInvoker` (no UAC popup friction) with proper injection timeouts and Win32 error diagnostics, fixed `proxy` (`winmm.dll`) filename copying and dynamic System32 forwarding, and upgraded crash reports to write timestamped minidumps with active `file:line:col` GSC stack traces under `logs/crashes/`.
- **Upgradeable `linker_pc.dll` Diagnostics:** Reports the active zone `.csv` and recently opened files on linker errors/crashes and collapses repetitive missing-asset error spam into a clean build summary.

---

## Compatibility Notice

LinkerMod-SE targets the retail Steam PC version of **Call of Duty: Black Ops** (`BlackOps.exe` SHA-256 `197e442b0505338399676cc6b38e14be031a4692867da6e00cda07c47f3e2f43`). Every runtime hook verifies the target binary and instruction bytes before patching and fails closed on mismatch rather than corrupting memory.

**Plutonium and other modified clients are not supported.** LinkerMod-SE loads a custom `game_mod.dll` into retail Steam `BlackOps.exe`; modified clients embed their own closed runtime loaders and do not allow replacing `game_mod.dll`.

---

## Quick Install

1. Download the latest `LinkerMod-SE` release archive from the **Releases** page.
2. Copy the contents of `install/` (`bin/` and `linkermod-se/`) into your retail Steam **Call of Duty: Black Ops** directory (back up any existing `bin/game_mod.dll` first if you want to keep it).
3. Launch the game using `bin\launcher_ldr.exe game_mod.dll ..\BlackOps.exe` (or drop `optional_proxy\winmm.dll` next to `BlackOps.exe` to launch straight through Steam; disable anytime by deleting `winmm.dll` or setting `LINKERMOD_SE_DISABLE=1`).
4. *(Optional)* Copy `linkermod-se\linkermod-se.ini.example` to `linkermod-se\linkermod-se.ini` if you want to customize global settings like the compiler arena size or default pool capacities.

New to making mods or maps with LinkerMod-SE? Start with the [Getting Started Guide](docs/GETTING_STARTED.md).

---

## Building from Source

Requires **Visual Studio 2022 or newer** with the Desktop C++ **Win32 (x86)** toolset (C++20).

1. Open `LinkerMod-SE.sln` in Visual Studio.
2. Select **`Release`** and **`Win32`** (retail `BlackOps.exe` and the Mod Tools binaries are 32-bit x86).
3. Build the solution (`Build -> Build Solution`). Compiled DLLs and executables output to `build\Release\`.

To build a standalone native C/C++ plugin against the public SDK, see [sdk/templates/native_plugin_template](sdk/templates/native_plugin_template) and the [Plugin SDK Guide](docs/PLUGIN_SDK_GUIDE.md).

---

## Documentation

| Guide | What It Covers |
| --- | --- |
| [Getting Started](docs/GETTING_STARTED.md) | Installation, `linkermod-se.ini`, `lmse.json`, autoloading scripts, practical modding recipes, and troubleshooting |
| [GSC API Reference](docs/GSC_API_REFERENCE.md) | Complete server-side GSC function and method reference (277 functions, 63 methods) |
| [CSC API Reference](docs/CSC_API_REFERENCE.md) | Complete client-side CSC function and method reference (200 functions, 9 methods) and Co-op Network Bus |
| [Asset Limits, Pools & Telemetry](docs/ASSET_LIMITS_AND_POOLS.md) | All 43 XAsset pools, raised ceilings, `lmse.json` pool requests, and live console monitors |
| [Mod Tools & Authoring Guide](docs/LINKER_AND_TOOLS_GUIDE.md) | Using upgraded `linker_pc.dll`, `asset_util.exe`, `gsc_parser.exe`, `asset_viewer.dll`, OAT, and loose-script iteration |
| [Native C/C++ Plugin SDK Guide](docs/PLUGIN_SDK_GUIDE.md) | Building 32-bit x86 `.dll` plugins with `sdk/include/lmse/`, lifecycle hooks, and SEH fault isolation |
| [Migrating from Upstream LinkerMod](docs/MIGRATION_FROM_LINKERMOD.md) | Drop-in upgrade notes, switching stock overrides to `HookFunc`, and migrating custom DLL bridges to plugins |
| [Changelog](CHANGELOG.md) | Full summary of additions, changes, and bug fixes in LinkerMod-SE |

---

## Credits & License

Built on upstream [LinkerMod](https://github.com/Nukem9/LinkerMod) (`72ee05b`) by **Nukem9**, **SE2Dev**, and contributors. Includes public-domain `stb_vorbis` by Sean Barrett for built-in Ogg Vorbis decoding and MIT-licensed Dear ImGui v1.91.8 by Omar Cornut. See [LICENSE](LICENSE) for full license and third-party notices.
