#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

bool WinmmProxy_Init();
void WinmmProxy_Shutdown(bool process_terminating);

BOOL WINAPI Proxy_Init(HINSTANCE hInst, DWORD reason);
BOOL WINAPI Proxy_Free(HINSTANCE hInst, DWORD reason, LPVOID lpReserved);
