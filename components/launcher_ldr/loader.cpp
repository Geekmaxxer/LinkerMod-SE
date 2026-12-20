#include "stdafx.h"

LPVOID GetLoadLibraryAddr()
{
	//
	// TODO: Remote kernel32.dll address can change
	//
	HMODULE hMod = GetModuleHandleA("kernel32.dll");

	return (LPVOID)GetProcAddress(hMod, "LoadLibraryA");
}

HANDLE InjectDll(HANDLE ProcessHandle, const char *Path, const char *Module)
{
	// Allocate memory for the string buffer
	LPVOID memory = VirtualAllocEx(ProcessHandle, nullptr, 0x1000, MEM_COMMIT, PAGE_READWRITE);

	if (!memory)
	{
		printf("Failed to allocate remote process memory (Win32 %lu)\n", GetLastError());
		return nullptr;
	}

	// Write to the remote buffer
	char dllBuffer[MAX_PATH * 2]{};
	const bool isAbs = Module && ((Module[0] == '\\' && Module[1] == '\\') || (Module[0] != '\0' && Module[1] == ':'));
	if (isAbs)
		strcpy_s(dllBuffer, Module);
	else
		sprintf_s(dllBuffer, "%s\\%s", Path, Module);

	const SIZE_T writeLen = strlen(dllBuffer) + 1;
	SIZE_T bytesWritten = 0;
	if (!WriteProcessMemory(ProcessHandle, memory, (LPVOID)dllBuffer, writeLen, &bytesWritten) ||
		bytesWritten != writeLen)
	{
		printf("Unable to write DLL path to child process (Win32 %lu)\n", GetLastError());
		VirtualFreeEx(ProcessHandle, memory, 0, MEM_RELEASE);
		return nullptr;
	}

	LPVOID loadLibrary = GetLoadLibraryAddr();
	if (!loadLibrary)
	{
		printf("Unable to resolve LoadLibraryA (Win32 %lu)\n", GetLastError());
		VirtualFreeEx(ProcessHandle, memory, 0, MEM_RELEASE);
		return nullptr;
	}

	// Execute LoadLibrary (thread is suspended)
	HANDLE remoteThread = CreateRemoteThread(ProcessHandle, nullptr, 0, (LPTHREAD_START_ROUTINE)loadLibrary, memory, CREATE_SUSPENDED, nullptr);

	if (!remoteThread)
	{
		printf("Unable to create remote thread (Win32 %lu)\n", GetLastError());
		VirtualFreeEx(ProcessHandle, memory, 0, MEM_RELEASE);
		return nullptr;
	}

	return remoteThread;
}