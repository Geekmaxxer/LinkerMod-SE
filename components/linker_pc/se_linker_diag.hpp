#pragma once

#include <Windows.h>

void SE_LinkerDiag_Install();
void SE_LinkerDiag_PrintSummary();
LONG WINAPI SE_LinkerDiag_UnhandledExceptionFilter(PEXCEPTION_POINTERS excInfo);
