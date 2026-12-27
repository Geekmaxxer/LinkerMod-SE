# LinkerMod-SE Mod Tools & Authoring Guide

LinkerMod-SE modernizes the Call of Duty: Black Ops Mod Tools pipeline (`linker_pc.dll`, `asset_util.exe`, `gsc_parser.exe`, `asset_viewer.dll`, `radiant_mod.dll`, `cod2map.dll`, `cod2rad.dll`) and makes day-to-day custom map and mod iteration faster and easier to debug.

---

## 1. Upgraded `linker_pc.dll` (FastFile Linker Diagnostics & Parity)

Place `bin/linker_pc.dll` and `bin/launcher_ldr.exe` in your BO1 Mod Tools `bin/` directory and invoke `linker_pc.exe` through `launcher_ldr.exe`:

```powershell
launcher_ldr.exe linker_pc.dll linker_pc.exe -nopause -verbose -language english -moddir my_mod mod
```

### Improvements Over Upstream LinkerMod
- **Pinned Retail Verification:** Checks `linker_pc.exe` integrity and instruction bytes before installing hooks, failing closed on unsupported binaries.
- **Active CSV & Recent Asset Context:** Tracks the active zone `.csv` and the last 8 opened asset files. If `linker_pc` hits a fatal error or crash, it writes a stack trace and minidump to `logs/crashes/linker_pc_crash_*.{txt,dmp}` showing the exact CSV, recent files, and linked asset count.
- **Deduplicated Missing-Asset Summaries:** Collapses repetitive missing-asset error spam into a clean summary at exit:
  ```text
  [LinkerMod-SE] Link summary: linked_assets=1102/65536 unique_errors=0 duplicate_suppressed=0 active_csv='../zone_source/my_mod.csv'
  ```
- **Asset Table Parity:** Matches `linker_pc.exe`'s 65,536-slot unified asset table with `BlackOps.exe`'s expanded `g_assetEntryPool` (`65,533` usable entries), letting large FastFiles (such as 1,000+ rawfiles) link and load cleanly.

---

## 2. Fast Loose-Script Iteration (Zero Re-Link Loop)

When iterating on gameplay scripts, HUD overlays, HLSL shaders, textures, or audio, you do not need to rebuild `mod.ff` on every edit:

1. Create `mods/my_mod/lmse.json` and list your scripts under `"autoload_scripts"` (or place them under `mods/my_mod/scripts/zm/`, `scripts/sp/`, or `clientscripts/`).
2. Put loose runtime media (`.png`, `.jpg`, `.dds`, `.hlsl`, `.wav`, `.ogg`, `.mp3`, `.flac`) inside `mods/my_mod/` (e.g., `assets/`, `shaders/`, `audio/`).
3. Launch with `+set fs_game mods/my_mod`.
4. Edit your `.gsc`, `.csc`, `.hlsl`, `.png`, or audio files on disk and run `se_reloadscript <script_path>` mid-match to recompile and rebind functions live (with automatic compile-error rollback), or run `map_restart` for full-map script resets.

---

## 3. OpenAssetTools (OAT) Interoperability

If you build FastFiles with **OpenAssetTools (OAT)** instead of (or alongside) legacy `linker_pc.exe`:
- LinkerMod-SE loads up to **16 mod FastFiles** (`mod.ff` through `mod15.ff`) via logical zone names (`lmse_mod0..lmse_mod15`), preventing `zone/Common/mod.ff` from ever shadowing your mod.
- Combine OAT-compiled FastFiles, external `.iwd` archives, and `mods/<mod>/lmse.json` `"pool_requests"` so large asset packs automatically receive the pool headroom they need before zones load.

---

## 4. Command-Line & Map-Making Utilities

- **`bin/asset_util.exe`:** FastFile and IWD inspection/extraction CLI (`asset_util help`, `asset_util extract-ff`, `asset_util ents`, `asset_util search`, `asset_util bsp_info`).
- **`bin/gsc_parser.exe`:** Native GSC lexer and symbol/AST parser CLI (`gsc_parser help`, `gsc_parser symbols <file.gsc>`, `gsc_parser tree <file.gsc>`, `gsc_parser watch`).
- **`bin/asset_viewer.dll`:** Launches with `launcher_ldr.exe asset_viewer.dll AssetViewer.exe`.
- **Map & Server Tool DLLs:** `radiant_mod.dll`, `cod2map.dll` (including the `ConvertBSP_Post` heap buffer leak fix), `cod2rad.dll`, `path_mod.dll`, and `server_mod.dll` are modernized to MSVC C++20 (`Win32`) and ship alongside the runtime tools.

> **Optional SDK Package (`LinkerMod-SE-SDK`):** Download the `LinkerMod-SE-SDK` archive from GitHub Releases for all 12 C/C++ plugin headers (`sdk/include/lmse/`), the standalone CMake/Visual Studio plugin template, starter mod examples, the Python GSC/CSC static preflight linter (`lmse_gsc_audit.py` for checking the 96-local-variable limit and cross-file contracts), and the automated mod test runner (`lmse_test.py` with live diagnostics, contract validation, and render-artifact checks).
