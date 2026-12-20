#include "stdafx.h"
#include "../se_core/se_crash_report.hpp"
#include <DbgHelp.h>

static_assert(EXCEPTION_STACKTRACE_MAXFRAMECOUNT < 63, "EXCEPTION_STACKTRACE_MAXFRAMECOUNT must be less than 63 to support Windows XP");

char g_ExceptionStr[EXCEPTION_STR_MAXLEN];
HMODULE g_hModule = NULL;

void Patch_ExceptionFilter(void* ExceptionCallback_f, HMODULE hModule)
{
	PatchMemory(0x0050A7B0, (PBYTE)&ExceptionCallback_f, 4);
	g_hModule = hModule;
}

LONG WINAPI PrivateUnhandledExceptionFilter(PEXCEPTION_POINTERS ExceptionInfo)
{
	const char* localizedErr = Win_LocalizeRef("WIN_ERROR");

#if GM_USE_VERBOSE_EXCEPTION
	se::crash::HandleUnhandledException(ExceptionInfo, g_hModule, g_ExceptionStr, sizeof(g_ExceptionStr));
	if (g_ExceptionStr[0] == '\0')
	{
		sprintf_s(g_ExceptionStr, "%s\nException: %s\n",
			localizedErr,
			ExceptionCodeToString(ExceptionInfo->ExceptionRecord->ExceptionCode));
	}
#else
	se::crash::HandleUnhandledException(ExceptionInfo, g_hModule, nullptr, 0);
	sprintf_s(g_ExceptionStr, "%s", localizedErr);
#endif

	Com_Error(ERR_FATAL, g_ExceptionStr);
	return EXCEPTION_EXECUTE_HANDLER;
}

const char *ExceptionCodeToString(DWORD ExceptionCode)
{
	switch (ExceptionCode)
	{
	case EXCEPTION_ACCESS_VIOLATION:			return "EXCEPTION_ACCESS_VIOLATION";
	case EXCEPTION_DATATYPE_MISALIGNMENT:		return "EXCEPTION_DATATYPE_MISALIGNMENT";
	case EXCEPTION_BREAKPOINT:					return "EXCEPTION_BREAKPOINT";
	case EXCEPTION_SINGLE_STEP:					return "EXCEPTION_SINGLE_STEP";
	case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:		return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
	case EXCEPTION_FLT_DENORMAL_OPERAND:		return "EXCEPTION_FLT_DENORMAL_OPERAND";
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:			return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
	case EXCEPTION_FLT_INEXACT_RESULT:			return "EXCEPTION_FLT_INEXACT_RESULT";
	case EXCEPTION_FLT_INVALID_OPERATION:		return "EXCEPTION_FLT_INVALID_OPERATION";
	case EXCEPTION_FLT_OVERFLOW:				return "EXCEPTION_FLT_OVERFLOW";
	case EXCEPTION_FLT_STACK_CHECK:				return "EXCEPTION_FLT_STACK_CHECK";
	case EXCEPTION_FLT_UNDERFLOW:				return "EXCEPTION_FLT_UNDERFLOW";
	case EXCEPTION_INT_DIVIDE_BY_ZERO:			return "EXCEPTION_INT_DIVIDE_BY_ZERO";
	case EXCEPTION_INT_OVERFLOW:				return "EXCEPTION_INT_OVERFLOW";
	case EXCEPTION_PRIV_INSTRUCTION:			return "EXCEPTION_PRIV_INSTRUCTION";
	case EXCEPTION_IN_PAGE_ERROR:				return "EXCEPTION_IN_PAGE_ERROR";
	case EXCEPTION_ILLEGAL_INSTRUCTION:			return "EXCEPTION_ILLEGAL_INSTRUCTION";
	case EXCEPTION_NONCONTINUABLE_EXCEPTION:	return "EXCEPTION_NONCONTINUABLE_EXCEPTION";
	case EXCEPTION_STACK_OVERFLOW:				return "EXCEPTION_STACK_OVERFLOW";
	case EXCEPTION_INVALID_DISPOSITION:			return "EXCEPTION_INVALID_DISPOSITION";
	case EXCEPTION_GUARD_PAGE:					return "EXCEPTION_GUARD_PAGE";
	case EXCEPTION_INVALID_HANDLE:				return "EXCEPTION_INVALID_HANDLE";
	//case EXCEPTION_POSSIBLE_DEADLOCK:			return "EXCEPTION_POSSIBLE_DEADLOCK";
	}

	return "UNKNOWN";
}