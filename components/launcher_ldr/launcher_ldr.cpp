#include "stdafx.h"

//
// COMMAND LINE: launcher_ldr DLL EXE ARGUMENTS
//

char g_Directory[MAX_PATH];
char g_ExeDirectory[MAX_PATH];
char g_CommandLine[8192];

HANDLE InjectDll(HANDLE ProcessHandle, const char *Path, const char *Module);

bool StrDel(char* Source, char* Needle, char StopAt)
{
	// Find the location in the string first
	char* loc = strstr(Source, Needle);

	if (!loc)
		return false;

	// "Delete" the word by shifting it over
	int needleLen = strlen(Needle);

	memcpy(loc, loc + needleLen, strlen(loc) - needleLen + 1);

	return true;
}

int StrContainsChar(char* str, char c)
{
	int len = strlen(str);
	for(int i = 0; i < len; i++)
	{
		if(str[i] == c)
			return i;
	}

	return -1;
}

static bool IsAbsolutePath(const char* path)
{
	if (!path || !path[0])
		return false;
	if ((path[0] == '\\' && path[1] == '\\') || (path[0] == '/' && path[1] == '/'))
		return true;
	return path[1] == ':';
}

void FixCommandLine(int argc, char *argv[])
{
	// Get the current directory
	GetCurrentDirectoryA(ARRAYSIZE(g_Directory), g_Directory);

	// Skip the first argument, but add the rest
	if (IsAbsolutePath(argv[2]))
	{
		sprintf_s(g_CommandLine, "\"%s\"", argv[2]);
	}
	else
	{
		strcpy_s(g_CommandLine, "\"");
		strcat_s(g_CommandLine, g_Directory);
		strcat_s(g_CommandLine, "\\");
		strcat_s(g_CommandLine, argv[2]);
		strcat_s(g_CommandLine, "\"");
	}

	for(int i = 3; i < argc; i++)
	{
		strcat_s(g_CommandLine, " ");

		// Fix for arguments in quotes being split into multiple args
		char buf[8192];
		if(StrContainsChar(argv[i], ' ') != -1)
		{
			strcpy_s(buf,"");
			strcat_s(buf,"\"");
			strcat_s(buf,argv[i]);
			strcat_s(buf,"\"");
		}
		else
		{
			strcpy_s(buf,argv[i]);
		}

		strcat_s(g_CommandLine, buf);
	}

	// If this is Black Ops, fix the fs_game variable
	if (strstr(g_CommandLine, "BlackOps"))
	{
		StrDel(g_CommandLine, "+set fs_game raw", '\0');

		if (StrDel(g_CommandLine, "+set fs_game dev ", '\0'))
			strcat_s(g_CommandLine, " +set fs_game raw");
	}
}

void FixDirectory(int argc, char *argv[])
{
	// Get the current directory to resolve relative paths
	char temp[MAX_PATH];
	if (IsAbsolutePath(argv[2]))
		strcpy_s(temp, argv[2]);
	else
		sprintf_s(temp, "%s\\%s", g_Directory, argv[2]);

	char *filePart = nullptr;
	GetFullPathNameA(temp, ARRAYSIZE(g_ExeDirectory), g_ExeDirectory, &filePart);

	// Trim off the file name part
	if (filePart)
		*filePart = '\0';
}

void OnErrorOccurred(const char* error, ...)
{
	va_list varargs;
	va_start(varargs, error);
	vprintf(error, varargs);
	va_end(varargs);
	// Never block headless/batch runs with _getch().
}

int main(int argc, char *argv[])
{
	// Disable STDOUT buffering
	setvbuf(stdout, nullptr, _IONBF, 0);

	if (argc < 3)
	{
		OnErrorOccurred("USAGE: launcher_ldr <DLL> <EXE> <ARGUMENTS>\n");
		return 2;
	}

	PROCESS_INFORMATION processInfo;
	memset(&processInfo, 0, sizeof(PROCESS_INFORMATION));

	STARTUPINFOA startupInfo;
	memset(&startupInfo, 0, sizeof(STARTUPINFOA));
	startupInfo.cb = sizeof(STARTUPINFOA);

	// Call the real process
	FixCommandLine(argc, argv);
	FixDirectory(argc, argv);

	if (!CreateProcessA(nullptr, g_CommandLine, nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, g_ExeDirectory, &startupInfo, &processInfo))
	{
		DWORD createError = GetLastError();
		OnErrorOccurred("Failed to create '%s' process (Win32 %lu); cwd='%s'; exedir='%s'; command='%s'\n",
			argv[2], createError, g_Directory, g_ExeDirectory, g_CommandLine);
		return static_cast<int>(createError);
	}

	// Inject the DLL
	HANDLE injectThread = InjectDll(processInfo.hProcess, g_Directory, argv[1]);

	if (!injectThread)
	{
		OnErrorOccurred("DLL injection failed\n");
		TerminateProcess(processInfo.hProcess, ERROR_DLL_INIT_FAILED);
		CloseHandle(processInfo.hThread);
		CloseHandle(processInfo.hProcess);
		return 1;
	}

	// Resume injection thread, wait up to 30s, then verify LoadLibraryA return value
	if (ResumeThread(injectThread) == static_cast<DWORD>(-1))
	{
		OnErrorOccurred("Unable to resume DLL injection thread (Win32 %lu)\n", GetLastError());
		TerminateProcess(processInfo.hProcess, ERROR_DLL_INIT_FAILED);
		CloseHandle(injectThread);
		CloseHandle(processInfo.hThread);
		CloseHandle(processInfo.hProcess);
		return 1;
	}

	const DWORD injectWait = WaitForSingleObject(injectThread, 30000);
	if (injectWait != WAIT_OBJECT_0)
	{
		OnErrorOccurred("DLL initialization did not finish within 30000 ms (wait=%lu, Win32 %lu)\n",
			injectWait, GetLastError());
		TerminateProcess(processInfo.hProcess, ERROR_DLL_INIT_FAILED);
		CloseHandle(injectThread);
		CloseHandle(processInfo.hThread);
		CloseHandle(processInfo.hProcess);
		return 1;
	}

	DWORD moduleHandle = 0;
	if (!GetExitCodeThread(injectThread, &moduleHandle) || moduleHandle == 0)
	{
		OnErrorOccurred("LoadLibraryA failed to initialize '%s' (Win32 %lu)\n", argv[1], GetLastError());
		TerminateProcess(processInfo.hProcess, ERROR_DLL_INIT_FAILED);
		CloseHandle(injectThread);
		CloseHandle(processInfo.hThread);
		CloseHandle(processInfo.hProcess);
		return 1;
	}

	if (ResumeThread(processInfo.hThread) == static_cast<DWORD>(-1))
	{
		OnErrorOccurred("Unable to resume target process after injection (Win32 %lu)\n", GetLastError());
		TerminateProcess(processInfo.hProcess, ERROR_DLL_INIT_FAILED);
		CloseHandle(injectThread);
		CloseHandle(processInfo.hThread);
		CloseHandle(processInfo.hProcess);
		return 1;
	}

	CloseHandle(processInfo.hThread);
	CloseHandle(injectThread);

	// Clear the console window, we are finished with it
	FreeConsole();

	// Wait until it exits
	WaitForSingleObject(processInfo.hProcess, INFINITE);

	// Determine the real process exit code
	DWORD exitCode = 0;
	GetExitCodeProcess(processInfo.hProcess, &exitCode);

	CloseHandle(processInfo.hProcess);

	// Send the exit code to the caller
	ExitProcess(exitCode);
	return static_cast<int>(exitCode);
}
