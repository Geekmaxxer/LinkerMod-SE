# LinkerMod-SE CSC (Client Script) API Reference

LinkerMod-SE exposes **350 client CSC functions** and **10 client methods**, plus client-side `ReplaceFunc`, chainable `HookFunc`/`CallOriginal`, live `se_reloadscript` hot-reload, Dear ImGui `SE_UI_*` widgets, autoloaded `.csc` scripts, and the reliable 64 KiB Co-op Server <-> Client Network Message Bus.

## 1. Client Script Autoload Lifecycle

- Loose client scripts under `mods/<mod>/clientscripts/*.csc` and `.csc` paths listed in `mods/<mod>/lmse.json` `"autoload_scripts"` are compiled automatically alongside the map's client scripts.
- `init()` runs immediately before `clientscripts/<map>::main()`, and `main()` runs immediately after.
- All client detours, event listeners, overlays, shaders, and audio streams reset automatically on map shutdown, `map_restart`, or disconnect.

> **Note on `developer 0` logging in CSC:** Retail BO1 suppresses client `print()` output when `developer 0`. To report client-side state to server logs or gameplay logic at `developer 0`, send a reliable message via `SE_SendToServer(channel, payload)`.

---

## 2. Co-op Network Bus & Client Events

- `SE_SendToServer(channel, payload)` -> bool (reliable lossless `~`-escaped client-to-server message; received on server via `SE_OnClientMessage`)
- `SE_SendToServerLarge(channel, payload)` -> bool (chunked reliable CRC32-verified client-to-server message up to 64 KiB)
- `SE_GetClientCount()`, `SE_GetMaxClients()`, `SE_GetClientName(clientNum)`, `SE_IsHost()`
- `SE_OnServerMessage(callback, [channelFilter])` -> int listener handle (`callback(channel, payload)` receives messages from server `SE_SendToClient`, `SE_SendToClientLarge`, `SE_BroadcastToClients`, and `SE_BroadcastToClientsLarge`)
- `SE_OnKeyEvent(callback)` -> int listener handle (`callback(keyCode, isDown)`); console toggle keys (`~` / `` ` ``) are exempt so the developer console can never be locked out
- `SE_OnDvarChanged(callback, [dvarFilter])` -> int listener handle
- `SE_RemoveListener(handle)` -> bool

```gsc
// clientscripts/my_hud.csc
init()
{
    SE_OnServerMessage(::on_srv_msg, "hud_sync");
}

main()
{
    wait 1.0;
    SE_SendToServer("hud_sync", "ready");
}

on_srv_msg(channel, payload)
{
    SE_OverlayText("hud_status", payload, 0.05, 0.05, 1.0, (1, 1, 0.2), 1.0, "left", 1);
}
```

---

## 3. Complete Client CSC Builtin & Method Catalog

### Introspection, Detours, Hot-Reload & VM Provenance
- `SE_GetVersion()`, `SE_GetVersionString()`, `SE_HasFeature(name)`, `SE_HasPlugin(name)`
- `BuiltinFunctionExists(name)`, `BuiltinMethodExists(name)`, `SE_ListBuiltins([filter])`
- `ReplaceFunc(targetFn, replacementFn)`, `HookFunc(targetFn, hookFn)`, `CallOriginal(handle, [args...])`, `UnhookFunc(handle)`, `SE_BypassNextDetour()`
- `SE_ReloadScript(relPath)`, `SE_DebugGetThreadCount()`, `SE_DumpActiveThreads([maxThreads])`, `SE_PrintStackTrace()`, `SE_GetVMStats()`

### JSON, Strings, Regex, Crypto, Bitwise, Math, Time & PRNG
- **JSON (in-memory):** `JSON_Parse(str)`, `JSON_Stringify(val, [pretty])`
- **Strings:** `StrSplit`, `StrJoin`, `StrTrim`, `StrReplace`, `StrStartsWith`, `StrEndsWith`, `StrContains`, `StrIndexOf`, `StrToUpper`, `StrToLower`
- **Regex:** `RegexMatch`, `RegexReplace`
- **Encoding & Crypto:** `Base64Encode`, `Base64Decode`, `CRC32`, `SHA256`
- **Bitwise & Float Bits:** `BitAnd`, `BitOr`, `BitXor`, `BitNot`, `BitShl`, `BitShr`, `FloatToBits`, `BitsToFloat`
- **Math:** `Clamp`, `Lerp`, `SmoothStep`, `Pow`, `Log`, `Log10`, `Atan2`, `IsNaN`, `IsFinite`
- **Time & PRNG:** `SE_GetUnixTime`, `SE_GetLocalTimeString`, `SE_GetHighResTimeMs`, `SE_RngCreate`, `SE_RngDestroy`, `SE_RngInt`, `SE_RngFloat`

### DVARs
- `SE_RegisterDvarBool`, `SE_RegisterDvarInt`, `SE_RegisterDvarFloat`, `SE_RegisterDvarString`
- `DvarExists`, `DvarReset`, `DvarGetType`

### Render, Shaders, Overlays, Flipbooks, 3D World Draw, Outlines & Debug Draw
- **Textures:** `SE_FindLoadedImage`, `SE_LoadImage`, `SE_UnloadImage`, `SE_UnloadAllImages`, `SE_IsImageSwapped`
- **Multi-Pass HLSL Shaders & Depth:** `SE_LoadPostShader(name, path, [passOrder, needsDepth])`, `SE_UnloadPostShader`, `SE_SetShaderParam`, `SE_SetShaderEnabled`, `SE_GetPostShaderError`
- **Screenshots & Stats:** `SE_CaptureScreenshot`, `SE_GetScreenshotStatus`, `SE_GetRenderStats`
- **Retained 2D Overlays & Flipbook Sprites:** `SE_OverlayRect`, `SE_OverlayBar`, `SE_OverlayText`, `SE_OverlayImage`, `SE_OverlaySprite`, `SE_OverlaySetUV`, `SE_OverlaySetVisible`, `SE_OverlayRemove`, `SE_OverlayClear`
- **3D Projection, Primitives, Highlights, Outlines & Dynamic Lights:** `SE_WorldToScreen`, `SE_WorldDrawBeam`, `SE_WorldDrawBillboard`, `SE_WorldDrawBox3D`, `SE_SetEntityHighlight`, `SE_ClearEntityHighlight`, `SE_ClearAllEntityHighlights`, `SE_SetEntityOutline`, `SE_ClearEntityOutline`, `SE_ClearAllEntityOutlines`, `SE_AddDynamicLight`, `SE_ClearDynamicLights`
- **Stock HUD & Debug Draw:** `SE_SetStockHudHidden`, `SE_IsStockHudHidden`, `SE_ResetStockHud`, `SE_DebugLine`, `SE_DebugBox`, `SE_DebugSphere`, `SE_DebugPrint3D`, `Sphere`

### Native Dear ImGui Mod UI (`SE_UI_*`)
- `SE_UI_CreateWindow`, `SE_UI_DestroyWindow`, `SE_UI_SetVisible`, `SE_UI_SetRect`, `SE_UI_SetTitle`, `SE_UI_SetTheme`, `SE_UI_ClearAll`, `SE_UI_OnEvent`
- `SE_UI_AddText`, `SE_UI_AddButton`, `SE_UI_AddSlider`, `SE_UI_AddCheckbox`, `SE_UI_AddCombo`, `SE_UI_AddProgressBar`, `SE_UI_AddImage`, `SE_UI_AddSeparator`, `SE_UI_AddTabBar`, `SE_UI_AddTab`, `SE_UI_AddRadialWheel`, `SE_UI_SetWidgetText`, `SE_UI_SetWidgetValue`, `SE_UI_GetWidgetValue`, `SE_UI_RemoveWidget`

### Custom Input, Audio DSP, Camera & Viewmodel Rig
- **Input & Cursor:** `SE_SetCursorMode`, `SE_GetCursorMode`, `SE_GetCursorPos`, `SE_GetMouseDelta`, `SE_GetMouseScroll`, `SE_IsKeyDown`, `SE_GetAxis`, `SE_ConsumeInput`, `SE_IsInputConsumed`, `SE_ResetConsumedInput`
- **Audio & Real-Time DSP:** `SE_SetMasterMute`, `SE_GetMasterMute`, `SE_SetMasterVolumeScale`, `SE_GetMasterVolumeScale`, `SE_SetCinematicVolumeScale`, `SE_GetCinematicVolumeScale`, `SE_StopAllSounds`, `SE_AudioPlayFile`, `SE_AudioPlay3D`, `SE_AudioUpdate3D`, `SE_AudioStop`, `SE_AudioStopAll`, `SE_AudioPause`, `SE_AudioResume`, `SE_AudioSetVolume`, `SE_AudioSetPitch`, `SE_AudioSeekMs`, `SE_AudioGetPositionMs`, `SE_AudioIsPlaying`, `SE_AudioSetFilter`, `SE_AudioClearFilter`, `SE_AudioSetReverb`, `SE_AudioClearReverb`, `SE_AudioAddReverbZone`, `SE_AudioClearReverbZones`, `SE_AudioFadeVolume`, `SE_AudioFadePitch`, `SE_AudioMusicCreateGroup`, `SE_AudioMusicSetStemVolume`, `SE_AudioMusicCrossfade`, `SE_AudioMusicStop`, `SE_AudioGetPeakLevel`
- **Camera & Viewmodel:** `SE_SetCameraOffset`, `SE_SetCameraAnglesOffset`, `SE_SetCameraRoll`, `SE_SetCameraFOV`, `SE_LerpCamera`, `SE_ResetCamera`, `SE_SetViewmodelOffset`, `SE_SetViewmodelAngles`, `SE_SetViewmodelFOV`, `SE_SetViewmodelBobScale`, `SE_LerpViewmodel`, `SE_ResetViewmodel`, `SE_ViewmodelHidePart`, `SE_ViewmodelShowPart`, `SE_ViewmodelAttachModel`, `SE_ViewmodelDetachModel`

### Client Entity Methods (9)
- `self CallOriginal(handle, [args...])`
- `ent SE_GetEntNum()`
- `ent SetEntityHighlight(rgbVec, alpha, throughWalls)` / `ent ClearEntityHighlight()`
- `ent SE_AttachDynamicLight(tagName, radius, rgbVec, [intensity])` / `ent SE_DetachDynamicLight([tagName])`
- `ent SE_GetTagOrigin(tagName)`
- `ent SetEntityOutline(rgbVec, [alpha, thicknessPx, throughWalls])` / `ent ClearEntityOutline()`

### Zero-Rebuild Runtime Asset Overrides (v2.1.0)
- **SoundAlias Hijacking:** `SE_OverrideSoundAlias`, `SE_ClearSoundAliasOverride`, `SE_ClearAllSoundAliasOverrides`, `SE_HasSoundAliasOverride`
- **Weapon Overrides & Profiles:** `SE_LoadWeaponOverride`, `SE_CreateWeaponProfile`, `SE_ApplyWeaponProfile`, `SE_ClearWeaponProfile`, `SE_GetWeaponProfile`
- **LocalizedStrings & StringTables:** `SE_SetLocalizedString`, `SE_ClearLocalizedString`, `SE_LoadLocalizedFile`, `SE_LoadStringTable`, `SE_UnloadStringTable`, `SE_TableLookup`
- **FX Modulation & TrueType Fonts:** `SE_PlayFxEx`, `SE_SetFxTint`, `SE_ClearFxTint`, `SE_LoadFont`, `SE_UnloadFont`, `SE_HasFont`, `SE_DrawFontText`, `SE_ClearFontText`

### Client-Side Visual Entities, Off-VM Collections & LZ4 (v2.1.0)
- **Client-Side Visual Entities:** `SE_ClientEntSpawn`, `SE_ClientEntDelete`, `SE_ClientEntDeleteAll`, `SE_ClientEntGetCount`, `SE_ClientEntSetModel`, `SE_ClientEntSetOrigin`, `SE_ClientEntSetAngles`, `SE_ClientEntSetScale`, `SE_ClientEntMoveTo`, `SE_ClientEntRotateTo`, `SE_ClientEntAttach`, `SE_ClientEntPlayAnim`, `SE_ClientEntSetOutline`, `SE_ClientEntSetRadiusTrigger`
- **Off-VM Collections & LZ4:** `SE_Map*`, `SE_List*`, `SE_Set*`, `SE_PQueue*`, `SE_CompressLZ4`, `SE_DecompressLZ4`

### Renderer Peak v3: RTT Cameras, HLSL v2 Samplers, Hot-Watch, Spotlights & 3D Geometry (v2.1.0)
- **RTT Cameras:** `SE_CreateCameraRT`, `SE_SetCameraRTPose`, `SE_AttachCameraRT`, `SE_BindCameraRTToImage`, `SE_OverlayCameraRT`, `SE_DestroyCameraRT`, `SE_GetCameraRTStats`
- **HLSL v2 Samplers & Hot-Watch:** `SE_SetShaderTexture`, `SE_ClearShaderTexture`, `SE_WatchAsset`, `SE_UnwatchAsset`, `SE_GetHotWatchStats`
- **Spotlights, Atmosphere, 3D Geom & Animated Images:** `SE_AddDynamicSpotLight`, `ent SE_AttachSpotLight`, `SE_ClearDynamicSpotLights`, `SE_LerpFog`, `SE_LerpSun`, `SE_LerpFilmTweak`, `SE_ResetFilmTweak`, `SE_WorldDrawArc`, `SE_WorldDrawRibbon`, `SE_WorldDrawRing`, `SE_WorldDrawDecal`, `SE_WorldDrawText3D`, `SE_WorldClearGeom3D`, `SE_LoadAnimatedImage`, `SE_UnloadAnimatedImage`

### Movement v2, Detour NavMesh & Replicated Co-op NetVars (v2.1.0)
- **Movement v2 & NavMesh:** `SE_SetMoveV2Config`, `SE_GetMoveV2Config`, `SE_ResetMoveV2`, `SE_ApplyDash`, `SE_ApplyImpulse`, `SE_StartGrapple`, `SE_StopGrapple`, `SE_AddPhysicsZone`, `SE_RemovePhysicsZone`, `SE_ClearPhysicsZones`, `SE_OnWallrunStart`, `SE_OnWallrunEnd`, `SE_GetPmoveV2Stats`, `SE_NavLoadMesh`, `SE_NavBuildBoxGrid`, `SE_NavAddObstacle`, `SE_NavRemoveObstacle`, `SE_NavClearObstacles`, `SE_NavFindPath`, `SE_NavRaycast`, `SE_NavFindNearestPoint`, `SE_NavGetStats`
- **Replicated Co-op NetVars & Handshake:** `SE_GetNetVar`, `SE_HasNetVar`, `SE_OnNetVarChanged`, `SE_RemoveNetVarListener`, `SE_GetCoopHandshakeStatus`
- **Audio v3 & Gamepad/Controller:** `SE_AudioSetOcclusion`, `SE_AudioSetDoppler`, `SE_AudioGetV3State`, `SE_GetGamepadConnected`, `SE_GetGamepadType`, `SE_GetGamepadAxis`, `SE_GetGamepadButton`, `SE_SetRumble`, `SE_StopRumble`, `SE_SetGamepadAimAssist`
- **Flamegraph Profiler, Freecam & Replay:** `SE_ProfileStart`, `SE_ProfileStop`, `SE_ProfileReset`, `SE_ProfileMark`, `SE_ProfileGetReport`, `SE_FreecamSetEnabled`, `SE_FreecamAddSplinePoint`, `SE_FreecamClearSpline`, `SE_FreecamPlaySpline`, `SE_FreecamStopSpline`, `SE_ReplayStartRecord`, `SE_ReplayStop`, `SE_ReplayPlay`, `SE_ReplayGetFrameCount`
