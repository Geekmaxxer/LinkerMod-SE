#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace se::crash {

using ContextSummaryProvider = std::string(*)();
using VmStackProvider = std::string(*)();

void SetGameContextProvider(ContextSummaryProvider fn);
void SetVmStackProvider(VmStackProvider fn);

// Pure formatting helper (host-testable) for pre-StackWalk64 raw fault stack words.
std::string FormatRawStackWords(std::uint32_t esp, const std::uint32_t* words,
                                std::size_t word_count, bool complete);

const char* ExceptionCodeName(std::uint32_t code);

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
void HandleUnhandledException(PEXCEPTION_POINTERS exception_info, HMODULE game_mod_module,
                              char* out_summary, std::size_t out_summary_size);
#endif

} // namespace se::crash
