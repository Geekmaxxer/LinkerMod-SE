# LinkerMod-SE Native Plugin Template

This standalone C++20 starter project compiles a 32-bit (`Win32`) native DLL against `sdk/include/lmse/lmse_api.h` with zero internal engine dependencies.

## Build (MSBuild / Visual Studio)

```powershell
msbuild native_plugin_template.vcxproj /p:Configuration=Release /p:Platform=Win32
```

## Build (CMake)

```powershell
cmake -S . -B build -A Win32
cmake --build build --config Release
```

## Install

- **Global plugin:** copy `my_lmse_plugin.dll` to `<BlackOpsRoot>\linkermod-se\plugins\`.
- **Mod-scoped plugin:** copy `my_lmse_plugin.dll` to `<BlackOpsRoot>\mods\<your_mod>\plugins\` (or declare it in `lmse.json` under `"plugins": ["plugins/my_lmse_plugin.dll"]`).
- Verify loading in-game via the `se_plugins` console command or `SE_HasPlugin("my_lmse_plugin")` in GSC/CSC.
