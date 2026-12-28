# Migrating from Upstream LinkerMod (`72ee05b`) to LinkerMod-SE

LinkerMod-SE is designed as a **100% backwards-compatible drop-in upgrade** over Nukem9 and SE2Dev's LinkerMod (`72ee05b`). Existing mods, custom maps, `mod.ff..mod7.ff`, `usermaps/`, and `frontend_patch.ff` continue to run without modification.

## 1. Supported Client Notice (Retail Steam PC Only)

LinkerMod-SE targets **any retail Steam PC installation of Call of Duty: Black Ops** (including all per-account Steam CEG variants and 4GB Large Address Aware patched executables):
- Verified via invariant PE headers (`ImageBase = 0x00400000`, `TimeDateStamp = 0x4E601011`, `AddressOfEntryPoint = 0x0056DA57`, `SizeOfImage = 0x04277000`) plus retail engine code/data anchors.

**Plutonium and other modified clients are not supported.** LinkerMod-SE requires loading its own `game_mod.dll` into retail Steam `BlackOps.exe`. Modified clients such as Plutonium do not expose a Mod Launcher or allow replacing/modifying `game_mod.dll` (their runtime modifications are embedded directly inside their own launchers).

---

## 2. Drop-In Installation Upgrade

1. **Standard Launcher Mode (Recommended):** Copy `install/bin/*` from `LinkerMod-SE-v2.1.0.zip` into `<Black Ops>\bin\`, replacing upstream `game_mod.dll`, `launcher_ldr.exe`, `linker_pc.dll`, and tool DLLs. Launch using `bin\launcher_ldr.exe game_mod.dll ..\BlackOps.exe` as before.
2. **Optional Direct-Launch Proxy Mode (`winmm.dll`):** To launch directly from Steam or `BlackOps.exe` without `launcher_ldr.exe`, copy `optional_proxy/winmm.dll` next to `BlackOps.exe`. Disable at any time by deleting `winmm.dll`, setting `LINKERMOD_SE_DISABLE=1`, or setting `enabled = 0` under `[Proxy]` in `linkermod-se/linkermod-se.ini`.

---

## 3. Notable Behavioral Improvements for Legacy Mods

- **Zero-Overhead Legacy Fast Path:** All LinkerMod-SE gameplay, rendering, audio, input, and detour hooks stay completely dormant unless a mod explicitly calls an `SE_*` API, supplies an `lmse.json` manifest, or loads a native plugin.
- **No More `zone/Common/mod.ff` Shadowing:** Upstream LinkerMod could silently load a stray `zone/Common/mod.ff` instead of `mods/<fs_game>/mod.ff`. LinkerMod-SE routes mod FastFiles through unique logical zone names (`lmse_mod0..lmse_mod15`), guaranteeing the active mod's own FastFiles load cleanly.
- **Breakable Glass `map_restart` Crash Fixed:** Stock maps with breakable glass (such as `"Five"`) no longer trigger `Illegible server message 202` crashes on `map_restart`.
- **Automatic Weapon Def Reversion:** Any runtime weapon-def patches automatically revert via `BG_RevertPatchedWeaponDefs()` on `DB_LoadXAssets` and map shutdown.
- **64 MiB Compiler Debug Arena & 23 Expanded XAsset Pools:** Large custom maps and heavy weapon packs benefit automatically without needing custom EXE hacks.

---

## 4. Upgrading Stock `.gsc` Overrides to `ReplaceFunc` / `HookFunc`

In upstream LinkerMod, modifying stock behavior required copying and overwriting entire stock files like `maps/_zombiemode.gsc`, making two mods incompatible with each other.

In LinkerMod-SE, leave stock scripts untouched and place a small autoloaded script in `mods/<my_mod>/scripts/zm/my_mod.gsc` declared in `lmse.json`:

```gsc
init()
{
    // Chainable hook: multiple mods can hook the same function safely
    level.h_score = HookFunc(maps\_zombiemode_score::add_to_player_score, ::my_score_hook);
}

my_score_hook(points)
{
    // Double all earned points while keeping stock behavior intact
    return self CallOriginal(level.h_score, points * 2);
}
```

---

## 5. Migrating Custom-DLL Native Mods (e.g., ZMSaver-Style Bridges)

Some advanced BO1 projects (such as ZMSaver) historically forked `game_mod.dll` directly and overloaded existing builtins like `SetDvar("zms_bind_...", ::callback)` to pass `VAR_FUNCTION` pointers into C++. Because stock `SetDvar` cannot cast a `VAR_FUNCTION` to a string, running such a mod's `mod.ff` without its custom `game_mod.dll` produces `cannot cast function to string` (identical behavior on both upstream LinkerMod and LinkerMod-SE).

With LinkerMod-SE's **Native C/C++ Plugin SDK (`LMSE_API_VERSION = 3`, with simultaneous binary compatibility shims for `LMSE_API_VERSION = 1` and `2` plugins)**, native mods no longer need to fork or replace `game_mod.dll`:
- Compile your native logic as a standalone 32-bit x86 plugin DLL against `sdk/include/lmse/lmse_api.h`.
- Register first-class GSC/CSC builtins via `api->script->RegisterServerFunction` and typed callbacks via `api->events`, `api->render`, `api->ui`, `api->audio`, `api->net`, `api->debug`, `api->clientEnts`, `api->gamepad`, or `api->snapshot`.
- Ship your DLL inside `mods/<your_mod>/plugins/` (or global `linkermod-se/plugins/`) so players can combine multiple native extensions cleanly on top of one shared LinkerMod-SE installation. Existing v1.0.x and v2.0.0 plugins continue working unchanged alongside v3 plugins.
