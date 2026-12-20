#include "stdafx.h"

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD dwReason, LPVOID lpReserved)
{
	switch (dwReason)
	{
	case DLL_PROCESS_ATTACH:
		DisableThreadLibraryCalls(hInst);
		// Always initialize real system winmm.dll FIRST before loading any mod DLLs
		if (!WinmmProxy_Init())
			return FALSE;
		Proxy_Init(hInst, dwReason);
		break;
	case DLL_PROCESS_DETACH:
		Proxy_Free(hInst, dwReason, lpReserved);
		WinmmProxy_Shutdown(lpReserved != nullptr);
		break;
	default:
		break;
	}
	return TRUE;
}
