#pragma once

#include "cscr_main.h"
#include "../../sdk/include/lmse/lmse_ui.h"

#include <windows.h>

struct IDirect3DDevice9;

void SE_RegisterUiBuiltins();
void SE_InstallUiHooks();
void SE_UninstallUiHooks();
void SE_ShutdownUi(scriptInstance_t inst);
void SE_UiTickEvents();
void SE_UiRenderFrame(IDirect3DDevice9* device);
void SE_UiOnDeviceLost();
void SE_UiOnDeviceReset();
bool SE_UiHandleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT* outResult);
const LmseUiApi* SE_GetUiApi();
