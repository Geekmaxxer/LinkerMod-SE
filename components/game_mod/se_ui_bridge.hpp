#pragma once

#include "cscr_main.h"
#include "../../sdk/include/lmse/lmse_ui.h"

#include <cstdint>
#include <windows.h>

struct IDirect3DDevice9;

void SE_RegisterUiBuiltins();
void SE_InstallUiHooks();
void SE_UninstallUiHooks();
void SE_ShutdownUi(scriptInstance_t inst);
void SE_UiTickEvents();
bool SE_UiHasPendingCleanup() noexcept;
void SE_UiRenderFrame(IDirect3DDevice9* device);
void SE_UiOnDeviceLost();
void SE_UiOnDeviceReset();
bool SE_UiHandleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT* outResult);
void SE_UiRemovePluginCallbacks(std::uint32_t pluginId);
const LmseUiApi* SE_GetUiApi();
