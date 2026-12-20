#pragma once

#include "cscr_main.h"

#include <cstdint>
#include <string>

struct SE_CodePosOrigin {
    bool resolved = false;
    std::string file;
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    std::uint32_t offset = 0;
};

SE_CodePosOrigin SE_ResolveCodePos(scriptInstance_t inst, const char* codePos);
std::string SE_FormatOrigin(const SE_CodePosOrigin& origin);
std::string SE_BuildCrashVmStackReport();

void SE_DumpActiveThreadsConsole(scriptInstance_t inst, unsigned int maxCount);
void SE_Builtin_DumpActiveThreads(scriptInstance_t inst, unsigned int maxCount);
void SE_Builtin_PrintStackTrace(scriptInstance_t inst);
void SE_Builtin_GetVMStats(scriptInstance_t inst);
