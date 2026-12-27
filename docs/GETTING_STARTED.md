# Getting Started with LinkerMod-SE

This guide walks you through installing **LinkerMod-SE**, configuring it, creating your first mod or custom map script with `lmse.json`, and using its core features in practical day-to-day workflows.

---

## 1. Installing & Launching

**Requirement:** Retail Steam PC **Call of Duty: Black Ops** (`BlackOps.exe` SHA-256 `197e442b0505338399676cc6b38e14be031a4692867da6e00cda07c47f3e2f43`). Modified clients such as Plutonium are not supported.

1. Extract the contents of `install/` from the release archive directly into your **Call of Duty: Black Ops** root folder (`bin/` and `linkermod-se/`).
2. Choose how you want to launch:
   - **Standard Launcher (Recommended):** Run:
     ```bat
     bin\launcher_ldr.exe game_mod.dll ..\BlackOps.exe
     ```
     You can pass any standard launch arguments afterward, such as `+set fs_game mods/my_mod`.
   - **Direct Steam Launch (Optional Proxy):** Copy `optional_proxy\winmm.dll` next to `BlackOps.exe`. Steam or desktop shortcuts will automatically load `bin\game_mod.dll`. To disable temporarily without deleting the file, set the environment variable `LINKERMOD_SE_DISABLE=1` or set `enabled = 0` under `[Proxy]` in `linkermod-se\linkermod-se.ini`.

---

## 2. Optional Global Config (`linkermod-se/linkermod-se.ini`)

LinkerMod-SE works out of the box with zero configuration. If you want to customize global defaults, create `linkermod-se\linkermod-se.ini`:

```ini
[General]
log_level = info

[Compiler]
; Script compiler debug arena size in MiB (32..128, default 64, stock was 23)
arena_mb = 64

[Pools]
; Optional global overrides (clamped automatically to safe retail bounds)
rawfile = 4096
fx = 1024
xanim = 8192
localize = 16384
stringtable = 256

[Proxy]
; Set to 0 to bypass optional winmm.dll auto-loading
enabled = 1
```

---

## 3. Setting Up a Mod with `lmse.json`

Instead of telling players to edit `.ini` files or overwriting stock scripts like `maps/_zombiemode.gsc`, place an `lmse.json` manifest at the root of your mod folder (`mods/my_mod/lmse.json`):

```json
{
  "name": "my_mod",
  "version": "1.0.0",
  "min_lmse_version": "1.0.0",
  "pool_requests": {
    "rawfile": 4096,
    "fx": 1024,
    "xanim": 10000
  },
  "autoload_scripts": [
    "scripts/zm/my_mod_main.gsc",
    "clientscripts/my_mod_client.csc"
  ],
  "plugins": [
    "plugins/my_native_plugin.dll"
  ]
}
```

### How Autoloading Works
- Loose scripts placed in `mods/<mod>/scripts/zm/*.gsc`, `mods/<mod>/scripts/sp/*.gsc`, or `mods/<mod>/clientscripts/*.csc` (plus anything listed in `autoload_scripts`) compile automatically alongside your map.
- Every autoloaded script's **`init()`** runs **before** the map's `main()` (the right place to call `HookFunc`, `ReplaceFunc`, and `SE_On*` listeners).
- Every autoloaded script's **`main()`** runs **after** the map's `main()` (ideal for spawning gameplay threads).
- **Zero cleanup boilerplate:** Detours, event listeners, custom perks, weapon overrides, overlays, shaders, input overrides, and external audio voices automatically reset when a map restarts, changes, or disconnects.

---

## 4. Practical Modding & Mapping Recipes

### Hook a Stock Function Without Overwriting Stock Files
```gsc
// mods/my_mod/scripts/zm/score_hook.gsc
init()
{
    level.h_score = HookFunc(maps\_zombiemode_score::add_to_player_score, ::on_add_score);
}

on_add_score(points)
{
    // Multiply earned points while keeping all stock logic and other hooks intact
    return self CallOriginal(level.h_score, int(points * 1.5));
}
```

### Save Persistent Data Across Maps & Game Restarts
All writes are safely sandboxed inside `mods/<active_mod>/userdata/`:
```gsc
save_player_progress(player)
{
    SE_StorageSet("campaign", "points", player.score);
    SE_StorageSet("campaign", "weapon", player GetCurrentWeapon());
    SE_StorageFlush("campaign");
}

load_player_progress(player)
{
    savedPoints = SE_StorageGet("campaign", "points", 500);
    savedWeapon = SE_StorageGet("campaign", "weapon", "");
    // Apply on spawn in the next map or next session
}
```

### Draw World-Space Overlays & Custom HUD Elements
No HUD-element or configstring limit exhaustion:
```gsc
// Hide individual vanilla HUD elements if you are building a replacement HUD
SE_SetStockHudHidden("ammo", 1);

// Draw a custom 2D bar and label (normalized 0..1 screen coordinates)
SE_OverlayRect("boss_bg", 0.30, 0.04, 0.40, 0.04, (0.05, 0.05, 0.08), 0.85, 1);
SE_OverlayBar("boss_hp", 0.31, 0.05, 0.38, 0.02, 0.65, (0.9, 0.2, 0.2), (0.15, 0.15, 0.15), 0.95, 2);
SE_OverlayText("boss_name", "Arena Boss", 0.50, 0.015, 1.1, (1.0, 0.9, 0.3), 1.0, "center", 3);

// Project a 3D world position onto screen space
pos = SE_WorldToScreen(target.origin + (0, 0, 72));
if (isdefined(pos) && pos[2] == 1)
{
    SE_OverlayText("marker", "TARGET", pos[0], pos[1], 0.9, (1, 1, 1), 1.0, "center", 4);
}
```

### Play Custom 2D Music or 3D Positional Audio Straight from Disk
Drop `.wav`, `.ogg`, `.mp3`, or `.flac` files into `mods/my_mod/audio/`:
```gsc
// 2D looping track (volume 0.6, loop = 1, pitch = 1.0)
musicHandle = SE_AudioPlayFile("audio/boss_theme.ogg", 0.6, 1, 1.0);

// 3D positional sound effect at a machine or enemy location
sfxHandle = SE_AudioPlay3D("audio/jingle.wav", machine.origin, 0.85, 64, 700, 0, 1.0);
```

### Swap 2D/3D Textures & Apply a Custom HLSL Post-Process Shader
```gsc
// Swap a loaded GfxImage at runtime (restores automatically on unload / map end)
SE_LoadImage("t5_weapon_spas_c", "textures/custom_camo.png");

// Apply a custom DirectX 9 ps_3_0 pixel shader from mods/my_mod/shaders/
if (SE_LoadPostShader("visor", "shaders/visor_tint.hlsl"))
{
    SE_SetShaderParam("visor", 1, 0.1, 0.4, 0.2, 0.35);
    SE_SetShaderEnabled("visor", 1);
}
```

### Customize Movement Physics & Co-op-Safe Per-Player Weapon Upgrades
```gsc
// Client-predicted movement tuning (runs smoothly on client prediction & server)
SE_SetMovePhysics("airAccel", 80.0);
SE_SetMovePhysics("crouchSlide", 1);
SE_SetMovePhysics("dynamicMantle", 1);

// Upgrade a weapon for ONE player without affecting other players holding the same base gun
player SE_SetPlayerWeaponMod("m1911_zm", "damageScale", 2.0);
player SE_SetPlayerWeaponMod("m1911_zm", "reloadScale", 0.65);
player SE_SetWeaponCamo("m1911_zm", "textures/upgraded_camo.png");
```

### Sync Custom Features & Large Payloads Across Co-op Players (Server <-> Client)
```gsc
// Server (.gsc): send small or chunked reliable payloads (up to 64 KiB) to a client
SE_SendToClient(player, "ui_update", "wave=5|armor=100");
SE_SendToClientLarge(player, "inventory_sync", bigJsonPayload);

// Or route per-client overlays, shaders, and UI windows directly to one player
player SE_OverlayText("status", "Shield Ready", 0.04, 0.04, 1.0, (0.3, 0.9, 1.0), 1.0, "left", 1);
```
```gsc
// Client (.csc): listen and update client-side overlays, shaders, or audio
init()
{
    SE_OnServerMessage(::on_ui_update, "ui_update");
}

on_ui_update(channel, payload)
{
    SE_OverlayText("status", payload, 0.04, 0.04, 1.0, (1, 1, 1), 1.0, "left", 1);
}
```

### Build Native Dear ImGui Mod Menus & Radial Wheels (`SE_UI_*`)
```gsc
open_shop_menu()
{
    SE_UI_CreateWindow("shop", "Armory Bench", 120, 100, 420, 320);
    SE_UI_AddText("shop", "hdr", "Upgrade Your Loadout");
    SE_UI_AddButton("shop", "buy_armor", "Buy Armor Plate (500 pts)");
    SE_UI_AddSlider("shop", "fov_slider", "Camera FOV", 65.0, 120.0, 90.0);
    SE_UI_OnEvent("shop", ::on_shop_event);
    SE_UI_SetVisible("shop", 1);
}

on_shop_event(winId, widgetId, eventType, val)
{
    if (widgetId == "buy_armor" && eventType == "click")
    {
        // Grant armor cleanly without touching .menu files
    }
}
```

### Hot-Reload Loose Scripts Mid-Match (`se_reloadscript`)
Edit any loose `.gsc` or `.csc` file in `mods/my_mod/` while playing, then run in the console:
```text
se_reloadscript scripts/zm/my_mod_main.gsc
```
LinkerMod-SE recompiles the file live and updates function pointers (and any `HookFunc` chains) immediately without restarting the map. If your edit has a syntax error, it prints the exact `file:line:col` error and keeps the previous working version running.

---

## 5. Debugging & Troubleshooting

- **Logs:** Runtime startup, manifest loading, pool sizes, plugin status, and warnings are written to `logs/linkermod-se.log`.
- **Crash Reports:** If the game or `linker_pc` hits an unhandled exception, check `logs/crashes/` for both a `.dmp` minidump and a readable `.txt` trace (including active `file:line:col` GSC call stacks when available).
- **Live Console Monitors:**
  - `se_poolstats [name]` - check usage across all 43 asset pools and `g_assetEntryPool`.
  - `se_entstats` - inspect active entities against the `1,024` `G_Spawn` limit, grouped by classname/targetname.
  - `se_stringstats` - check script string table and configstring headroom.
  - `se_memstats` - check PMem, compiler arena size, and VM variable/thread counts.
  - `se_reloadscript <path>` - live-recompile a loose `.gsc` or `.csc` file mid-match without restarting.
  - `se_dumpthreads` - dump active GSC/CSC threads with exact `file:line:col` locations.
  - `se_plugins` - list all loaded native C/C++ plugins and any SEH fault status.
  - `se_devoverlay 1` - toggle the 6-tab ImGui developer inspector (`Overview`, `Asset Pools`, `Entities`, `GSC Threads`, `DVAR Explorer`, `Plugins`).

---

## Next Steps

- [GSC API Reference](GSC_API_REFERENCE.md) & [CSC API Reference](CSC_API_REFERENCE.md) for every builtin signature.
- [Asset Limits & Pools](ASSET_LIMITS_AND_POOLS.md) for exact pool capacities and safe ceilings.
- [Mod Tools & Authoring Guide](LINKER_AND_TOOLS_GUIDE.md) for `linker_pc.dll`, OAT, and fast loose-script iteration.
- [Native C/C++ Plugin SDK Guide](PLUGIN_SDK_GUIDE.md) if you want to build standalone C++ plugin DLLs.
- [Migrating from Upstream LinkerMod](MIGRATION_FROM_LINKERMOD.md) if you are upgrading an existing BO1 mod or map.
