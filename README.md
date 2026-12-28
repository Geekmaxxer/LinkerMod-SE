# LinkerMod-SE (LinkerMod Script Extender)

A modernized, backwards-compatible Script Extender, engine limit expander, and native C/C++ plugin platform for retail Steam PC **Call of Duty: Black Ops (T5)**, built on top of Nukem9 and SE2Dev's upstream [LinkerMod](https://github.com/Nukem9/LinkerMod) (`72ee05b`).

Upstream LinkerMod opened the door to custom maps and mods in Black Ops 1, but it is years old and still leaves mappers and scripters running into 2010 engine ceilings, retail crashes, and stock GSC limits. **LinkerMod-SE** keeps every existing LinkerMod map and mod working as-is, fixes long-standing retail and upstream bugs, lifts a huge number of hardcoded engine limits, and exposes hundreds of new scripting, rendering, audio, movement, weapon, and native plugin hooks without requiring game decompilation.

---

## What Changed Compared to Upstream LinkerMod

| Area | Upstream LinkerMod (`72ee05b`) | LinkerMod-SE (`v2.1.1`) |
| --- | --- | --- |
| **Retail Steam Compatibility** | Fixed binary expectations | **Universal Steam CEG & 4GB LAA compatible** via PE invariants + retail code/data anchors (works across all legitimate per-account Steam `BlackOps.exe` builds, while failing closed on unsupported binaries) |
| **Backwards Compatibility** | Baseline | 100% drop-in compatible with upstream LinkerMod mods, v1.0.x/v2.0.0 mods, and `LMSE_API_VERSION = 1` & `2` native plugins; all new hooks stay dormant until a mod opts in |
| **Script Compiler Debug Arena** | 23 MiB (crashes on large script graphs) | **64 MiB default** (configurable `32..128 MiB`) |
| **Asset Entry Pool (`g_assetEntryPool`)** | 32,767 | **65,533** (matching `linker_pc.exe`'s 65,536-slot table) |
| **Expanded XAsset Pools** | 4 pools (`weapon`, `xmodel`, `material`, `image`) | **23 expanded pools** (including `rawfile`, `fx`, `xanim`, `localize`, `stringtable`, `menu`, `ddl`, and more) + `lmse.json` per-mod requests |
| **Mod FastFiles & Runtime Assets** | `mod.ff` .. `mod7.ff` (must rebuild `.ff` for every tweak) | **`mod.ff` .. `mod15.ff`** routed cleanly + **zero-rebuild runtime overrides** for SoundAliases, weapon profiles, LocalizedStrings, StringTables, FX tints/scales, and `.ttf`/`.otf` fonts |
| **Custom GSC & CSC Builtins** | 4 broken/dev-only file I/O slots | **907 runtime builtins** (`470` server GSC functions, `77` server methods, `350` client CSC functions, `10` client methods) |
| **Client Visual Entities & Off-VM Data** | 1,024 `g_entities` & fixed `scrVarGlob` | **4,096 client-side visual entities** (`0` `g_entities` cost), off-VM `SE_Map`/`List`/`Set`/`PQueue`, O(1) spatial hash, world anchors, LZ4 compression, and background async worker pool |
| **Mod Stacking & Live Iteration** | Must overwrite entire stock `.gsc` files and rebuild `mod.ff` | **`ReplaceFunc`**, chainable **`HookFunc` / `CallOriginal`**, loose script autoloading via `lmse.json`, **`se_reloadscript` live mid-match hot-reload**, `<50ms` `se_hotwatch` asset reload, and a zero-overhead live VM debugger & flamegraph profiler |
| **Mod UI, HUD & Gamepad** | Vanilla `.menu` & 31-HUD-elem limits | **Built-in Dear ImGui (`SE_UI_*` widgets, tabs, radial wheels, theming, 7-tab Dev Inspector w/ Profiler) + shared `LmseUiApi`**, retained 2D overlays, flipbook sprites, stock HUD suppression, and **XInput/RawInput gamepad + auto glyph switching** |
| **Rendering, RTT Cameras & Shaders** | Vanilla post-FX & static materials | **RTT secondary 3D cameras (ExtraCam), 2D/3D/animated texture swaps, multi-pass chained HLSL `ps_3_0` shaders with depth (`s1`) & custom LUT/RTT samplers (`s2..s7`), spotlights, atmosphere lerps, 3D XModel outlines, and depth-tested 3D geometry** |
| **Custom Audio & Real-Time DSP** | Soundalias / `.sabs` / `.sabl` pipeline only | **Retail audio mixer controls + 32-voice external 2D & 3D audio engine** (WAV, built-in Ogg Vorbis, MP3, FLAC) with **zero-allocation DSP (biquad filters, spatial reverb zones, wall/water raycast occlusion, Doppler shift, fades, synchronized multi-stem music crossfading, peak metering)** |
| **Gameplay, NavMesh, AI & World** | 20 Hz server GSC only | **Client-predicted `BG_Pmove` v1/v2 (wallrun, grapple, dash, jetpack, physics zones, mantle), sidecar Detour NavMesh w/ dynamic obstacle carving, recoil spray patterns, per-player weapon/camo overrides, camera/viewmodel rigs, custom 60+ FPS projectiles, cryo AI, ragdoll impulses, and weapon lifecycle bus** |
| **Co-op Networking & Snapshots** | 512-byte single server/client commands | **Chunked reliable 64 KiB NetBus (`SE_SendTo*Large`)**, delta-compressed replicated **`SE_NetVar*`**, join handshake, `server_mod` parity, per-client visual targeting, and **native World Snapshot SDK (`lmse_snapshot.h`)** |
| **Native Mod Extensions** | Requires forking and replacing `game_mod.dll` | **Versioned C/C++ Plugin SDK (`LMSE_API_VERSION = 3` with simultaneous `v1` + `v2` + `v3` binary shims, 15 headers)** and SEH crash isolation so multiple native plugins run side by side |
| **Diagnostics & Debugging** | Raw hex crash popups | **Crash minidumps with `file:line:col` GSC stack traces**, live pool/entity/string/memory/thread console commands, **`LmseDebugApi v3`**, QPC flamegraph profiler, Catmull-Rom freecam/replay, and 7-tab ImGui Dev Inspector |
| **Build & Launch Experience** | Mixed VS2013/VS2019 toolsets, UAC elevation prompts, basic `linker_pc` errors | **Modern MSVC C++20 solution**, `AsInvoker` `launcher_ldr.exe` + hardened drop-in `winmm.dll` proxy, and upgraded `linker_pc.dll` CSV/asset error reporting |

---

## Engine Limitations Fixed & Lifted

A lot of ambitious BO1 projects end up cutting features just to stay under 2010 limits. LinkerMod-SE audits and raises the ceilings that actually block mappers and scripters:

- **Script Compiler Debug Arena (`23 MiB -> 64 MiB`, up to `128 MiB`):** Fixes the out-of-memory crash when compiling large multi-file script graphs or heavy custom map logic.
- **Asset Entry Pool (`32,767 -> 65,533`) & 23 Expanded XAsset Pools:** Raises stock caps across `rawfile` (`1,024 -> 4,096`, max `8,192`), `fx` (`500 -> 1,024`, max `2,048`), `xanim` (`6,000 -> 8,192`, max `16,384`), `xmodel` (`1,000 -> 4,096`), `material` (`2,800 -> 4,096`), `image` (`3,200 -> 8,192`), `localize` (`10,240 -> 16,384`, max `32,768`), `stringtable` (`80 -> 256`, max `1,024`), `menu` (`850 -> 2,048`, max `4,096`), `menufile` (`164 -> 512`), `ddl` (`24 -> 128`), `techset` (`2,048 -> 4,096`), `sound` (`32 -> 128`), `lightdef` (`32 -> 128`), and more. Maps can declare their own safe pool requests right in `mods/<mod>/lmse.json` without asking players to edit config files.
- **16 Mod FastFiles & OAT Compatibility:** Supports `mod.ff` through `mod15.ff` with logical zone routing and full compatibility with OpenAssetTools (OAT)-built FastFiles and external IWIs.
- **Off-VM Overlays, 4,096 Client Visual Entities, Unlimited Text & Off-VM Collections:** Hardware-accelerated D3D9 2D overlays, 4,096 client-side visual entities (`SE_ClientEnt*`), `SetTextUnlimited()`, and native `SE_Map`/`List`/`Set`/`PQueue` + `SE_Doc*` / JSON storage let you build dense worlds, complex UIs, and large data tables without burning BO1's 1,024-entity limit, 31-HUD-elem cap, `scrVarGlob` variable pool, or 3,112-configstring cap.
- **Live Leak & Ceiling Telemetry:** Run `se_poolstats`, `se_entstats`, `se_stringstats`, `se_memstats`, `se_dumpthreads`, or `se_devoverlay 1` in-game to see exactly which assets, entities, configstrings, or script threads are filling up before a map crashes.

> **Honest retail boundaries:** Some core netcode/struct sizes remain fixed by the engine (`1,024` simultaneous entities in `g_entities`, `254` distinct weapon indices in `playerState_s`, `16` fonts, `4,096` sorted materials, and `96` local variables per GSC function). LinkerMod-SE documents every ceiling clearly in [Asset Limits & Pools](docs/ASSET_LIMITS_AND_POOLS.md) and gives you off-entity overlays, per-player weapon overrides, and live telemetry so you rarely need to fight those caps.

---

## New Possibilities for Map & Mod Makers

Because LinkerMod-SE hooks directly into gameplay, rendering, audio, input, and networking while staying 100% opt-in, creators can build systems that used to require either ugly 20 Hz workarounds or a full engine decompilation:

- **Zero-Rebuild Runtime Asset Overrides & Live Hot-Reload:** Hijack stock or custom sound aliases onto loose audio files (`SE_OverrideSoundAlias`), define runtime JSON/scripted weapon profiles (`SE_CreateWeaponProfile`), inject LocalizedStrings and virtual StringTables (`SE_LoadStringTable`), tint/scale FX (`SE_PlayFxEx`), and load `.ttf`/`.otf` fonts (`SE_LoadFont`). Hook into stock scripts with `ReplaceFunc` or chainable `HookFunc` / `CallOriginal`, drop loose `.gsc`/`.csc` files into `mods/<mod>/`, reload scripts mid-match via `se_reloadscript`, and live-watch `.hlsl`/texture/JSON assets with `se_hotwatch 1`.
- **Native Dear ImGui Mod UI, 7-Tab Dev Inspector & Gamepad Support:** Build interactive menus, shops, crafting stations, perk/skill trees, and radial wheels straight from GSC/CSC (`SE_UI_*`) or C++ plugins (`LmseUiApi`) with automatic cursor handling, XInput/RawInput gamepad navigation, auto-switching KB+M/Xbox/PlayStation glyphs, custom theming, `vid_restart` safety, and zero overhead when hidden. Open `se_devoverlay 1` for a 7-tab live inspector covering Overview, Asset Pools, Entities, GSC Threads, DVAR Explorer, Plugins, and the QPC Flamegraph Profiler.
- **RTT Secondary 3D Cameras, HLSL v2 Samplers, Spotlights & 3D Geometry:** Hide individual vanilla HUD pieces (`ammo`, `crosshair`, `hitmarker`, `compass`, `stance`, `health`, `score`), render hardware-accelerated 2D overlays and flipbook sprites (`SE_OverlaySprite`), run live Render-to-Texture secondary 3D cameras (`SE_CreateCameraRT` for PiP scopes, security monitors, and portals), bind custom LUTs/masks/RTT textures to HLSL samplers `s2..s7` (`SE_SetShaderTexture`) alongside depth (`s1`), draw depth-tested 3D arcs/ribbons/rings/decals/text3D, spawn dynamic omni lights and spotlights with light curves, lerp fog/sun/film tweaks smoothly, swap 2D/3D/animated textures, and apply 3D XModel silhouette outlines (`SE_SetEntityOutline`).
- **4,096 Client-Side Visual Entities, Off-VM Collections, Spatial Queries & Async LZ4:** Spawn up to 4,096 client-side XModel entities (`SE_ClientEntSpawn`) with movement, bone attachment, outlines, and radius triggers at zero `g_entities` cost. Store large tables off-VM (`SE_Map*`/`List*`/`Set*`/`PQueue*`), run O(1) spatial hash radius/nearest/FOV queries, discover map-agnostic Zombies anchors (`SE_GetWorldAnchors`), and offload LZ4-compressed file/JSON/hash work onto a bounded background worker pool (`SE_Async*`).
- **Drop-In 2D/3D Audio & Zero-Allocation DSP v3 Engine:** Play `.wav`, `.ogg` (built-in Ogg Vorbis decoder, works on any Windows PC), `.mp3`, or `.flac` files straight from disk in 2D or 3D world space with real-time biquad LPF/HPF/BPF filters, spatial reverb zones, raycasted wall/water occlusion (`SE_AudioSetOcclusion`), real-time Doppler pitch shift (`SE_AudioSetDoppler`), smooth volume/pitch fades, sample-accurate synchronized multi-stem music crossfading, live RMS/peak metering, and retail audio mixer scaling.
- **Native-Speed Movement v2, Detour NavMesh, Gunplay, AI & Projectiles:** Tune client-predicted movement physics directly inside `BG_Pmove` (air acceleration, friction, sliding, double-jumping, ledge-mantling, wallrunning, grappling hooks, directional dashes, jetpacks, and physics zones), run sidecar Recast/Detour NavMesh pathfinding with dynamic obstacle carving (`SE_Nav*`), attach deterministic recoil spray patterns and custom ballistics, override weapon stats/profiles and camos per player in co-op, hook the complete weapon lifecycle bus (`SE_OnWeaponFirePre`/`BulletImpact`/`ReloadStart`/`ReloadEnd`/`AdsChanged`/`MeleeHit`/`WeaponSwitch`), spawn custom 60+ FPS projectiles (gravity, bounce, homing, pierce, cluster), apply proportional cryo/sprint AI speed scaling (`SE_SetAISpeedScale`), apply ragdoll impulses, configure per-hitloc damage multipliers, and run swept box/sphere/multi-entity traces.
- **Replicated Co-op NetVars, 64 KiB NetBus & Persistent Campaigns:** Replicate delta-compressed global and per-entity state tables automatically across co-op clients (`SE_SetNetVar*`) with late-join snapshot sync, version/mod join handshake (`SE_GetCoopHandshakeStatus`), and `server_mod.dll` parity. Transmit chunked reliable payloads up to 64 KiB (`SE_SendTo*Large`), route per-client overlays/UI/shaders/HUD visibility, and persist JSON or `SE_Storage*` data safely inside `mods/<mod>/userdata/`.
- **Native C/C++ Plugins (`LMSE_API_VERSION = 3` + Simultaneous `v1` & `v2` Shims) & World Snapshot SDK:** Ship standalone 32-bit x86 plugin DLLs built against `sdk/include/lmse/` (15 headers covering scripting, events, render, UI, audio DSP, networking, `LmseDebugApi v3`, client entities, gamepad, native server-frame pause/step + player/actor/clock World Snapshots via `lmse_snapshot.h`, assets, DVARs, and safe memory patching) with automatic SEH crash isolation and full binary compatibility with existing `v1` and `v2` plugins.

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

LinkerMod-SE targets **any retail Steam PC installation of Call of Duty: Black Ops** (including all per-account Steam CEG variants and 4GB Large Address Aware patched executables). Verification checks invariant retail PE headers (`ImageBase = 0x00400000`, `TimeDateStamp = 0x4E601011`, `AddressOfEntryPoint = 0x0056DA57`, `SizeOfImage = 0x04277000`) plus retail engine code/data anchors and per-hook entry bytes, failing closed on modified or unsupported binaries rather than corrupting memory.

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
| [GSC API Reference](docs/GSC_API_REFERENCE.md) | Complete server-side GSC function and method reference (470 functions, 77 methods) |
| [CSC API Reference](docs/CSC_API_REFERENCE.md) | Complete client-side CSC function and method reference (350 functions, 10 methods) and Co-op Network Bus |
| [Asset Limits, Pools & Telemetry](docs/ASSET_LIMITS_AND_POOLS.md) | All 43 XAsset pools, raised ceilings, `lmse.json` pool requests, and live console monitors |
| [Mod Tools & Authoring Guide](docs/LINKER_AND_TOOLS_GUIDE.md) | Using upgraded `linker_pc.dll`, `asset_util.exe`, `gsc_parser.exe`, `asset_viewer.dll`, OAT, and loose-script iteration |
| [Native C/C++ Plugin SDK Guide](docs/PLUGIN_SDK_GUIDE.md) | Building 32-bit x86 `.dll` plugins with `sdk/include/lmse/`, lifecycle hooks, and SEH fault isolation |
| [Migrating from Upstream LinkerMod](docs/MIGRATION_FROM_LINKERMOD.md) | Drop-in upgrade notes, switching stock overrides to `HookFunc`, and migrating custom DLL bridges to plugins |
| [Changelog](CHANGELOG.md) | Full summary of additions, changes, and bug fixes in LinkerMod-SE |

---

## Credits & License

Built on upstream [LinkerMod](https://github.com/Nukem9/LinkerMod) (`72ee05b`) by **Nukem9**, **SE2Dev**, and contributors. Includes public-domain `stb_vorbis` and `stb_truetype` by Sean Barrett, MIT-licensed Dear ImGui v1.91.8 by Omar Cornut, BSD-2-Clause LZ4 by Yann Collet, and zlib-licensed Recast & Detour by Mikko Mononen. See [LICENSE](LICENSE) for full license and third-party notices.
