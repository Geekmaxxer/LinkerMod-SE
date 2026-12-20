#include "stdafx.h"
#include "se_linker_diag.hpp"

#include "../se_core/se_executable.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_version.hpp"

#include <DbgHelp.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "Dbghelp.lib")

namespace {

constexpr std::uintptr_t kAddrFS_FOpenFile  = 0x004C9280u;
constexpr std::uintptr_t kAddrCom_Error     = 0x00416810u;
constexpr std::uintptr_t kAddrCom_PrintErr  = 0x00416B30u;
constexpr std::uintptr_t kAddrAssetCount    = 0x01094200u;
constexpr std::uint32_t  kMaxAssetCount     = 65536u;

using FS_FOpenFile_fn_t = int(__cdecl*)(const char* qpath, int* fileHandle);
using Com_Error_fn_t = void(__cdecl*)(int code, const char* fmt, ...);
using Com_PrintError_fn_t = void(__cdecl*)(int channel, const char* fmt, ...);

FS_FOpenFile_fn_t   FS_FOpenFile_o   = nullptr;
Com_Error_fn_t      Com_Error_o      = nullptr;
Com_PrintError_fn_t Com_PrintError_o = nullptr;

struct ErrorSummaryEntry {
    std::uint32_t count = 0u;
    std::string activeCsv;
    std::string lastFile;
};

std::mutex g_diagMutex;
std::string g_activeCsv = "<none>";
std::string g_lastFile = "<none>";
std::array<std::string, 8> g_recentFiles{};
std::size_t g_recentIdx = 0u;
std::unordered_map<std::string, ErrorSummaryEntry> g_dedupErrors;
std::vector<std::string> g_dedupOrder;
std::uint32_t g_suppressedDuplicates = 0u;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_summaryPrinted{false};

std::uint32_t ReadLinkedAssetCountSafe() {
    __try {
        return *reinterpret_cast<const std::uint32_t*>(kAddrAssetCount);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0u;
    }
}

bool ContainsAsciiICase(const std::string& hay, const char* needle) {
    if (!needle || !needle[0]) return false;
    const std::size_t nlen = std::strlen(needle);
    if (hay.size() < nlen) return false;
    for (std::size_t i = 0; i + nlen <= hay.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0; j < nlen; ++j) {
            unsigned char a = static_cast<unsigned char>(hay[i + j]);
            unsigned char b = static_cast<unsigned char>(needle[j]);
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
            if (a != b) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

std::string TrimEnd(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    return s;
}

int __cdecl hk_FS_FOpenFile(const char* qpath, int* fileHandle) {
    if (qpath && qpath[0]) {
        std::lock_guard<std::mutex> lock(g_diagMutex);
        std::string s(qpath);
        g_lastFile = s;
        g_recentFiles[g_recentIdx % g_recentFiles.size()] = s;
        ++g_recentIdx;
        if (ContainsAsciiICase(s, ".csv") || ContainsAsciiICase(s, "zone_source")) {
            g_activeCsv = s;
        }
    }
    return FS_FOpenFile_o(qpath, fileHandle);
}

void __cdecl hk_Com_PrintError(int channel, const char* fmt, ...) {
    char buf[2048]{};
    va_list va;
    va_start(va, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt ? fmt : "", va);
    va_end(va);

    const std::string trimmed = TrimEnd(buf);
    bool suppress = false;

    // Extract source CSV path if present in linker_pc's own error text
    // ("... found in source file '../zone_source/foo.csv'").
    std::string extractedCsv;
    {
        const std::size_t pos = trimmed.find("found in source file '");
        if (pos != std::string::npos) {
            const std::size_t start = pos + 22u;
            const std::size_t end = trimmed.find('\'', start);
            if (end != std::string::npos && end > start) {
                extractedCsv = trimmed.substr(start, end - start);
            }
        }
    }

    if (!trimmed.empty() && (
            ContainsAsciiICase(trimmed, "could not load") ||
            ContainsAsciiICase(trimmed, "couldn't load") ||
            ContainsAsciiICase(trimmed, "could not open") ||
            ContainsAsciiICase(trimmed, "failed loading") ||
            ContainsAsciiICase(trimmed, "not found") ||
            ContainsAsciiICase(trimmed, "missing") ||
            ContainsAsciiICase(trimmed, "failed to open"))) {
        std::lock_guard<std::mutex> lock(g_diagMutex);
        if (!extractedCsv.empty()) {
            g_activeCsv = extractedCsv;
        }
        auto it = g_dedupErrors.find(trimmed);
        if (it == g_dedupErrors.end()) {
            ErrorSummaryEntry e{};
            e.count = 1u;
            e.activeCsv = !extractedCsv.empty() ? extractedCsv : g_activeCsv;
            e.lastFile = g_lastFile;
            g_dedupErrors.emplace(trimmed, std::move(e));
            g_dedupOrder.push_back(trimmed);
        } else {
            ++it->second.count;
            ++g_suppressedDuplicates;
            suppress = true;
        }
    }

    if (!suppress && Com_PrintError_o) {
        Com_PrintError_o(channel, "%s", buf);
    }
}

void __cdecl hk_Com_Error(int code, const char* fmt, ...) {
    char buf[2048]{};
    va_list va;
    va_start(va, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt ? fmt : "", va);
    va_end(va);

    std::string csvCopy, fileCopy;
    {
        std::lock_guard<std::mutex> lock(g_diagMutex);
        csvCopy = g_activeCsv;
        fileCopy = g_lastFile;
    }
    const std::uint32_t linked = ReadLinkedAssetCountSafe();
    printf("[LinkerMod-SE] Com_Error context: code=%d linked_assets=%u/%u active_csv='%s' last_file='%s'\n",
           code, linked, kMaxAssetCount, csvCopy.c_str(), fileCopy.c_str());
    SE_LinkerDiag_PrintSummary();

    if (Com_Error_o) {
        Com_Error_o(code, "%s", buf);
    }
}

void FormatModuleAddress(std::uintptr_t addr, char* out, std::size_t outLen) {
    HMODULE hMod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(addr), &hMod) && hMod) {
        char modPath[MAX_PATH]{};
        if (GetModuleFileNameA(hMod, modPath, MAX_PATH) > 0) {
            const char* base = std::strrchr(modPath, '\\');
            base = base ? (base + 1) : modPath;
            const auto off = addr - reinterpret_cast<std::uintptr_t>(hMod);
            std::snprintf(out, outLen, "%s+0x%X", base, static_cast<unsigned int>(off));
            return;
        }
    }
    std::snprintf(out, outLen, "0x%08X", static_cast<unsigned int>(addr));
}

void InitActiveCsvFromCommandLine() {
    const char* cmd = GetCommandLineA();
    if (!cmd || !cmd[0]) return;
    std::vector<std::string> tokens;
    const char* p = cmd;
    while (*p) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        std::string tok;
        if (*p == '"') {
            ++p;
            while (*p && *p != '"') tok.push_back(*p++);
            if (*p == '"') ++p;
        } else {
            while (*p && *p != ' ' && *p != '\t') tok.push_back(*p++);
        }
        if (!tok.empty()) tokens.push_back(std::move(tok));
    }
    // Last non-flag argument after executable name is the zone name.
    for (std::size_t i = tokens.size(); i > 1u; --i) {
        const std::string& t = tokens[i - 1u];
        if (t.empty() || t[0] == '-') continue;
        // Skip argument values of -language / -moddir
        if (i >= 3u) {
            const std::string& prev = tokens[i - 2u];
            if (_stricmp(prev.c_str(), "-language") == 0 || _stricmp(prev.c_str(), "-moddir") == 0) {
                continue;
            }
        }
        std::lock_guard<std::mutex> lock(g_diagMutex);
        g_activeCsv = "../zone_source/" + t + ".csv";
        break;
    }
}

} // namespace

void SE_LinkerDiag_Install() {
    if (g_installed.exchange(true)) return;
    InitActiveCsvFromCommandLine();

    const auto& id = se::VerifyCurrentExecutable();
    printf("[LinkerMod-SE] linker_pc v%s verified=%d sha256=%s\n",
           LMSE_VERSION_STRING, id.is_supported_linker ? 1 : 0, id.sha256.c_str());

    if (!id.is_supported_linker) {
        printf("[LinkerMod-SE] WARN: unrecognized linker_pc.exe SHA-256; skipping SE diagnostic detours (fail-closed)\n");
        return;
    }

    auto& guard = se::GlobalPatchGuard();

    static constexpr std::uint8_t kExpFOpen[12]     = {0x55, 0x8B, 0xEC, 0xC7, 0x05, 0xF8, 0x64, 0x1C, 0x01, 0x01, 0x00, 0x00};
    static constexpr std::uint8_t kExpPrintErr[12]  = {0x55, 0x8B, 0xEC, 0x6A, 0xFF, 0x68, 0x3B, 0x7C, 0x51, 0x00, 0x64, 0xA1};
    static constexpr std::uint8_t kExpComError[12]  = {0x55, 0x8B, 0xEC, 0x6A, 0xFF, 0x68, 0xFB, 0x7B, 0x51, 0x00, 0x64, 0xA1};

    const bool ok1 = guard.VerifyAndDetour("linker_FS_FOpenFile", kAddrFS_FOpenFile, kExpFOpen, sizeof(kExpFOpen),
        reinterpret_cast<void*>(&hk_FS_FOpenFile), reinterpret_cast<void**>(&FS_FOpenFile_o));
    const bool ok2 = guard.VerifyAndDetour("linker_Com_PrintError", kAddrCom_PrintErr, kExpPrintErr, sizeof(kExpPrintErr),
        reinterpret_cast<void*>(&hk_Com_PrintError), reinterpret_cast<void**>(&Com_PrintError_o));
    const bool ok3 = guard.VerifyAndDetour("linker_Com_Error", kAddrCom_Error, kExpComError, sizeof(kExpComError),
        reinterpret_cast<void*>(&hk_Com_Error), reinterpret_cast<void**>(&Com_Error_o));

    printf("[LinkerMod-SE] linker_pc hooks installed fopen=%d printerr=%d com_error=%d asset_cap=%u\n",
           ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, kMaxAssetCount);

    std::atexit(&SE_LinkerDiag_PrintSummary);
}

void SE_LinkerDiag_PrintSummary() {
    if (g_summaryPrinted.exchange(true)) return;

    std::lock_guard<std::mutex> lock(g_diagMutex);
    const std::uint32_t linked = ReadLinkedAssetCountSafe();
    printf("[LinkerMod-SE] Link summary: linked_assets=%u/%u unique_errors=%u duplicate_suppressed=%u active_csv='%s'\n",
           linked, kMaxAssetCount,
           static_cast<unsigned int>(g_dedupOrder.size()),
           g_suppressedDuplicates,
           g_activeCsv.c_str());

    if (!g_dedupOrder.empty()) {
        printf("[LinkerMod-SE] Deduplicated missing/error asset summary (%u unique):\n",
               static_cast<unsigned int>(g_dedupOrder.size()));
        for (const auto& msg : g_dedupOrder) {
            const auto& e = g_dedupErrors[msg];
            printf("  [x%u] %s (csv=%s)\n", e.count, msg.c_str(), e.activeCsv.c_str());
        }
    }
}

LONG WINAPI SE_LinkerDiag_UnhandledExceptionFilter(PEXCEPTION_POINTERS excInfo) {
    const DWORD excCode = excInfo && excInfo->ExceptionRecord ? excInfo->ExceptionRecord->ExceptionCode : 0u;
    const std::uintptr_t eip = excInfo && excInfo->ContextRecord ? static_cast<std::uintptr_t>(excInfo->ContextRecord->Eip) : 0u;

    char modEip[128]{};
    FormatModuleAddress(eip, modEip, sizeof(modEip));

    std::string csvCopy, fileCopy;
    std::array<std::string, 8> recentCopy{};
    {
        std::lock_guard<std::mutex> lock(g_diagMutex);
        csvCopy = g_activeCsv;
        fileCopy = g_lastFile;
        recentCopy = g_recentFiles;
    }
    const std::uint32_t linked = ReadLinkedAssetCountSafe();

    std::string report;
    char line[512]{};
    std::snprintf(line, sizeof(line),
                  "\n\n=== LinkerMod-SE linker_pc Crash Report ===\n"
                  "Exception Code: 0x%08X\n"
                  "Faulting Address: 0x%08X (%s)\n"
                  "Linked Assets: %u / %u\n"
                  "Active CSV: %s\n"
                  "Last Opened File: %s\n",
                  static_cast<unsigned int>(excCode),
                  static_cast<unsigned int>(eip), modEip,
                  linked, kMaxAssetCount,
                  csvCopy.c_str(), fileCopy.c_str());
    report.append(line);

    report.append("Recent Opened Files:\n");
    for (const auto& rf : recentCopy) {
        if (!rf.empty()) {
            report.append("  - ").append(rf).append("\n");
        }
    }

    // Stack backtrace
    void* frames[24]{};
    const USHORT nFrames = CaptureStackBackTrace(0, 24, frames, nullptr);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    const bool symOk = (SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE);
    report.append("Native Stack:\n");
    for (USHORT i = 0; i < nFrames; ++i) {
        char mBuf[128]{};
        FormatModuleAddress(reinterpret_cast<std::uintptr_t>(frames[i]), mBuf, sizeof(mBuf));
        if (symOk) {
            alignas(SYMBOL_INFO) char symBuf[sizeof(SYMBOL_INFO) + 256]{};
            auto* sym = reinterpret_cast<SYMBOL_INFO*>(symBuf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 255;
            DWORD64 disp = 0;
            if (SymFromAddr(GetCurrentProcess(), reinterpret_cast<DWORD64>(frames[i]), &disp, sym)) {
                std::snprintf(line, sizeof(line), "  #%02u %s (%s+0x%llX)\n",
                              static_cast<unsigned int>(i), mBuf, sym->Name, static_cast<unsigned long long>(disp));
                report.append(line);
                continue;
            }
        }
        std::snprintf(line, sizeof(line), "  #%02u %s\n", static_cast<unsigned int>(i), mBuf);
        report.append(line);
    }

    printf("%s\n", report.c_str());

    // Persist report + minidump under logs/crashes/ relative to exe parent
    char exePath[MAX_PATH]{};
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
        std::error_code ec;
        std::filesystem::path root = std::filesystem::path(exePath).parent_path();
        if (root.filename() == "bin" || root.filename() == "BIN") {
            root = root.parent_path();
        }
        const auto crashDir = root / "logs" / "crashes";
        std::filesystem::create_directories(crashDir, ec);

        std::time_t now = std::time(nullptr);
        std::tm tmBuf{};
        localtime_s(&tmBuf, &now);
        char stamp[64]{};
        std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmBuf);

        const auto txtPath = crashDir / (std::string("linker_pc_crash_") + stamp + ".txt");
        std::ofstream ofs(txtPath, std::ios::binary);
        if (ofs.is_open()) {
            ofs << report;
        }

        const auto dmpPath = crashDir / (std::string("linker_pc_crash_") + stamp + ".dmp");
        HANDLE hFile = CreateFileA(dmpPath.string().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION mei{};
            mei.ThreadId = GetCurrentThreadId();
            mei.ExceptionPointers = excInfo;
            mei.ClientPointers = FALSE;
            MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hFile, MiniDumpNormal, &mei, nullptr, nullptr);
            CloseHandle(hFile);
        }
    }

    return EXCEPTION_CONTINUE_SEARCH;
}
