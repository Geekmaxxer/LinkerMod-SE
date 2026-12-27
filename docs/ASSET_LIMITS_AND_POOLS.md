# LinkerMod-SE Asset Limits, Pool Expansions & Telemetry

Every XAsset pool expansion in LinkerMod-SE is audited against retail Steam `BlackOps.exe` (`197e442b...`) and validated at runtime before any patch is applied. Pools bounded by fixed engine arrays or netcode bit widths stay clamped to their safe limits so maps remain stable.

## 1. Key Engine Ceilings Raised by Default

| Subsystem | Stock BO1 | LinkerMod-SE Default | Configurable Range / Notes |
| --- | ---: | ---: | --- |
| Script Compiler Debug Arena | 23 MiB | **64 MiB** | `32..128 MiB` via `linkermod-se.ini` `[Compiler] arena_mb` or `+set se_compiler_arena_mb` |
| `g_assetEntryPool` | 32,767 | **65,533** | Relocated across all 32 audited xrefs; matches 16-bit unsigned hash buckets |
| `linker_pc.exe` Asset Table | 65,536 | **65,536** | Unified 65,536-slot table matching `BlackOps.exe` `g_assetEntryPool` |
| Logical Mod FastFiles | `mod..mod7` (8) | **`mod..mod15` (16)** | Routed through logical zone names (`lmse_mod0..lmse_mod15`), eliminating `zone/Common/mod.ff` shadowing |
| `PMem` Headroom | 600 MiB | 600 MiB | Live monitoring via `se_memstats` |

---

## 2. Complete 43-Pool Capacity Reference

23 safe pools are expanded by default; pools bound by fixed bit widths or engine arrays are clamped strictly to their audited ceilings:

| ID | Pool Name | Stock | SE Default | Safe Max | Notes / Engine Ceiling |
| ---: | --- | ---: | ---: | ---: | --- |
| 0 | `xmodelpieces` | 64 | 256 | 1,024 | Safe |
| 1 | `physpreset` | 64 | 256 | 1,024 | Safe |
| 2 | `physconstraints` | 64 | 256 | 1,024 | Safe |
| 3 | `destructibledef` | 64 | 256 | 1,024 | Safe |
| 4 | `xanim` | 6,000 | **8,192** | 16,384 | Pointer-addressed `XAnimParts` |
| 5 | `xmodel` | 1,000 | **4,096** | 4,096 | `STREAM_MAX_MODELS = 4096` |
| 6 | `material` | 2,800 | **4,096** | **4,096** | Hard 12-bit `GfxDrawSurf` & `rgp.sortedMaterials[4096]` limit; fixes upstream +4 vs +8 header offset |
| 7 | `techset` | 2,048 | **4,096** | 8,192 | Safe |
| 8 | `image` | 3,200 | **8,192** | 8,192 | `STREAM_MAX_IMAGES = 8192` |
| 9 | `sound` | 32 | 128 | 512 | Safe |
| 10 | `sound_patch` | 16 | 64 | 256 | Safe |
| 11..17 | World / BSP singletons & `map_ents` | 1 / 2 | Unchanged | Unchanged | Never reallocated |
| 18 | `lightdef` | 32 | 128 | 512 | Safe |
| 19 | `ui_map` | 0 | 0 | 0 | Unused zero-sized retail pool |
| 20 | `font` | 16 | 16 | **16** | Hard cap in `R_RegisterFont` (`dword_3B35040[16]`) |
| 21 | `menufile` | 164 | **512** | 1,024 | Safe |
| 22 | `menu` | 850 | **2,048** | 4,096 | +8 header offset verified |
| 23 | `localize` | 10,240 | **16,384** | 32,768 | Safe |
| 24 | `weapon` | 128 | **254** | **254** | Hard 8-bit `playerState_s::weapon` index ceiling (`<= 254`) |
| 25..26 | `weapondef`, `weaponvariant` | 0 | 0 | 0 | Unused zero-sized retail pools |
| 27 | `snddriverglobals` | 1 | 1 | 1 | Singleton |
| 28 | `fx` | 500 | **1,024** | 2,048 | Per-map `CS_EFFECTS` configstrings remain bounded separately |
| 29 | `impactfx` | 4 | 32 | 128 | Safe |
| 30..35 | `aitype`, `mptype`, `mpbody`, `mphead`, `character`, `xmodelalias` | 0 | 0 | 0 | Linker-only / unused retail pools |
| 36 | `rawfile` | 1,024 | **4,096** | 8,192 | Safe |
| 37 | `stringtable` | 80 | **256** | 1,024 | Safe |
| 38 | `packindex` | 16 | 64 | 256 | Safe |
| 39 | `xGlobals` | 1 | 1 | 1 | Singleton |
| 40 | `ddl` | 24 | **128** | 512 | 28-byte entry stride verified in `DB_InitPoolHeader[40]` |
| 41 | `glasses` | 1 | 1 | 1 | Singleton |
| 42 | `emblemset` | 4 | 16 | 64 | Safe |

### Fixed Retail Non-Pool Ceilings (Documented for Modders)
- **Active Entities (`G_Spawn`):** `1,024` (`gentity_s` array `g_entities`, stride `0x34C`)
- **Configstrings:** `3,112` (`sv.configstrings`)
- **Script Local Variable Stack:** `96` locals per GSC/CSC function (`LOCAL_VAR_STACK_SIZE`)
- **Co-op Client Slots (`com_maxclients`):** `4` in retail SP Zombies (`g_clients` / `svs.clients` / snapshot masks are statically dimensioned for 4 players; LinkerMod-SE keeps the retail 4-player ceiling intact and adds chunked 64 KiB reliable messaging across BO1's 512-byte reliable command cap)

---

## 3. Requesting Custom Pool Capacities

### Per-Mod via `mods/<mod>/lmse.json` (Recommended)
```json
{
  "name": "large_custom_map",
  "min_lmse_version": "1.0.0",
  "pool_requests": {
    "rawfile": 5000,
    "stringtable": 300,
    "xanim": 12000
  }
}
```
Requests are automatically clamped to `[stock, safe_max]` and applied before the first FastFile loads.

### Global via `linkermod-se/linkermod-se.ini`
```ini
[Compiler]
arena_mb = 64

[Pools]
rawfile = 4096
stringtable = 256
fx = 1024
```

---

## 4. Live Telemetry Console Commands

| Command | Output |
| --- | --- |
| `se_poolstats [poolName]` | Active used / capacity / stock / percentage across all 43 pools + `g_assetEntryPool` peak |
| `se_entstats` | Active `G_Spawn` entity count vs `1024` limit, grouped by `classname` and `targetname` |
| `se_stringstats` | Server/client `SL` string table usage and `sv.configstrings` count vs `3112` |
| `se_memstats` | `PMem` low/high/total usage, compiler debug arena size, and server/client VM variable & thread counts |
| `se_dumpthreads` | Active GSC/CSC VM fibers with exact 1-based `file:line:col` provenance |
| `se_plugins` | Loaded native plugins with version, API level, scope, SHA-256, and fault status |
| `se_reloadscript <path>` | Live-recompiles a loose `.gsc` or `.csc` file mid-match with automatic detour rebinding and syntax-error rollback |
| `se_devoverlay [0\|1]` | Toggleable 6-tab ImGui developer inspector (`Overview`, `Asset Pools`, `Entities`, `GSC Threads`, `DVAR Explorer`, `Plugins`; 0% overhead when closed) |
