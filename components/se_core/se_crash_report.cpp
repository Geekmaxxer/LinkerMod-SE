#include "se_crash_report.hpp"
#include "se_core.hpp"
#include "se_executable.hpp"
#include "se_log.hpp"
#include "se_version.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#include <DbgHelp.h>
#endif

namespace se::crash {
namespace {

std::atomic<ContextSummaryProvider> g_context_provider{nullptr};
std::atomic<VmStackProvider> g_vm_stack_provider{nullptr};

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
std::string DescribeModuleOffset(std::uintptr_t addr) {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(addr), &mod) || !mod) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(addr));
        return buf;
    }
    char path[MAX_PATH]{};
    GetModuleFileNameA(mod, path, static_cast<DWORD>(std::size(path)));
    const char* base = std::strrchr(path, '\\');
    const char* name = base ? (base + 1) : path;
    const auto rva = addr - reinterpret_cast<std::uintptr_t>(mod);
    char buf[320]{};
    std::snprintf(buf, sizeof(buf), "%s+0x%X (0x%08X)",
                  name, static_cast<unsigned int>(rva), static_cast<unsigned int>(addr));
    return buf;
}

std::string MakeCrashStamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_local{};
    localtime_s(&tm_local, &t);
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d_%lu",
                  tm_local.tm_year + 1900, tm_local.tm_mon + 1, tm_local.tm_mday,
                  tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec,
                  static_cast<unsigned long>(GetCurrentProcessId()));
    return buf;
}
#endif

} // namespace

void SetGameContextProvider(ContextSummaryProvider fn) {
    g_context_provider.store(fn, std::memory_order_release);
}

void SetVmStackProvider(VmStackProvider fn) {
    g_vm_stack_provider.store(fn, std::memory_order_release);
}

std::string FormatRawStackWords(std::uint32_t esp, const std::uint32_t* words,
                                std::size_t word_count, bool complete) {
    std::ostringstream oss;
    char line[160]{};
    std::snprintf(line, sizeof(line), "Raw Fault Stack: ESP=0x%08X words=%u complete=%u\n",
                  esp, static_cast<unsigned int>(word_count), complete ? 1u : 0u);
    oss << line;
    if (!words || word_count == 0) return oss.str();

    for (std::size_t i = 0; i < word_count; i += 4) {
        std::snprintf(line, sizeof(line), "  raw[%02u]:", static_cast<unsigned int>(i));
        oss << line;
        for (std::size_t j = 0; j < 4 && (i + j) < word_count; ++j) {
            std::snprintf(line, sizeof(line), " %08X", words[i + j]);
            oss << line;
        }
        oss << '\n';
    }
    return oss.str();
}

const char* ExceptionCodeName(std::uint32_t code) {
    switch (code) {
    case 0xC0000005u: return "EXCEPTION_ACCESS_VIOLATION";
    case 0x80000002u: return "EXCEPTION_DATATYPE_MISALIGNMENT";
    case 0x80000003u: return "EXCEPTION_BREAKPOINT";
    case 0x80000004u: return "EXCEPTION_SINGLE_STEP";
    case 0xC000008Cu: return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
    case 0xC000008Du: return "EXCEPTION_FLT_DENORMAL_OPERAND";
    case 0xC000008Eu: return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
    case 0xC000008Fu: return "EXCEPTION_FLT_INEXACT_RESULT";
    case 0xC0000090u: return "EXCEPTION_FLT_INVALID_OPERATION";
    case 0xC0000091u: return "EXCEPTION_FLT_OVERFLOW";
    case 0xC0000092u: return "EXCEPTION_FLT_STACK_CHECK";
    case 0xC0000093u: return "EXCEPTION_FLT_UNDERFLOW";
    case 0xC0000094u: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
    case 0xC0000095u: return "EXCEPTION_INT_OVERFLOW";
    case 0xC0000096u: return "EXCEPTION_PRIV_INSTRUCTION";
    case 0xC0000006u: return "EXCEPTION_IN_PAGE_ERROR";
    case 0xC000001Du: return "EXCEPTION_ILLEGAL_INSTRUCTION";
    case 0xC0000025u: return "EXCEPTION_NONCONTINUABLE_EXCEPTION";
    case 0xC00000FDu: return "EXCEPTION_STACK_OVERFLOW";
    case 0xC0000026u: return "EXCEPTION_INVALID_DISPOSITION";
    case 0x80000001u: return "EXCEPTION_GUARD_PAGE";
    case 0xC0000008u: return "EXCEPTION_INVALID_HANDLE";
    default: return "UNKNOWN";
    }
}

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
void HandleUnhandledException(PEXCEPTION_POINTERS exception_info, HMODULE game_mod_module,
                              char* out_summary, std::size_t out_summary_size) {
    if (!exception_info || !exception_info->ExceptionRecord || !exception_info->ContextRecord) {
        return;
    }

    const DWORD code = exception_info->ExceptionRecord->ExceptionCode;
    const auto fault_addr = reinterpret_cast<std::uintptr_t>(exception_info->ExceptionRecord->ExceptionAddress);

    std::ostringstream report;
    report << "LinkerMod-SE Crash Report v" << LMSE_VERSION_STRING << "\n";
    report << "Exception: " << ExceptionCodeName(code) << " (0x" << std::hex << code << std::dec << ")\n";
    report << "Address:   " << DescribeModuleOffset(fault_addr) << "\n";
    report << "game_mod:  0x" << std::hex << reinterpret_cast<std::uintptr_t>(game_mod_module) << std::dec << "\n";
    report << "PID/TID:   " << GetCurrentProcessId() << " / " << GetCurrentThreadId() << "\n";

    const auto& exe_id = VerifyCurrentExecutable();
    report << "Binary:    " << exe_id.exe_path << " (sha256=" << exe_id.sha256
           << " verified=" << (exe_id.is_supported_blackops ? 1 : 0) << ")\n";

    if (auto ctx_fn = g_context_provider.load(std::memory_order_acquire)) {
        const std::string ctx_str = ctx_fn();
        if (!ctx_str.empty()) {
            report << "\nGame Context:\n" << ctx_str << "\n";
        }
    }

    CONTEXT ctx_copy = *exception_info->ContextRecord;
    char buf[256]{};
    if (ctx_copy.ContextFlags & CONTEXT_CONTROL) {
        std::snprintf(buf, sizeof(buf),
                      "\nRegisters:\n  EIP=%08X EBP=%08X ESP=%08X EFLAGS=%08X\n  CS=%04X SS=%04X\n",
                      ctx_copy.Eip, ctx_copy.Ebp, ctx_copy.Esp, ctx_copy.EFlags,
                      ctx_copy.SegCs, ctx_copy.SegSs);
        report << buf;
    }
    if (ctx_copy.ContextFlags & CONTEXT_INTEGER) {
        std::snprintf(buf, sizeof(buf),
                      "  EAX=%08X EBX=%08X ECX=%08X EDX=%08X\n  ESI=%08X EDI=%08X\n",
                      ctx_copy.Eax, ctx_copy.Ebx, ctx_copy.Ecx, ctx_copy.Edx,
                      ctx_copy.Esi, ctx_copy.Edi);
        report << buf;
    }

    // Capture raw fault stack BEFORE StackWalk64 mutates any context structure.
    if (ctx_copy.ContextFlags & CONTEXT_CONTROL) {
        std::uint32_t words[32]{};
        SIZE_T copied = 0;
        const BOOL ok = ReadProcessMemory(
            GetCurrentProcess(),
            reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(ctx_copy.Esp)),
            words, sizeof(words), &copied);
        report << "\n" << FormatRawStackWords(ctx_copy.Esp, words, copied / sizeof(std::uint32_t), ok != FALSE);
    }

    HMODULE dbg_help = LoadLibraryA("dbghelp.dll");
    std::filesystem::path crash_dir = se::GetGameRoot() / "logs" / "crashes";
    std::string stamp = MakeCrashStamp();

    if (dbg_help) {
        auto pStackWalk64 = reinterpret_cast<decltype(&StackWalk64)>(GetProcAddress(dbg_help, "StackWalk64"));
        auto pFuncAccess = reinterpret_cast<decltype(&SymFunctionTableAccess64)>(GetProcAddress(dbg_help, "SymFunctionTableAccess64"));
        auto pModBase = reinterpret_cast<decltype(&SymGetModuleBase64)>(GetProcAddress(dbg_help, "SymGetModuleBase64"));

        if (pStackWalk64 && pFuncAccess && pModBase) {
            report << "\nStack Trace:\n";
            STACKFRAME64 frame{};
            frame.AddrPC.Offset = ctx_copy.Eip;
            frame.AddrPC.Mode = AddrModeFlat;
            frame.AddrFrame.Offset = ctx_copy.Ebp;
            frame.AddrFrame.Mode = AddrModeFlat;
            frame.AddrStack.Offset = ctx_copy.Esp;
            frame.AddrStack.Mode = AddrModeFlat;

            for (int i = 0; i < 48; ++i) {
                if (!pStackWalk64(IMAGE_FILE_MACHINE_I386, GetCurrentProcess(), GetCurrentThread(),
                                  &frame, &ctx_copy, nullptr, pFuncAccess, pModBase, nullptr)) {
                    break;
                }
                if (frame.AddrPC.Offset == 0) break;
                const auto pc = static_cast<std::uintptr_t>(frame.AddrPC.Offset);
                std::snprintf(buf, sizeof(buf), "  frame[%02d]: %s (ret=0x%08X ebp=0x%08X esp=0x%08X)\n",
                              i, DescribeModuleOffset(pc).c_str(),
                              static_cast<unsigned int>(frame.AddrReturn.Offset),
                              static_cast<unsigned int>(frame.AddrFrame.Offset),
                              static_cast<unsigned int>(frame.AddrStack.Offset));
                report << buf;
            }
        }
    }

    if (auto vm_fn = g_vm_stack_provider.load(std::memory_order_acquire)) {
        const std::string vm_str = vm_fn();
        if (!vm_str.empty()) {
            report << "\nActive Script VM Stack:\n" << vm_str << "\n";
        }
    }

    // Flush the readable crash report to disk BEFORE MiniDumpWriteDump so we always
    // preserve the exact module+offset, registers, stack trace, and active VM stack
    // even if DbgHelp stalls or the process is terminated during minidump capture.
    const std::string full_text = report.str();
    {
        std::error_code ec;
        std::filesystem::create_directories(crash_dir, ec);
        const std::filesystem::path txt_path = crash_dir / ("crash_" + stamp + ".txt");
        std::ofstream out(txt_path, std::ios::out | std::ios::trunc);
        if (out.is_open()) {
            out << full_text;
            out.flush();
        }
        log::Error("crash", "unhandled exception %s at %s; report=%s",
                   ExceptionCodeName(code), DescribeModuleOffset(fault_addr).c_str(),
                   txt_path.string().c_str());
        log::Flush();
    }

    if (dbg_help && se::GetConfig().enable_crash_dumps) {
        auto pWriteDump = reinterpret_cast<decltype(&MiniDumpWriteDump)>(
            GetProcAddress(dbg_help, "MiniDumpWriteDump"));
        if (pWriteDump) {
            std::error_code ec;
            std::filesystem::create_directories(crash_dir, ec);
            const std::filesystem::path dmp_path = crash_dir / ("crash_" + stamp + ".dmp");
            HANDLE hFile = CreateFileW(dmp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei{};
                mei.ThreadId = GetCurrentThreadId();
                mei.ExceptionPointers = exception_info;
                mei.ClientPointers = FALSE;
                const BOOL wrote = pWriteDump(GetCurrentProcess(), GetCurrentProcessId(),
                                              hFile, MiniDumpNormal, &mei, nullptr, nullptr);
                CloseHandle(hFile);
                if (wrote) {
                    const std::filesystem::path txt_path = crash_dir / ("crash_" + stamp + ".txt");
                    std::ofstream out(txt_path, std::ios::out | std::ios::app);
                    if (out.is_open()) {
                        out << "\nMinidump: " << dmp_path.string() << " (ok)\n";
                        out.flush();
                    }
                }
            }
        }
    }

    if (out_summary && out_summary_size > 0) {
        std::snprintf(out_summary, out_summary_size, "%s", full_text.c_str());
    }
}
#endif

} // namespace se::crash
