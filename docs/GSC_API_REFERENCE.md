# LinkerMod-SE GSC API Reference

LinkerMod-SE exposes **470 server GSC functions** and **77 server entity/player/actor/HUD methods** without modifying stock BO1 `.gsc` scripts. All behavior-altering hooks remain dormant on vanilla and legacy mods until opted in.

## 1. Mod Manifest (`mods/<active_mod>/lmse.json`) & Loose Script Autoload

Place an optional `lmse.json` at your mod root to declare minimum LinkerMod-SE version, asset pool requests, autoloaded scripts, and mod-scoped native C/C++ plugins:

```json
{
  "name": "my_overhaul",
  "version": "1.0.0",
  "min_lmse_version": "1.0.0",
  "pool_requests": {
    "rawfile": 4096,
    "stringtable": 256
  },
  "autoload_scripts": [
    "scripts/zm/my_mod_init.gsc",
    "clientscripts/my_mod_hud.csc"
  ],
  "plugins": [
    "plugins/my_native_plugin.dll"
  ]
}
```

- Loose server scripts in `mods/<mod>/scripts/zm/*.gsc` and `mods/<mod>/scripts/sp/*.gsc` (as well as entries in `autoload_scripts`) compile automatically before `Scr_PostCompileScripts`.
- Autoload lifecycle: every autoloaded script's `init()` runs **before** the map's `main()` (ideal for `ReplaceFunc`, `HookFunc`, and event registration), and its `main()` runs **after** the map's `main()`.
- All detours, event listeners, custom perks, weapon mods, overlays, shaders, input overrides, and audio streams reset automatically on `map_restart`, map change, and disconnect.

---

## 2. Introspection, VM Provenance & Function Detours

### Functions
- `SE_GetVersion()` -> int packed version (`major * 10000 + minor * 100 + patch`, e.g. `20100` for `2.1.0`)
- `SE_GetVersionString()` -> string (e.g. `"2.1.0"`)
- `SE_HasFeature(featureName)` -> bool (`1` if supported, e.g. `"native_plugins"`, `"script_extender"`, `"coop_netbus"`)
- `SE_HasPlugin(pluginName)` -> bool (`1` if a native plugin with that name is currently loaded)
- `BuiltinFunctionExists(name)` -> bool
- `BuiltinMethodExists(name)` -> bool
- `SE_ListBuiltins([filter])` -> array of registered LinkerMod-SE builtin names
- `ReplaceFunc(targetFn, replacementFn)` -> bool (replaces all VM calls to `targetFn` with `replacementFn`)
- `HookFunc(targetFn, hookFn)` -> int handle (`> 0` on success; supports chaining multiple hooks on the same target)
- `CallOriginal(handle, [args...])` -> calls the previous function/hook in the chain (also available as a method: `self CallOriginal(handle, [args...])`)
- `UnhookFunc(handle)` -> bool (removes a specific hook handle)
- `SE_BypassNextDetour()` -> bypasses detour dispatch for the immediately following call
- `SE_PrintStackTrace()` -> returns/prints exact 1-based `file:line:col` active call stack via the compiler provenance arena
- `SE_DumpActiveThreads([maxThreads])` -> dumps active VM threads with exact `file:line:col` provenance
- `SE_GetVMStats()` -> struct/array with VM variable counts, thread counts, and arena utilization

### Methods
- `self CallOriginal(handle, [args...])` -> invokes original method with `self` preserved
- `ent SE_GetEntNum()` -> int entity number (`0..1023`)

```gsc
init()
{
    level.h_bonus = HookFunc(::compute_bonus, ::compute_bonus_hook);
}

compute_bonus(x) { return x * 2; }
compute_bonus_hook(x) { return CallOriginal(level.h_bonus, x) + 50; }
```

---

## 3. Event Bus, Mutable Pre-Damage & Co-op Network Bus

All `SE_On*` registrations return an integer listener handle that can be removed early via `SE_RemoveListener(handle)` and is automatically cleaned up on map shutdown.

- `SE_OnClientCommand(callback, [commandFilter])` -> `callback(player, cmd, args)`
- `SE_OnChat(callback)` -> `callback(player, text, mode)` (return `0` / `false` to cancel broadcast)
- `SE_OnDvarChanged(callback, [dvarFilter])` -> `callback(name, newValue, oldValue)`
- `SE_OnMapShutdown(callback)` -> `callback()`
- `SE_OnPreMapRestart(callback)` -> `callback()`
- `SE_OnPerkChange(callback)` -> `callback(player, perkName, granted)`
- `SE_OnActorSpawn(callback)` -> `callback(actor, spawner)`
- `SE_OnWeaponFire(callback)` -> `callback(player, weaponName)`
- `SE_OnPlayerDamagePre(callback)` -> `callback(victim, attacker, damage, meansOfDeath, weapon)` (return modified int damage, or `0` to cancel damage before HP deduction)
- `SE_OnActorDamagePre(callback)` -> `callback(actor, attacker, damage, meansOfDeath, weapon)` (return modified int damage, or `0` to cancel damage)
- `SE_OnMantleStart(callback)` -> `callback(player, startOrigin, endOrigin)`
- `SE_OnMantleEnd(callback)` -> `callback(player, endOrigin)`
- `SE_OnClientMessage(callback, [channelFilter])` -> `callback(player, channel, payload)` (receives messages sent from CSC via `SE_SendToServer`)
- `SE_SendToClient(player, channel, payload)` -> bool (reliable lossless `~`-escaped server-to-client message; max 440 bytes per message)
- `SE_BroadcastToClients(channel, payload)` -> int count sent
- `SE_RemoveListener(handle)` -> bool

---

## 4. Sandboxed File I/O, JSON, Off-VM Documents & Cross-Map Storage

All writes are strictly sandboxed inside `mods/<active_mod>/userdata/`. Path traversal (`..`), drive letters, UNC paths, symlinks/reparse points, and executable extensions (`.exe`, `.dll`, `.bat`, `.cmd`, `.ps1`, `.vbs`, `.scr`) are rejected. Up to 64 concurrent file handles are supported, with atomic temp-file + rename writes.

### File I/O
- `SE_FileOpen(relPath, mode)` -> int handle (`> 0`), modes `"r"`, `"w"`, `"a"`
- `SE_FileClose(handle)` -> bool
- `SE_FileReadLine(handle)` -> string or `undefined` at EOF
- `SE_FileReadAll(relPath)` -> string or `undefined`
- `SE_FileWrite(handle, text)` -> bool
- `SE_FileWriteLine(handle, line)` -> bool
- `SE_FileExists(relPath)` -> bool
- `SE_FileSize(relPath)` -> int bytes (`-1` if missing)
- `SE_FileDelete(relPath)` -> bool
- `SE_MakeDir(relPath)` -> bool
- `SE_ListFiles(relDir, [extFilter])` -> array of filenames

### JSON & Off-VM Document Store (`SE_Doc*`)
- `JSON_Parse(jsonText)` -> GSC array/struct/primitive
- `JSON_Stringify(value, [prettyBool])` -> string
- `JSON_LoadFile(relPath)` -> parsed GSC value
- `JSON_SaveFile(relPath, value, [prettyBool])` -> bool
- `SE_DocCreate()` -> int doc handle (stored off-VM to save GSC variable slots)
- `SE_DocDestroy(doc)` -> bool
- `SE_DocParse(jsonText)` -> int doc handle
- `SE_DocStringify(doc, [prettyBool])` -> string
- `SE_DocLoadFile(relPath)` -> int doc handle
- `SE_DocSaveFile(doc, relPath, [prettyBool])` -> bool
- `SE_DocSet(doc, dotPath, value)` -> bool
- `SE_DocGet(doc, dotPath, [defaultVal])` -> value
- `SE_DocHas(doc, dotPath)` -> bool
- `SE_DocDelete(doc, dotPath)` -> bool
- `SE_DocKeys(doc, [dotPath])` -> array of keys
- `SE_DocSize(doc, [dotPath])` -> int count

### Persistent Cross-Map Storage (`SE_Storage*`)
Persists across `map_restart`, `ChangeLevel`/`devmap`, and cold game restarts under `mods/<mod>/userdata/storage/<namespace>.json`:
- `SE_StorageSet(namespace, key, value)` -> bool
- `SE_StorageGet(namespace, key, [defaultVal])` -> value
- `SE_StorageHas(namespace, key)` -> bool
- `SE_StorageDelete(namespace, key)` -> bool
- `SE_StorageKeys(namespace)` -> array of keys
- `SE_StorageClear(namespace)` -> bool
- `SE_StorageFlush(namespace)` -> bool (forces immediate atomic write to disk)

---

## 5. Strings, Regex, Crypto, Bitwise, Math, Time & Seeded PRNG

- **Strings:** `StrSplit(s, delim)`, `StrJoin(arr, delim)`, `StrTrim(s)`, `StrReplace(s, find, repl)`, `StrStartsWith(s, prefix)`, `StrEndsWith(s, suffix)`, `StrContains(s, sub)`, `StrIndexOf(s, sub)`, `StrToUpper(s)`, `StrToLower(s)`
- **Regex:** `RegexMatch(s, pattern)`, `RegexReplace(s, pattern, repl)`
- **Encoding & Hashing:** `Base64Encode(s)`, `Base64Decode(s)`, `CRC32(s)`, `SHA256(s)`
- **Bitwise & Float Bits:** `BitAnd(a, b)`, `BitOr(a, b)`, `BitXor(a, b)`, `BitNot(a)`, `BitShl(a, n)`, `BitShr(a, n)`, `FloatToBits(f)`, `BitsToFloat(bits)`
- **Math:** `Clamp(v, lo, hi)`, `Lerp(a, b, t)`, `SmoothStep(edge0, edge1, x)`, `Pow(x, y)`, `Log(x)`, `Log10(x)`, `Atan2(y, x)`, `IsNaN(v)`, `IsFinite(v)`
- **Time:** `SE_GetUnixTime()`, `SE_GetLocalTimeString([fmt])`, `SE_GetHighResTimeMs()`
- **Seeded Xoshiro256** PRNG:** `SE_RngCreate(seed)`, `SE_RngDestroy(handle)`, `SE_RngInt(handle, min, max)`, `SE_RngFloat(handle, [min, max])`

---

## 6. Runtime DVARs & Console Commands

- `SE_RegisterDvarBool(name, defaultVal, [flags])` -> bool (`flags`: `"external"`, `"archive"`, `"cheat"`, `"none"`)
- `SE_RegisterDvarInt(name, defaultVal, minVal, maxVal, [flags])` -> bool
- `SE_RegisterDvarFloat(name, defaultVal, minVal, maxVal, [flags])` -> bool
- `SE_RegisterDvarString(name, defaultVal, [flags])` -> bool
- `SE_RegisterCommand(cmdName, callback)` -> bool (`callback(cmdName, rawArgs, argc)`, up to 64 custom commands)
- `DvarExists(name)` -> bool
- `DvarReset(name)` -> bool
- `DvarGetType(name)` -> string (`"bool"`, `"int"`, `"float"`, `"string"`, `"vec2"`, `"vec3"`, `"vec4"`, `"color"`, `"enum"`, `"none"`)
- `GetClientDvar(player, key)` / `player GetClientDvar(key)` -> string from client userinfo

---

## 7. D3D9 Textures, HLSL Shaders, Screenshots, Overlays, 3D World Draw & Stock HUD

All runtime media reads (`SE_LoadImage`, `SE_LoadPostShader`, `SE_OverlayImage`) are confined to `mods/<active_mod>/`.

### Dynamic 2D & 3D `GfxImage` Texture Swapping
- `SE_FindLoadedImage(prefixOrName)` -> string loaded `GfxImage` name
- `SE_LoadImage(gfxImageName, relImagePath)` -> bool (PNG/JPG/DDS; device-reset safe; restores automatically on `Image_Release` and map unload)
- `SE_UnloadImage(gfxImageName)` -> bool
- `SE_UnloadAllImages()` -> int restored count
- `SE_IsImageSwapped(gfxImageName)` -> bool

### Custom HLSL Post-Process Pixel Shaders (`ps_3_0`)
- `SE_LoadPostShader(id, relHlslPath)` -> bool
- `SE_UnloadPostShader(id)` -> bool
- `SE_SetShaderParam(id, regIndex, x, y, z, w)` -> bool
- `SE_SetShaderEnabled(id, enabledBool)` -> bool
- `SE_GetPostShaderError(id)` -> string (empty on clean compile)

### Clean Screenshots, Retained 2D Overlays & Render Stats
- `SE_CaptureScreenshot(relJpgPath)` -> bool (captures clean MSAA-resolved pre-overlay frame inside `userdata/`)
- `SE_GetScreenshotStatus()` -> `"idle"`, `"pending"`, `"ok"`, or `"error:..."`
- `SE_OverlayRect(id, x, y, w, h, rgbVec, alpha, [zOrder])` -> bool (normalized `0..1` screen coordinates)
- `SE_OverlayBar(id, x, y, w, h, fillFrac, fgRgb, bgRgb, alpha, [zOrder])` -> bool
- `SE_OverlayText(id, text, x, y, scale, rgbVec, alpha, [align], [zOrder])` -> bool
- `SE_OverlayImage(id, relImagePath, x, y, w, h, alpha, [zOrder])` -> bool
- `SE_OverlaySetVisible(id, visibleBool)` -> bool
- `SE_OverlayRemove(id)` -> bool
- `SE_OverlayClear()` -> bool
- `SE_GetRenderStats()` -> struct (`swapped_images`, `post_shader_passes`, `active_overlays`, etc.)
- `hudElem SetTextUnlimited(text)` -> method rendering text without leaking BO1 configstrings

### 3D Projection, World Primitives, Entity Highlights, Stock HUD & Debug Draw
- `SE_WorldToScreen(worldPos)` -> 4-element array `[x, y, onScreen, depth]`
- `SE_WorldDrawBeam(startPos, endPos, width, rgbVec, alpha, durationMs)` -> bool
- `SE_WorldDrawBillboard(pos, w, h, rgbVec, alpha, durationMs, [label])` -> bool
- `SE_WorldDrawBox3D(pos, mins, maxs, rgbVec, alpha, durationMs)` -> bool
- `SE_SetEntityHighlight(ent, rgbVec, alpha, throughWalls)` / `ent SetEntityHighlight(rgbVec, alpha, throughWalls)` -> bool (renders a GPU 3D silhouette rim outline matching the entity's exact XModel geometry; depth-tested when `throughWalls == 0`, visible through walls when `throughWalls == 1`)
- `SE_ClearEntityHighlight(ent)` / `ent ClearEntityHighlight()` -> bool
- `SE_ClearAllEntityHighlights()` -> bool
- `SE_AddDynamicLight(origin, rgbVec, radius, [intensity, durationMs])` -> bool (submits a native per-frame dynamic omni point light into the 3D scene)
- `SE_ClearDynamicLights()` -> bool
- `SE_SetStockHudHidden(component, hiddenBool)` -> bool (`"ammo"`, `"crosshair"`, `"hitmarker"`, `"compass"`, `"stance"`, `"health"`, `"round"`, `"score"`, `"all"`)
- `SE_IsStockHudHidden(component)` -> bool
- `SE_ResetStockHud()` -> bool
- `SE_DebugLine(start, end, rgbVec, durationFrames)` / `SE_DebugBox(pos, mins, maxs, rgbVec, durationFrames)` / `SE_DebugSphere(pos, radius, rgbVec, durationFrames)` / `SE_DebugPrint3D(pos, text, rgbVec, scale, durationFrames)` / `Sphere(pos, radius, rgbVec, depthTest, durationFrames)`

---

## 8. Custom Input & Cursor Mode

- `SE_SetCursorMode(enabledBool)` -> bool (automatically resets to `0` on map unload/disconnect)
- `SE_GetCursorMode()` -> bool
- `SE_GetCursorPos()` -> array `[x, y]`
- `SE_GetMouseDelta()` -> array `[dx, dy]`
- `SE_GetMouseScroll()` -> int wheel delta since last query
- `SE_IsKeyDown(keyCode)` -> bool
- `SE_GetAxis(axisName)` -> float (`"lx"`, `"ly"`, `"rx"`, `"ry"`, `"lt"`, `"rt"`)
- `SE_ConsumeInput(action, consumeBool)` -> bool (`"attack"`, `"ads"`, `"use"`, `"jump"`, `"crouch"`, `"sprint"`, `"melee"`, `"reload"`, `"move"`, `"look"`, `"all"`)
- `SE_IsInputConsumed(action)` -> bool
- `SE_ResetConsumedInput()` -> bool
- `player GetInputDevice()` -> `"keyboard_mouse"` or `"gamepad"`

---

## 9. Retail Audio Mixer & External 2D/3D Audio Engine

### Retail Audio Mixer
- `SE_SetMasterMute(muteBool)` / `SE_GetMasterMute()`
- `SE_SetMasterVolumeScale(scaleFloat)` / `SE_GetMasterVolumeScale()`
- `SE_SetCinematicVolumeScale(scaleFloat)` / `SE_GetCinematicVolumeScale()`
- `SE_StopAllSounds()`

### External 2D & 3D Spatialized Audio (WAV, OGG, MP3, FLAC; up to 32 voices)
WAV and Ogg Vorbis (`.ogg`, via built-in `stb_vorbis`) decode with zero external OS codec dependencies; MP3 and FLAC decode via Windows Media Foundation.
- `SE_AudioPlayFile(relPath, [volume, loopBool, pitch])` -> int voice handle (`> 0`)
- `SE_AudioPlay3D(relPath, originVec, [volume, minDist, maxDist, loopBool, pitch])` -> int voice handle
- `SE_AudioUpdate3D(handle, originVec, [minDist, maxDist])` -> bool
- `SE_AudioStop(handle)` / `SE_AudioStopAll()`
- `SE_AudioPause(handle)` / `SE_AudioResume(handle)`
- `SE_AudioSetVolume(handle, volume)` / `SE_AudioSetPitch(handle, pitch)`
- `SE_AudioSeekMs(handle, ms)` / `SE_AudioGetPositionMs(handle)` / `SE_AudioIsPlaying(handle)`

---

## 10. Movement Physics, Recoil/Ballistics, Per-Player Weapon Mods & Camera/Viewmodel Rig

All hooks take a zero-overhead fast-path pass-through when inactive and reset to vanilla on map unload.

### Client-Predicted Movement Physics & Dynamic Ledge-Mantling (`BG_Pmove`)
- `SE_SetMovePhysics(prop, value)` -> bool (pass a vector for `"gravityVec"`, or a number/bool for all other properties)
- `SE_GetMovePhysics(prop)` -> float or `undefined`
- `SE_ResetMovePhysics()` -> bool
- `player SE_SetPlayerMovePhysics(prop, value)` -> bool (per-player override; supports `"gravityVec"` or numeric properties)
- `player SE_ClearPlayerMovePhysics()` -> bool
  - Supported `prop` names: `"enabled"`, `"airAccel"`, `"airSpeedCap"`, `"groundFriction"`, `"stopSpeed"`, `"jumpSlowdown"`, `"autoBhop"`, `"surf"`, `"crouchSlide"`, `"slideBoost"`, `"doubleJumpMax"`, `"doubleJumpVelocity"`, `"gravityScale"`, `"gravityVec"`, `"moveSpeedScale"`, `"dynamicMantle"`, `"mantleMaxHeight"`, `"mantleSpeed"`

### Deterministic Recoil Spray, Ballistics, Global Weapon Props & Co-op Per-Player Weapon Mods
- `SE_SetWeaponSprayPattern(weaponName, offsetsArray, recoveryRate)` -> bool / `SE_ClearWeaponSprayPattern(weaponName)` -> bool
- `SE_SetWeaponBallistics(weaponName, prop, value)` -> bool / `SE_ClearWeaponBallistics(weaponName)` -> bool
- `SE_GetWeaponProp(weaponName, field)` / `SE_SetWeaponProp(weaponName, field, value)` / `SE_ResetWeaponDef([weaponName])` (auto-reverted on map unload)
- `player SE_SetPlayerWeaponMod(weaponName, prop, value)` OR `player SE_SetPlayerWeaponMod(weaponName, modStructOrArray)` -> bool
- `player SE_GetPlayerWeaponMod(weaponName, prop)` -> float or `undefined`
- `player SE_ClearPlayerWeaponMod([weaponName])` -> bool (clears one weapon or all overrides for that player)
  - Per-`(clientNum, weaponIndex)` co-op-safe properties: `"damageScale"`, `"spreadScale"`, `"recoilScale"`, `"fireRateScale"`, `"reloadScale"`, `"clipSizeScale"`, `"maxAmmoScale"`, `"moveSpeedScale"`
- `player SE_SetWeaponCamo(weaponName, relImagePath)` / `player SE_GetWeaponCamo(weaponName)` / `player SE_ClearWeaponCamo([weaponName])`
- `player GetWeaponClipAmmoHand(weaponName, hand)` / `player SetWeaponClipAmmoHand(weaponName, hand, count)` (`hand`: `"right"`/`0` = right/primary, `"left"`/`1` = left dual-wield)

### Frame-Rate Camera, Viewmodel Rig, Eased Lerps & Dynamic Viewmodel Tag Attachments
- `SE_SetCameraOffset(vec, [localSpaceBool])` / `SE_SetCameraAnglesOffset(angles)` / `SE_SetCameraRoll(deg)` / `SE_SetCameraFOV(fov)`
- `SE_LerpCamera(offset, angles, roll, fov, durationMs, [easing])` / `SE_ResetCamera()`
  - Easings: `"linear"`, `"ease_in"`, `"ease_out"`, `"ease_in_out"`, `"smoothstep"`, `"back_out"`, `"bounce_out"`
- `SE_SetViewmodelOffset(vec)` / `SE_SetViewmodelAngles(angles)` / `SE_SetViewmodelFOV(fov)` / `SE_SetViewmodelBobScale(scale)`
- `SE_LerpViewmodel(offset, angles, fov, durationMs, [easing])` / `SE_ResetViewmodel()`
- `SE_ViewmodelHidePart(tag)` / `SE_ViewmodelShowPart(tag)` / `SE_ViewmodelAttachModel(modelName, tag, [offset, angles])` / `SE_ViewmodelDetachModel(tag)` (also available as player methods: `player SE_Viewmodel*`)

---

## 11. Custom Perks & Deep Actor / XAnim / PathNode APIs

- **Custom Perks:**
  - `SE_RegisterPerk(perkName, [prop, value])` OR `SE_RegisterPerk(perkName, modifiersStructOrArray)` -> bool
  - `SE_IsCustomPerkRegistered(perkName)` -> bool
  - `SE_SetPerkModifier(perkName, prop, value)` -> bool
  - `SE_GetPerkModifier(perkName, prop)` -> float or `undefined`
  - `player GetPerks()` -> array of active perk names (stock + custom)
- **Actor / AI / XAnim Methods:**
  - `actor GetAnimState()` -> string
  - `actor GetMoveMode()` / `actor SetMoveMode(mode)`
  - `actor GetCurrentAnim()` -> string
  - `actor SE_GetAnimTime()` -> float `[0..1]`
  - `actor SetActorFrozen(frozenBool)` / `actor IsActorFrozen()` -> lock-free per-actor brain hold
  - `actor GetClaimedNode()` -> pathnode or `undefined`
  - `actor GetPathGoalPos()` -> vector or `undefined`
  - `ent GetTagNames()` -> array of bone/tag strings from entity `DObj`
  - `ent GetBoundingBox()` -> struct `{ mins, maxs }`
- **PathNode Functions:**
  - `SE_GetAllPathNodes()` -> array of all level pathnodes
  - `SE_ConnectPathNodes(nodeA, nodeB)` / `SE_DisconnectPathNodes(nodeA, nodeB)` (bounds-checked against retail `pathLinkInfoArray`)

---

## 12. Live Hot-Reload & VM Introspection

- `SE_ReloadScript(relPath)` -> bool (live-recompiles a loose `.gsc` or `.csc` file under the active mod and rebinds live function entries and `ReplaceFunc`/`HookFunc` chains without `map_restart`; fails closed on compile errors while preserving running bytecode)
- `SE_DebugGetThreadCount()` -> int (active server VM fiber count)
- `SE_DebugInspectEntity(ent)` / `ent SE_DebugInspectEntity()` -> associative struct (`entnum`, `inuse`, `health`, `classname`, `origin`, `angles`, `script_field_count`, plus live entity script fields)

---

## 13. Native Dear ImGui Mod UI (`SE_UI_*`)

All windows render after clean pre-overlay screenshots and post-process shaders, survive `vid_restart`, capture cursor cleanly when visible, and auto-clear on map unload.

- **Windows & Themes:**
  - `SE_UI_CreateWindow(id, title, x, y, w, h, [flags])` -> bool
  - `SE_UI_DestroyWindow(id)` / `SE_UI_ClearAll()` -> bool
  - `SE_UI_SetVisible(id, visibleBool)` / `SE_UI_SetRect(id, x, y, w, h)` / `SE_UI_SetTitle(id, title)` -> bool
  - `SE_UI_SetTheme(themeNameOrStruct)` -> bool
  - `SE_UI_OnEvent(winId, callback)` -> int handle (`callback(winId, widgetId, eventType, value)`)
- **Widgets:**
  - `SE_UI_AddText(winId, widgetId, text, [colorVec])`
  - `SE_UI_AddButton(winId, widgetId, label)`
  - `SE_UI_AddSlider(winId, widgetId, label, minVal, maxVal, initVal)`
  - `SE_UI_AddCheckbox(winId, widgetId, label, initBool)`
  - `SE_UI_AddCombo(winId, widgetId, label, itemsArray, initIdx)`
  - `SE_UI_AddProgressBar(winId, widgetId, fraction, [overlayText])`
  - `SE_UI_AddImage(winId, widgetId, imagePath, w, h)`
  - `SE_UI_AddSeparator(winId, widgetId)`
  - `SE_UI_AddTabBar(winId, barId)` / `SE_UI_AddTab(winId, barId, tabId, label)`
  - `SE_UI_AddRadialWheel(winId, widgetId, labelsArray, [radiusPx])`
  - `SE_UI_SetWidgetText(winId, widgetId, text)` / `SE_UI_SetWidgetValue(winId, widgetId, val)` / `SE_UI_GetWidgetValue(winId, widgetId)` / `SE_UI_RemoveWidget(winId, widgetId)`

---

## 14. Chunked 64 KiB Co-op NetBus & Per-Client Targeting

- **Large Reliable Payloads (up to 64 KiB, CRC32-verified, ACK-paced):**
  - `SE_SendToClientLarge(playerOrClientNum, channel, payload)` / `player SE_SendToClientLarge(channel, payload)` -> bool
  - `SE_BroadcastToClientsLarge(channel, payload)` -> bool
- **Session Queries:**
  - `SE_GetClientCount()` / `SE_GetMaxClients()` -> int
  - `SE_GetClientPing(playerOrClientNum)` -> int ms
  - `SE_GetClientName(playerOrClientNum)` -> string
  - `player SE_IsHost()` -> bool
- **Per-Client Targeted Visual & UI Methods:**
  - `player SE_OverlayRect(...)` / `player SE_OverlayText(...)` / `player SE_OverlayBar(...)` / `player SE_OverlayImage(...)` / `player SE_OverlayRemove(id)` / `player SE_OverlayClear()`
  - `player SE_UI_CreateWindow(...)` / `player SE_UI_SetVisible(id, visibleBool)`
  - `player SE_SetShaderEnabled(name, enabledBool)` / `player SE_SetShaderParam(name, slot, x, y, z, w)`
  - `player SE_SetStockHudHidden(component, hiddenBool)`

---

## 15. AI/XAnim Blending, Projectiles, Per-Hitloc Damage, Swept Traces, Lights & Atmosphere

- **AI & XAnim Blending:**
  - `ent SE_PlayAnim(animName, [goalWeight, blendTime, rate])` / `ent SE_ClearAnim([blendTime])`
  - `ent SE_SetAnimRate(rate)` / `ent SE_SetAnimTime(normTime)`
  - `SE_GetAnimLength(animName)` / `ent SE_GetAnimLength(animName)` -> float seconds
  - `actor SE_SetAISightRange(dist)` / `actor SE_GetAISightRange()` / `actor SE_SetAIGoalRadius(radius)`
- **Custom Projectiles:**
  - `SE_SpawnProjectile(weaponName, origin, velocity, [ownerEnt])` -> projectile entity
  - `SE_OnProjectileSpawn(callback)` / `SE_OnProjectileExplode(callback)` -> int handle
- **Per-Hitloc Damage Multipliers:**
  - `ent SE_SetHitlocDamageScale(hitLoc, scale)` / `ent SE_GetHitlocDamageScale(hitLoc)` / `ent SE_ClearHitlocDamageScales()`
- **Swept Volume & Multi-Entity Traces:**
  - `SE_TraceBox(start, end, mins, maxs, [ignoreEnt, contentMask])` -> trace struct
  - `SE_TraceSphere(start, end, radius, [ignoreEnt, contentMask])` -> trace struct
  - `SE_TraceAllEntities(start, end, mins, maxs, [contentMask])` -> array of hit structs
- **Dynamic Omni Lights & Animated Tag Queries:**
  - `SE_AddDynamicLight(origin, radius, rgbVec, [intensity, ttlMs])` / `SE_ClearDynamicLights()`
  - `ent SE_AttachDynamicLight(tagName, radius, rgbVec, [intensity])` / `ent SE_DetachDynamicLight([tagName])`
  - `ent SE_GetTagOrigin(tagName)` -> vector
- **Atmosphere & Smooth Timescale (Auto-Reverting on Map Unload):**
  - `SE_SetFog(startDist, halfDist, rgbVec, [maxOpacity, transitionMs])` / `SE_ResetFog()`
  - `SE_SetSunColor(rgbVec, [intensity])` / `SE_SetSunDirection(anglesVec)` / `SE_ResetSun()`
  - `SE_SetTimescaleSmooth(targetScale, [durationMs])`

---

## 16. Audio DSP v2, Multi-Pass HLSL, Flipbook Sprites & 3D XModel Outlines

- **Zero-Allocation Audio DSP (Biquad Filters, Spatial Reverb, Fades, Multi-Stem Music & Metering):**
  - `SE_AudioSetFilter(handle, typeStr, cutoffHz, [qFactor])` (`"lpf"`, `"hpf"`, `"bpf"`) / `SE_AudioClearFilter(handle)`
  - `SE_AudioSetReverb(handle, wetMix, [roomSize, damping])` / `SE_AudioClearReverb(handle)`
  - `SE_AudioAddReverbZone(zoneId, origin, radius, wetMix, [roomSize, damping])` / `SE_AudioClearReverbZones()`
  - `SE_AudioFadeVolume(handle, targetVol, durationMs)` / `SE_AudioFadePitch(handle, targetPitch, durationMs)`
  - `SE_AudioMusicCreateGroup(groupId, filePathsArray, [loopBool])` / `SE_AudioMusicSetStemVolume(groupId, stemIdx, vol, [fadeMs])` / `SE_AudioMusicCrossfade(groupId, fromIdx, toIdx, durationMs)` / `SE_AudioMusicStop(groupId)`
  - `SE_AudioGetPeakLevel([handle])` -> float `[0..1]`
- **Multi-Pass HLSL, Depth Buffer, Animated Flipbooks & 3D XModel Outlines:**
  - `SE_LoadPostShader(name, relHlslPath, [passOrder, needsDepthBool])` (chains active shaders in ascending `passOrder` via ping-pong render targets; binds `$floatz`/`INTZ` depth to `s1` when `needsDepthBool` is `1`)
  - `SE_OverlaySprite(id, imagePath, x, y, w, h, cols, rows, fps, [alpha, zOrder])` / `SE_OverlaySetUV(id, u0, v0, u1, v1)`
  - `SE_SetEntityOutline(ent, rgbVec, [alpha, thicknessPx, throughWalls])` / `SE_ClearEntityOutline(ent)` / `SE_ClearAllEntityOutlines()`

### Zero-Rebuild Runtime Asset Overrides (v2.1.0)
- **SoundAlias Hijacking:**
  - `SE_OverrideSoundAlias(aliasName, relAudioPath, [vol, pitchMin, pitchMax, is3D, minDist, maxDist])` -> bool
  - `SE_ClearSoundAliasOverride(aliasName)` / `SE_ClearAllSoundAliasOverrides()` / `SE_HasSoundAliasOverride(aliasName)` -> bool
- **Weapon Overrides & Virtual Weapon Profiles:**
  - `SE_LoadWeaponOverride(targetWeaponOrProfile, relJsonPath)` -> bool
  - `SE_CreateWeaponProfile(profileId, structOrJsonString)` -> bool
  - `SE_ApplyWeaponProfile([playerOrClientNum], weaponName, profileId)` / `player SE_ApplyWeaponProfile(weaponName, profileId)` -> bool
  - `SE_ClearWeaponProfile([playerOrClientNum], weaponName)` / `player SE_ClearWeaponProfile(weaponName)` -> bool
  - `SE_GetWeaponProfile([playerOrClientNum], weaponName)` / `player SE_GetWeaponProfile(weaponName)` -> string
- **Runtime LocalizedStrings & StringTables:**
  - `SE_SetLocalizedString(key, utf8Text)` / `SE_ClearLocalizedString(key)` / `SE_LoadLocalizedFile(relStrPath)`
  - `SE_LoadStringTable(virtualTableName, relCsvPath)` / `SE_UnloadStringTable(virtualTableName)` / `SE_TableLookup(tableName, searchCol, searchVal, returnCol)`
- **FX Modulation & TrueType Fonts:**
  - `SE_PlayFxEx(fxName, origin, [forward, up, rgbVec, alpha, sizeScale, speedScale])` -> int handle
  - `SE_SetFxTint(fxName, rgbVec, [alpha, sizeScale, speedScale])` / `SE_ClearFxTint(fxName)` -> bool
  - `SE_LoadFont(fontId, relTtfPath, [pixelSize, glyphPreset])` / `SE_UnloadFont(fontId)` / `SE_HasFont(fontId)` -> bool
  - `SE_DrawFontText(id, fontId, text, x, y, [scale, r, g, b, a])` / `SE_ClearFontText([id])` -> bool

### Client-Side Visual Entities, Off-VM Collections, Spatial Queries & Async LZ4 (v2.1.0)
- **Client-Side Visual Entities (4,096 slots, 0 `g_entities` cost):**
  - `SE_ClientEntSpawn(modelName, origin, [angles])` -> int id
  - `SE_ClientEntDelete(id)` / `SE_ClientEntDeleteAll()` / `SE_ClientEntGetCount()`
  - `SE_ClientEntSetModel(id, modelName)` / `SE_ClientEntSetOrigin(id, origin)` / `SE_ClientEntSetAngles(id, angles)` / `SE_ClientEntSetScale(id, scale)`
  - `SE_ClientEntMoveTo(id, dest, timeSec, [accelSec, decelSec])` / `SE_ClientEntRotateTo(id, angles, timeSec)`
  - `SE_ClientEntAttach(id, parentEntOrClientEntId, [tagName, offset, angleOffset])` / `SE_ClientEntPlayAnim(id, animName, [rate, loop])`
  - `SE_ClientEntSetOutline(id, rgbVec, [alpha, width, throughWalls])` / `SE_ClientEntSetRadiusTrigger(id, radius, callbackFn)`
- **Off-VM Collections (Zero `scrVarGlob` Usage):**
  - `SE_MapCreate()`, `SE_MapSet`, `SE_MapGet`, `SE_MapHas`, `SE_MapRemove`, `SE_MapKeys`, `SE_MapSize`, `SE_MapClear`, `SE_MapDestroy`, `SE_MapToJson`
  - `SE_ListCreate()`, `SE_ListPush`, `SE_ListPop`, `SE_ListGet`, `SE_ListSet`, `SE_ListSort`, `SE_ListSlice`, `SE_ListSize`, `SE_ListClear`, `SE_ListDestroy`
  - `SE_SetCreate()`, `SE_SetAdd`, `SE_SetHas`, `SE_SetRemove`, `SE_SetToArray`, `SE_SetSize`, `SE_SetClear`, `SE_SetDestroy`
  - `SE_PQueueCreate()`, `SE_PQueuePush`, `SE_PQueuePop`, `SE_PQueuePeek`, `SE_PQueueSize`, `SE_PQueueClear`, `SE_PQueueDestroy`
- **Spatial Queries, World Anchors & Loaded Weapon Roster:**
  - `SE_SpatialRebuild([cellSize])`, `SE_SpatialQueryRadius(origin, radius, [categoryFilter])`, `SE_SpatialGetNearest(origin, maxCount, [maxDist, categoryFilter])`, `SE_SpatialGetVisibleInFov(eyeOrigin, radius, fovDeg, forwardDir, [categoryFilter])`
  - `SE_GetWorldAnchors([kindFilter])`, `SE_FindSafePlacementNear(origin, [minRadius, maxRadius, clearance])`, `SE_GetLoadedWeaponRoster()`
- **LZ4 Compression & Background Async Worker Pool:**
  - `SE_CompressLZ4(text)` / `SE_DecompressLZ4(base64Lz4)`
  - `SE_AsyncWriteFile(relPath, data, [callbackFn, compressLz4])`, `SE_AsyncReadFile(relPath, [callbackFn, decompressLz4])`, `SE_AsyncJsonParse(jsonStr, [callbackFn])`, `SE_AsyncJsonStringify(jsonStr, [callbackFn, pretty])`, `SE_AsyncHashFile(relPath, [callbackFn])`, `SE_AsyncCancelAll()`

### Renderer Peak v3: RTT Cameras, HLSL v2 Samplers & Hot-Watch, Spotlights, Atmosphere Lerp & 3D Geometry (v2.1.0)
- **RTT Secondary 3D Cameras:**
  - `SE_CreateCameraRT(id, width, height, fov, [fpsLimit])`, `SE_SetCameraRTPose(id, origin, angles, [fov])`, `SE_AttachCameraRT(id, entOrEntNum, [tagName, offset, angles])`, `SE_BindCameraRTToImage(id, targetImageName)`, `SE_OverlayCameraRT(id, x, y, w, h, [alpha, zOrder])`, `SE_DestroyCameraRT(id)`, `SE_GetCameraRTStats(id)`
- **HLSL v2 Texture Samplers & Live Asset Hot-Watcher:**
  - `SE_SetShaderTexture(shaderId, slot2To7, relImagePathOrRtCam)` (`"rt:<camId>"` binds a live RTT camera) / `SE_ClearShaderTexture(shaderId, slot2To7)`
  - `SE_WatchAsset(relPath, [kind, targetId])` / `SE_UnwatchAsset(relPath)` / `SE_GetHotWatchStats()` (enable with `se_hotwatch 1`)
- **Spotlights, Smooth Atmosphere Lerp, 3D World Geometry & Animated Textures:**
  - `SE_AddDynamicSpotLight(origin, dir, innerCone, outerCone, rgb, radius, intensity, [durationMs, curve, curveHz])` / `ent SE_AttachSpotLight(tagName, innerCone, outerCone, rgb, radius, intensity, [curve, curveHz])` / `SE_ClearDynamicSpotLights()`
  - `SE_LerpFog(startDist, halfDist, rgb, maxOpacity, durationMs)` / `SE_LerpSun(rgb, dirVec, durationMs, [intensity])` / `SE_LerpFilmTweak(contrastVec, saturationVec, darkTintVec, lightTintVec, durationMs, [midTintVec, bleachVec])` / `SE_ResetFilmTweak()`
  - `SE_WorldDrawArc`, `SE_WorldDrawRibbon`, `SE_WorldDrawRing`, `SE_WorldDrawDecal`, `SE_WorldDrawText3D`, `SE_WorldClearGeom3D`
  - `SE_LoadAnimatedImage(targetGfxImage, relSheetPath, cols, rows, fps, [loopBool])` / `SE_UnloadAnimatedImage(targetGfxImage)`

### Movement v2, Detour NavMesh, Custom Projectiles, Cryo AI, Ragdoll & Weapon Bus (v2.1.0)
- **Client-Predicted `BG_Pmove` v2 Movement Kit:**
  - `player SE_SetMoveV2Config(configStruct)` / `player SE_GetMoveV2Config()` / `player SE_ResetMoveV2()`
  - `player SE_ApplyDash(dirVec, speed, durationMs)` / `player SE_ApplyImpulse(velVec)`
  - `player SE_StartGrapple(targetOrigin, speed, [maxDurationMs])` / `player SE_StopGrapple()`
  - `SE_AddPhysicsZone(zoneId, minsVec, maxsVec, propsStruct)` / `SE_RemovePhysicsZone(zoneId)` / `SE_ClearPhysicsZones()`
  - `SE_OnWallrunStart(callback)` / `SE_OnWallrunEnd(callback)` / `SE_GetPmoveV2Stats()`
- **Sidecar Detour NavMesh & Dynamic Obstacles:**
  - `SE_NavLoadMesh(relBinPath)` / `SE_NavBuildBoxGrid(minsVec, maxsVec, [cellSize])`
  - `SE_NavAddObstacle(id, minsVec, maxsVec)` / `SE_NavRemoveObstacle(id)` / `SE_NavClearObstacles()`
  - `SE_NavFindPath(startVec, endVec)` / `SE_NavRaycast(startVec, endVec)` / `SE_NavFindNearestPoint(posVec, [extentsVec])` / `SE_NavGetStats()`
- **Custom Projectile Physics, Cryo AI, Ragdoll Impulses & Weapon Lifecycle Bus:**
  - `proj SE_SetProjectileBehavior(specStruct)` (`gravityScale`, `bounceCount`, `restitution`, `homingTarget`, `homingTurnRate`, `pierceCount`, `clusterCallback`, `trailLightColor`)
  - `actor SE_SetAISpeedScale(scale)` / `actor SE_GetAISpeedScale()` / `actor SE_ClearAISpeedScale()`
  - `ent SE_StartRagdollEx(impulseVec, [isCorpse])` / `ent SE_ApplyRagdollImpulse(impulseVec, [boneName])`
  - `SE_OnWeaponFirePre(cb)`, `SE_OnBulletImpact(cb)`, `SE_OnReloadStart(cb)`, `SE_OnReloadEnd(cb)`, `SE_OnAdsChanged(cb)`, `SE_OnMeleeHit(cb)`, `SE_OnWeaponSwitch(cb)`, `SE_RemoveWeaponEventListener(handle)`

### Replicated Co-op NetVars, Join Handshake & Ability Sync (v2.1.0)
- `SE_SetNetVar(entOrLevel, key, value)` / `SE_GetNetVar(entOrLevel, key, [defaultVal])` / `SE_HasNetVar(entOrLevel, key)`
- `SE_DeleteNetVar(entOrLevel, key)` / `SE_ClearNetVars([entOrLevel])` / `SE_SyncNetVarsNow()`
- `SE_OnNetVarChanged(keyFilterOrUndefined, callback)` / `SE_RemoveNetVarListener(handle)`
- `SE_GetCoopHandshakeStatus([playerOrClientNum])` -> struct (`verified`, `compatible`, `reason`, `mod_name`, `lmse_version`)

### Audio Engine v3 (Occlusion & Doppler) & Gamepad/Controller Layer (v2.1.0)
- **Audio v3:** `SE_AudioSetOcclusion(handle, enabledBool, [occludedCutoffHz, occludedGainScale])`, `SE_AudioSetDoppler(handle, factor0To4)`, `SE_AudioGetV3State(handle)` -> struct (`occlusion_enabled`, `occluded`, `cutoff_hz`, `gain_scale`, `doppler_factor`, `doppler_pitch`)
- **Gamepad / Controller:** `SE_GetGamepadConnected([padIdx])`, `SE_GetGamepadType([padIdx])` (`"keyboard_mouse"`, `"xbox"`, `"playstation"`), `SE_GetGamepadAxis(padIdx, axisName)`, `SE_GetGamepadButton(padIdx, buttonName)`, `SE_SetRumble(padIdx, leftMotor, rightMotor, durationMs)`, `SE_StopRumble([padIdx])`, `SE_SetGamepadAimAssist(enabledBool, strength, maxRange)`

### Live Flamegraph Profiler, Freecam/Replay & Native World Snapshot Primitives (v2.1.0)
- **Flamegraph Profiler:** `SE_ProfileStart()`, `SE_ProfileStop()`, `SE_ProfileReset()`, `SE_ProfileMark(label)`, `SE_ProfileGetReport([maxEntries])` (also toggled via `se_profiler 0/1` and inspected in the 7th `"Profiler"` tab of `se_devoverlay`)
- **Freecam & Replay:** `SE_FreecamSetEnabled(bool, [origin, angles, fov])`, `SE_FreecamAddSplinePoint(origin, angles, fov, timeSec)`, `SE_FreecamClearSpline()`, `SE_FreecamPlaySpline([loopBool])`, `SE_FreecamStopSpline()`, `SE_ReplayStartRecord([maxFrames])`, `SE_ReplayStop()`, `SE_ReplayPlay()`, `SE_ReplayGetFrameCount()`
- **World Snapshot Primitives (Server):** `SE_PauseServerFrame(bool)`, `SE_IsServerFramePaused()`, `SE_StepServerFrame()`, `SE_CapturePlayerSnapshot(clientNum)`, `SE_RestorePlayerSnapshot(clientNum, json)`, `SE_CaptureActorSnapshot(entNum)`, `SE_RestoreActorSnapshot(entNum, json)`, `SE_CaptureClockSnapshot()`, `SE_RestoreClockSnapshot(json)`, `SE_SnapshotTestRoundTrip()`, `SE_GetSnapshotStats()`
