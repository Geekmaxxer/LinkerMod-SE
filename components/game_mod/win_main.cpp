#include "stdafx.h"

int Sys_Milliseconds()
{
	return ((int (__cdecl *)())0x0062EF60)();
}

void Sys_GetEvent(sysEvent_t *event)
{
	((void(__cdecl *)(sysEvent_t *))0x0068BB40)(event);
}

void Sys_NormalExit()
{
	((void(__cdecl *)())0x00553790)();
}

void Sys_OutOfMemErrorInternal(const char *filename, int line)
{
	Sys_EnterCriticalSection(CRITSECT_FATAL_ERROR);
	Com_Printf(16, "Out of memory: filename '%s', line %d\n", filename, line);

	const char* title = Win_LocalizeRef("WIN_OUT_OF_MEM_TITLE");
	const char* body = Win_LocalizeRef("WIN_OUT_OF_MEM_BODY");
	HWND hWnd = GetActiveWindow();

	char msg[EXCEPTION_STR_MAXLEN];
	sprintf_s(msg, "%s\n\n", body);

	void* frame[EXCEPTION_STACKTRACE_MAXFRAMECOUNT];
	int frameCount = CaptureStackBackTrace(0, ARRAYSIZE(frame), frame, nullptr);

	if (frameCount != 0)
		strcat_s(msg, "Stack Trace:\n");

	for (int i = 0; i < frameCount; i++)
	{
		char buf[256];
		sprintf_s(buf, "frame[%s%d]: %0*p%s", i < 10 ? " " : "", i, 10, frame[i], i % 2 ? "\n" : "\t");
		strcat_s(msg, buf);
	}

	MessageBoxA(hWnd, msg, title, MB_ICONERROR);
	exit(-1);
}

void Sys_ResolveWorkingDirectory(char* lpBuffer, DWORD nBufferLength)
{
	if (!lpBuffer || nBufferLength == 0)
		return;

	char modulePath[MAX_PATH] = {};
	char exeDir[MAX_PATH] = {};
	const DWORD modulePathLength = GetModuleFileNameA(GetModuleHandleA(NULL), modulePath, ARRAYSIZE(modulePath));
	if (modulePathLength == 0 || modulePathLength >= ARRAYSIZE(modulePath) || FS_ReturnPath(modulePath, exeDir) == 0)
	{
		lpBuffer[0] = '\0';
		return;
	}

	// Support both root-launched BlackOps.exe (<root>\zone exists) and legacy
	// bin\GameMod.exe installs (<parent>\zone exists).
	char zoneProbe[MAX_PATH] = {};
	sprintf_s(zoneProbe, "%s\\zone", exeDir);
	const DWORD attr = GetFileAttributesA(zoneProbe);
	if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
	{
		if (strcpy_s(lpBuffer, nBufferLength, exeDir) != 0)
			lpBuffer[0] = '\0';
		return;
	}

	char parentDir[MAX_PATH] = {};
	if (FS_ReturnPath(exeDir, parentDir) != 0)
	{
		sprintf_s(zoneProbe, "%s\\zone", parentDir);
		const DWORD parentAttr = GetFileAttributesA(zoneProbe);
		if (parentAttr != INVALID_FILE_ATTRIBUTES && (parentAttr & FILE_ATTRIBUTE_DIRECTORY))
		{
			if (strcpy_s(lpBuffer, nBufferLength, parentDir) != 0)
				lpBuffer[0] = '\0';
			return;
		}
	}

	if (strcpy_s(lpBuffer, nBufferLength, exeDir) != 0)
		lpBuffer[0] = '\0';
}

DWORD __stdcall Sys_GetModuleFileName(HMODULE hModule, LPSTR lpFilename, DWORD nSize)
{
	if (hModule != GetModuleHandle(NULL))
		return GetModuleFileNameA(hModule, lpFilename, nSize);

	const DWORD directoryLength = GetCurrentDirectoryA(nSize, lpFilename);
	if (directoryLength == 0 || directoryLength >= nSize)
		return directoryLength;

	static const char executableSuffix[] = "\\BlackOps.exe";
	const DWORD suffixLength = static_cast<DWORD>(sizeof(executableSuffix) - 1);
	if (directoryLength + suffixLength + 1 > nSize)
	{
		SetLastError(ERROR_INSUFFICIENT_BUFFER);
		return nSize;
	}

	memcpy(lpFilename + directoryLength, executableSuffix, sizeof(executableSuffix));
	return directoryLength + suffixLength;
}
