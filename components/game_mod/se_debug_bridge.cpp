#include "stdafx.h"
#include "se_debug_bridge.hpp"
#include "se_plugin_bridge.hpp"
#include "se_prof_snap_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_vm_provenance.hpp"

#include "../se_core/se_compiler_arena.hpp"
#include "../se_core/se_core.hpp"
#include "../se_core/se_debugger.hpp"
#include "../se_core/se_hotreload.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_manifest.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_pools.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <intrin.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// =========================================================================
// Verified Retail BlackOps.exe Addresses & Types (0x00400000)
// =========================================================================

using Scr_LoadScript_t        = unsigned int(__cdecl*)(scriptInstance_t inst, const char* filename);
using Scr_EndLoadScripts_t    = void(__cdecl*)(scriptInstance_t inst);
using Scr_AllocObject_t       = unsigned int(__cdecl*)(scriptInstance_t inst);
using ClearObject_t           = void(__cdecl*)(scriptInstance_t inst, unsigned int id);
using RemoveRefToObject_t     = void(__cdecl*)(scriptInstance_t inst, unsigned int id);
using TempMemoryReset_t       = void(__cdecl*)(void* hunkUser);
using TempMallocAlignStrict_t = char*(__cdecl*)(int len);
using Com_PrintMessageSink_t  = void(__cdecl*)(int channel, char* msg, int flags);
using Sys_EnterCriticalSection_t = void(__cdecl*)(int critSect);
using Sys_LeaveCriticalSection_t = void(__cdecl*)(int critSect);
using DB_GetAllXAssetOfType_t    = int(__cdecl*)(int type, void* assets);

const auto kScr_AllocObject            = reinterpret_cast<Scr_AllocObject_t>(0x00438800u);
const auto kClearObject                = reinterpret_cast<ClearObject_t>(0x00603EA0u);
const auto kRemoveRefToObject          = reinterpret_cast<RemoveRefToObject_t>(0x005517B0u);
const auto kTempMemoryReset            = reinterpret_cast<TempMemoryReset_t>(0x004458B0u);
const auto kTempMallocAlignStrict      = reinterpret_cast<TempMallocAlignStrict_t>(0x00489170u);
const auto kSys_EnterCriticalSection   = reinterpret_cast<Sys_EnterCriticalSection_t>(0x005FEA60u);
const auto kSys_LeaveCriticalSection   = reinterpret_cast<Sys_LeaveCriticalSection_t>(0x0056D400u);
const auto kDB_GetAllXAssetOfType      = reinterpret_cast<DB_GetAllXAssetOfType_t>(0x0055F740u);

constexpr int kCritSect_DB = 0x46;
constexpr int kCritSect_SL = 0x1B;

constexpr std::uintptr_t kScrCompilePubBaseAddr   = 0x030257B0u;
constexpr std::size_t    kScrCompilePubStride     = 0x21038u; // 135224 = 33806 * 4
constexpr std::uintptr_t kScrVarGlobAddr          = 0x032C8580u;
constexpr std::uintptr_t kScrParserGlobAddr       = 0x03268380u;
constexpr std::uintptr_t kScrParserPubAddr        = 0x032683ECu;

constexpr std::uintptr_t kSvStateAddr             = 0x027F7688u;
constexpr std::uintptr_t kSvRestartPendingAddr    = 0x027F7064u;
constexpr std::uintptr_t kComErrorEnteredAddr     = 0x024817B0u;
constexpr std::uintptr_t kSvConfigstringsAddr     = 0x027F7EB6u;
constexpr int            kMaxConfigstrings        = 0xC28;
constexpr std::uintptr_t kLevelNumEntitiesAddr    = 0x01C0314Cu;
constexpr std::uintptr_t kGEntitiesBaseAddr       = 0x01A796F8u;
constexpr std::size_t    kGEntityStride           = 0x34Cu;
constexpr std::uintptr_t kEntryPoolUsedAddr       = 0x010C7064u;
constexpr std::uintptr_t kEntryPoolPeakAddr       = 0x010C7060u;
constexpr std::uintptr_t kScrStringGlobAddr       = 0x00B85080u;
constexpr std::uintptr_t kPMemLowPosAddr          = 0x0273E3F0u;
constexpr std::uintptr_t kPMemHighPosAddr         = 0x0273E4FCu;
constexpr std::uintptr_t kPMemTotalSizeAddr       = 0x0273E600u;
constexpr std::uintptr_t kPMemInitializedAddr     = 0x0273E608u;
constexpr std::uintptr_t kClsStateAddr            = 0x02910164u;
constexpr std::uintptr_t kCgArrayPtrAddr          = 0x02FF5354u;
constexpr std::uintptr_t kExeTlsIndexAddr         = 0x03956508u;

Scr_LoadScript_t       Scr_LoadScript_o       = nullptr;
Scr_EndLoadScripts_t   Scr_EndLoadScripts_o   = nullptr;
void*                  CompileError1_o        = nullptr;
void*                  CompileError2_o        = nullptr;
void*                  Com_Error_o            = nullptr;
Com_PrintMessageSink_t Com_PrintMessageSink_o = nullptr;

se::PatchGuard g_debugPatchGuard;
bool g_debugHooksInstalled = false;
bool g_debugCommandsRegistered = false;
bool g_helpersVerified = false;
bool g_hotreloadErrorTrapReady = false;
cmd_function_s g_cmdReloadScript{};

std::atomic<float> g_debugSmoothedFps{0.0f};

// =========================================================================
// Memory Readability & String Safety Helpers
// =========================================================================

bool IsReadableRange(const void* ptr, std::size_t bytes) {
    if (!ptr || bytes == 0) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(ptr, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
    const auto end = base + mbi.RegionSize;
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    return (addr >= base) && (addr + bytes >= addr) && (addr + bytes <= end);
}

bool IsLikelyCString(const char* p) {
    if (!p || reinterpret_cast<std::uintptr_t>(p) < 0x10000u) return false;
    if (!IsReadableRange(p, 1u)) return false;
    for (std::size_t i = 0; i < 256u; ++i) {
        if (!IsReadableRange(p + i, 1u)) return false;
        const unsigned char c = static_cast<unsigned char>(p[i]);
        if (c == '\0') return i > 0u;
        if (c < 0x09u || (c > 0x0Du && c < 0x20u) || c >= 0x7Fu) return false;
    }
    return true;
}

void CopyTruncated(char* dst, std::size_t cap, const char* src) {
    if (!dst || cap == 0u) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    std::size_t n = std::strlen(src);
    if (n >= cap) n = cap - 1u;
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

std::filesystem::path ResolveActiveModDir(std::string& outFsGame) {
    outFsGame.clear();
    if (fs_gameDirVar && fs_gameDirVar->current.string && *fs_gameDirVar->current.string) {
        outFsGame = fs_gameDirVar->current.string;
    } else if (!se::manifest::GetActiveManifest().fs_game.empty()) {
        outFsGame = se::manifest::GetActiveManifest().fs_game;
    }
    if (outFsGame.empty()) return {};

    std::filesystem::path baseRoot = se::GetGameRoot();
    if (const char* home = Dvar_GetString("fs_homepath"); home && *home) {
        std::filesystem::path hp(home);
        std::error_code ec;
        if (std::filesystem::exists(hp / outFsGame, ec)) {
            baseRoot = hp;
        }
    }
    return baseRoot / outFsGame;
}

// =========================================================================
// Hot-Reload Compile-Error Trap (Zero-Overhead Naked Pass-Through)
// =========================================================================

struct HotReloadTrapContext {
    bool active = false;
    std::jmp_buf env{};
    char error_msg[512]{};
};

thread_local HotReloadTrapContext g_tlsHotReloadTrap{};
thread_local bool g_tlsInHotReload = false;

extern "C" volatile std::uint8_t g_se_hotreload_trap_active = 0u;

void FormatErrorSafeSeh(char* outBuf, std::size_t outCap, const char* fmt, va_list args) {
    if (!outBuf || outCap == 0u) return;
    outBuf[0] = '\0';
    __try {
        if (fmt && IsLikelyCString(fmt)) {
            std::vsnprintf(outBuf, outCap, fmt, args);
            outBuf[outCap - 1u] = '\0';
        } else {
            CopyTruncated(outBuf, outCap, "script compile error");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        CopyTruncated(outBuf, outCap, "script compile error (format exception)");
    }
}

void FormatErrorFromStackSeh(char* outBuf, std::size_t outCap, const std::uintptr_t* stackArgs) {
    if (!outBuf || outCap == 0u) return;
    outBuf[0] = '\0';
    __try {
        // Check 3-arg signature (inst, pos, fmt, ...) first, then 2-arg (pos, fmt, ...)
        const char* fmt3 = reinterpret_cast<const char*>(stackArgs[2]);
        const char* fmt2 = reinterpret_cast<const char*>(stackArgs[1]);
        if (IsLikelyCString(fmt3)) {
            va_list ap = reinterpret_cast<va_list>(const_cast<std::uintptr_t*>(stackArgs + 3));
            std::vsnprintf(outBuf, outCap, fmt3, ap);
            outBuf[outCap - 1u] = '\0';
        } else if (IsLikelyCString(fmt2)) {
            va_list ap = reinterpret_cast<va_list>(const_cast<std::uintptr_t*>(stackArgs + 2));
            std::vsnprintf(outBuf, outCap, fmt2, ap);
            outBuf[outCap - 1u] = '\0';
        } else {
            CopyTruncated(outBuf, outCap, "script compile error");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        CopyTruncated(outBuf, outCap, "script compile error (stack exception)");
    }
}

extern "C" void __cdecl SE_HotReloadTrapComError(int code, const char* fmt, va_list args) {
    (void)code;
    if (!g_tlsHotReloadTrap.active) {
        return;
    }
    FormatErrorSafeSeh(g_tlsHotReloadTrap.error_msg, sizeof(g_tlsHotReloadTrap.error_msg), fmt, args);
    g_tlsHotReloadTrap.active = false;
    std::longjmp(g_tlsHotReloadTrap.env, 1);
}

extern "C" void __cdecl SE_HotReloadTrapCompileError(const std::uintptr_t* stackArgs) {
    if (!g_tlsHotReloadTrap.active) {
        return;
    }
    FormatErrorFromStackSeh(g_tlsHotReloadTrap.error_msg, sizeof(g_tlsHotReloadTrap.error_msg), stackArgs);
    g_tlsHotReloadTrap.active = false;
    std::longjmp(g_tlsHotReloadTrap.env, 1);
}

#if defined(_M_IX86)
void __declspec(naked) hk_Com_Error_Naked() {
    __asm {
        cmp byte ptr [g_se_hotreload_trap_active], 0
        jz pass_through
        lea eax, [esp + 12]
        push eax
        push dword ptr [esp + 12]
        push dword ptr [esp + 12]
        call SE_HotReloadTrapComError
        add esp, 12
    pass_through:
        jmp dword ptr [Com_Error_o]
    }
}

void __declspec(naked) hk_CompileError1_Naked() {
    __asm {
        cmp byte ptr [g_se_hotreload_trap_active], 0
        jz pass_through
        lea eax, [esp + 4]
        push eax
        call SE_HotReloadTrapCompileError
        add esp, 4
    pass_through:
        jmp dword ptr [CompileError1_o]
    }
}

void __declspec(naked) hk_CompileError2_Naked() {
    __asm {
        cmp byte ptr [g_se_hotreload_trap_active], 0
        jz pass_through
        lea eax, [esp + 4]
        push eax
        call SE_HotReloadTrapCompileError
        add esp, 4
    pass_through:
        jmp dword ptr [CompileError2_o]
    }
}
#endif

// Isolated POD-only stack frame for setjmp so no C++ destructors exist across longjmp.
#pragma warning(push)
#pragma warning(disable: 4611)
bool InvokeLoadScriptProtected(scriptInstance_t inst, const char* scriptNoExt,
                               unsigned int* outHandle, char* outErrBuf, std::size_t outErrCap) {
    *outHandle = 0u;
    if (outErrBuf && outErrCap > 0u) outErrBuf[0] = '\0';

    g_tlsHotReloadTrap.error_msg[0] = '\0';
    g_tlsHotReloadTrap.active = true;
    g_se_hotreload_trap_active = 1u;

    if (setjmp(g_tlsHotReloadTrap.env) == 0) {
        const unsigned int res = Scr_LoadScript_o
            ? Scr_LoadScript_o(inst, scriptNoExt)
            : se::vm::LoadScript(inst, scriptNoExt);
        g_tlsHotReloadTrap.active = false;
        g_se_hotreload_trap_active = 0u;
        *outHandle = res;
        return true;
    }

    g_tlsHotReloadTrap.active = false;
    g_se_hotreload_trap_active = 0u;
    if (outErrBuf && outErrCap > 0u) {
        CopyTruncated(outErrBuf, outErrCap,
                      g_tlsHotReloadTrap.error_msg[0] ? g_tlsHotReloadTrap.error_msg : "script compile error");
    }
    return false;
}
#pragma warning(pop)

// =========================================================================
// Compile Table Introspection & Function Table Capture
// =========================================================================

struct CompilePubLayout {
    std::uint32_t* loadedscripts = nullptr; // 0x030257B8 + stride*inst
    std::uint32_t* scriptsPos = nullptr;    // 0x030257BC + stride*inst
    std::uint32_t* scriptsCount = nullptr;  // 0x030257C0 + stride*inst
    std::uint32_t* builtinFunc = nullptr;   // 0x030257C4 + stride*inst
    std::uint32_t* builtinMeth = nullptr;   // 0x030257C8 + stride*inst
    std::uint8_t*  scriptLoading = nullptr; // 0x030457D4 + stride*inst
};

CompilePubLayout GetCompilePubLayout(scriptInstance_t inst) {
    const std::uintptr_t base = kScrCompilePubBaseAddr + static_cast<std::size_t>(inst) * kScrCompilePubStride;
    CompilePubLayout out{};
    out.loadedscripts = reinterpret_cast<std::uint32_t*>(base + 0x08u);
    out.scriptsPos    = reinterpret_cast<std::uint32_t*>(base + 0x0Cu);
    out.scriptsCount  = reinterpret_cast<std::uint32_t*>(base + 0x10u);
    out.builtinFunc   = reinterpret_cast<std::uint32_t*>(base + 0x14u);
    out.builtinMeth   = reinterpret_cast<std::uint32_t*>(base + 0x18u);
    out.scriptLoading = reinterpret_cast<std::uint8_t*>(base + 0x20024u);
    return out;
}

void ExtractFunctionsFromScriptObject(scriptInstance_t inst, unsigned int scriptObjId,
                                      const char* progBegin, const char* progEnd,
                                      std::unordered_map<std::string, std::uintptr_t>& outFuncs) {
    if (scriptObjId == 0u) return;
    std::vector<se::vm::ChildVarEntry> funcEntries;
    if (!se::vm::ReadArrayOrStructChildren(inst, scriptObjId, funcEntries)) {
        return;
    }
    for (const auto& f : funcEntries) {
        if (!f.isStringKey || f.stringKey.empty()) continue;
        if (f.valueType != se::vm::kVarCodePos && f.valueType != se::vm::kVarFunction) continue;
        const char* pos = f.u.codePosValue;
        if (!pos || pos < progBegin || pos >= progEnd) continue;
        const std::string normFn = se::hotreload::NormalizeFuncName(f.stringKey);
        if (!normFn.empty()) {
            outFuncs[normFn] = reinterpret_cast<std::uintptr_t>(pos);
        }
    }
}

void CaptureAllLoadedScriptsFromCompilePub(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER && inst != SCRIPTINSTANCE_CLIENT) return;

    const char* progBegin = gScrVarPub[inst].programBuffer;
    if (!progBegin) return;
    const char* progEnd = gScrVarPub[inst].endScriptBuffer;
    if (!progEnd || progEnd <= progBegin) {
        progEnd = progBegin + (128u * 1024u * 1024u);
    }

    const CompilePubLayout pub = GetCompilePubLayout(inst);
    const std::uint32_t candidateRoots[2] = {*pub.loadedscripts, *pub.scriptsPos};

    std::size_t recordedFuncs = 0u;
    for (std::uint32_t rootId : candidateRoots) {
        if (rootId == 0u) continue;
        std::vector<se::vm::ChildVarEntry> scriptEntries;
        if (!se::vm::ReadArrayOrStructChildren(inst, rootId, scriptEntries)) continue;

        for (const auto& s : scriptEntries) {
            if (!s.isStringKey || s.stringKey.empty()) continue;
            if (s.valueType != se::vm::kVarPointer || s.u.pointerValue == 0u) continue;

            std::unordered_map<std::string, std::uintptr_t> funcs;
            ExtractFunctionsFromScriptObject(inst, s.u.pointerValue, progBegin, progEnd, funcs);
            for (const auto& kv : funcs) {
                se::hotreload::GlobalHotReload().RecordOriginalFunction(
                    static_cast<int>(inst), s.stringKey, kv.first, kv.second);
                ++recordedFuncs;
            }
        }
    }

    if (recordedFuncs > 0u) {
        se::log::Info("hotreload", "captured original functions inst=%d funcs=%u scripts=%u",
                      static_cast<int>(inst),
                      static_cast<unsigned int>(recordedFuncs),
                      static_cast<unsigned int>(se::hotreload::GlobalHotReload().RecordedScriptCount(static_cast<int>(inst))));
    }
}

void CaptureSingleScriptFromCompilePub(scriptInstance_t inst, const char* scriptName,
                                       std::unordered_map<std::string, std::uintptr_t>& outFuncs) {
    if ((inst != SCRIPTINSTANCE_SERVER && inst != SCRIPTINSTANCE_CLIENT) ||
        !scriptName || !*scriptName) return;
    const std::string targetKey = se::hotreload::NormalizeScriptKey(scriptName);
    if (targetKey.empty()) return;

    const char* progBegin = gScrVarPub[inst].programBuffer;
    if (!progBegin) return;
    // During map load and autoload compilation, endScriptBuffer may be NULL or lag behind newly emitted bytecode.
    const char* progEnd = progBegin + (128u * 1024u * 1024u);

    const CompilePubLayout pub = GetCompilePubLayout(inst);
    const std::uint32_t candidateRoots[2] = {*pub.loadedscripts, *pub.scriptsPos};

    for (std::uint32_t rootId : candidateRoots) {
        if (rootId == 0u) continue;
        std::vector<se::vm::ChildVarEntry> scriptEntries;
        if (!se::vm::ReadArrayOrStructChildren(inst, rootId, scriptEntries)) continue;

        for (const auto& s : scriptEntries) {
            if (!s.isStringKey || s.stringKey.empty()) continue;
            if (s.valueType != se::vm::kVarPointer || s.u.pointerValue == 0u) continue;
            if (se::hotreload::NormalizeScriptKey(s.stringKey) != targetKey) continue;

            ExtractFunctionsFromScriptObject(inst, s.u.pointerValue, progBegin, progEnd, outFuncs);
        }
    }
}

// =========================================================================
// Source File:Line -> CodePos Resolver for Breakpoints
// =========================================================================

std::uintptr_t ResolveSourceLineToCodePos(scriptInstance_t inst, const std::string& normFile, std::uint32_t targetLine) {
    if (!se::vm::IsVmActive(inst) || normFile.empty() || targetLine == 0u) return 0u;

    const auto* parserGlob = reinterpret_cast<const scrParserGlob_t*>(
        kScrParserGlobAddr + static_cast<std::size_t>(inst) * sizeof(scrParserGlob_t));
    const auto* parserPub = reinterpret_cast<const scrParserPub_t*>(
        kScrParserPubAddr + static_cast<std::size_t>(inst) * sizeof(scrParserPub_t));

    if (!parserGlob->opcodeLookup || parserGlob->opcodeLookupLen == 0u ||
        !parserGlob->sourcePosLookup || !parserPub->sourceBufferLookup ||
        parserPub->sourceBufferLookupLen == 0u) {
        return 0u;
    }
    // Verified retail offset +0x14 in scrParserGlob_t (0x03268394 + inst * 0x34): sourcePosLookupLen
    const std::uint32_t sourcePosLookupLen = *reinterpret_cast<const std::uint32_t*>(
        reinterpret_cast<const std::uint8_t*>(parserGlob) + 0x14u);
    if (sourcePosLookupLen == 0u) {
        return 0u;
    }
    if (!IsReadableRange(parserGlob->opcodeLookup, sizeof(OpcodeLookup)) ||
        !IsReadableRange(&parserGlob->opcodeLookup[parserGlob->opcodeLookupLen - 1u], sizeof(OpcodeLookup)) ||
        !IsReadableRange(parserGlob->sourcePosLookup, sizeof(SourceLookup)) ||
        !IsReadableRange(&parserGlob->sourcePosLookup[sourcePosLookupLen - 1u], sizeof(SourceLookup)) ||
        !IsReadableRange(parserPub->sourceBufferLookup, sizeof(SourceBufferInfo))) {
        return 0u;
    }

    // Search newest source buffers first so hot-reloaded buffers win over older ones
    for (std::uint32_t bi = parserPub->sourceBufferLookupLen; bi > 0u; --bi) {
        const SourceBufferInfo& sb = parserPub->sourceBufferLookup[bi - 1u];
        if (!sb.codePos || !sb.buf || !sb.sourceBuf || sb.len <= 0) continue;
        if (!IsLikelyCString(sb.buf)) continue;

        const std::string sbNorm = se::debugger::NormalizeBreakpointFile(sb.buf);
        const bool match = (sbNorm == normFile) ||
            (sbNorm.size() > normFile.size() && sbNorm.ends_with(normFile) &&
             sbNorm[sbNorm.size() - normFile.size() - 1u] == '/');
        if (!match) continue;

        const std::uint32_t bufLen = static_cast<std::uint32_t>(sb.len);
        if (!IsReadableRange(sb.sourceBuf, bufLen)) continue;

        // Locate byte span [lineStart, lineEnd] of 1-based targetLine (NUL-separated lines)
        std::uint32_t curLine = 1u;
        std::uint32_t lineStart = 0u;
        std::uint32_t lineEnd = bufLen;
        bool foundLine = (targetLine == 1u);
        const auto* text = reinterpret_cast<const unsigned char*>(sb.sourceBuf);

        for (std::uint32_t i = 0u; i < bufLen; ++i) {
            if (text[i] == 0u) {
                if (curLine == targetLine) {
                    lineEnd = i;
                    break;
                }
                ++curLine;
                if (curLine == targetLine) {
                    lineStart = i + 1u;
                    foundLine = true;
                }
            }
        }
        if (!foundLine) continue;

        // Determine codePos upper bound for this source buffer
        const char* codeEnd = gScrVarPub[inst].endScriptBuffer;
        for (std::uint32_t nextIdx = bi; nextIdx < parserPub->sourceBufferLookupLen; ++nextIdx) {
            const char* nextPos = parserPub->sourceBufferLookup[nextIdx].codePos;
            if (nextPos && nextPos > sb.codePos) {
                codeEnd = nextPos;
                break;
            }
        }

        // Find first opcode inside [sb.codePos, codeEnd) with any sourcePos in [lineStart, lineEnd]
        for (std::uint32_t oi = 0u; oi < parserGlob->opcodeLookupLen; ++oi) {
            const OpcodeLookup& op = parserGlob->opcodeLookup[oi];
            if (!op.codePos || op.codePos < sb.codePos || op.codePos >= codeEnd) continue;
            if (op.sourcePosCount == 0u || op.sourcePosIndex >= sourcePosLookupLen) continue;
            const std::uint32_t avail = sourcePosLookupLen - op.sourcePosIndex;
            const std::uint32_t scanCount = (op.sourcePosCount < avail) ? op.sourcePosCount : avail;
            for (std::uint32_t k = 0u; k < scanCount; ++k) {
                const std::uint32_t sp = parserGlob->sourcePosLookup[op.sourcePosIndex + k].sourcePos;
                if (sp >= lineStart && sp <= lineEnd) {
                    return reinterpret_cast<std::uintptr_t>(op.codePos);
                }
            }
        }
    }
    return 0u;
}

void ReResolveAllBreakpointsForInstance(scriptInstance_t inst) {
    auto& dbg = se::debugger::GlobalDebugger();
    const auto bps = dbg.ListBreakpoints();
    for (const auto& bp : bps) {
        if (bp.script_instance != static_cast<int>(inst) || !bp.enabled) continue;
        const std::uintptr_t resolved = ResolveSourceLineToCodePos(inst, bp.file, bp.line);
        dbg.ResolveBreakpointAddress(bp.id, resolved);
    }
}

// =========================================================================
// Script Loading Hooks (Scr_LoadScript & Scr_EndLoadScripts)
// =========================================================================

unsigned int __cdecl hk_Scr_LoadScript(scriptInstance_t inst, const char* filename) {
    if (!g_debugCommandsRegistered) {
        SE_RegisterDebugCommands();
    }
    const unsigned int res = Scr_LoadScript_o(inst, filename);
    if (res != 0u && !g_tlsInHotReload && filename && *filename &&
        (inst == SCRIPTINSTANCE_SERVER || inst == SCRIPTINSTANCE_CLIENT)) {
        std::unordered_map<std::string, std::uintptr_t> funcs;
        CaptureSingleScriptFromCompilePub(inst, filename, funcs);
        const char* progBegin = gScrVarPub[inst].programBuffer;
        for (const auto& kv : funcs) {
            const char* p = reinterpret_cast<const char*>(kv.second);
            if (progBegin && gScrVarPub[inst].endScriptBuffer && p >= gScrVarPub[inst].endScriptBuffer &&
                static_cast<std::size_t>(p - progBegin) < (128u * 1024u * 1024u)) {
                gScrVarPub[inst].endScriptBuffer = p + 16;
            }
            se::hotreload::GlobalHotReload().RecordOriginalFunction(
                static_cast<int>(inst), filename, kv.first, kv.second);
        }
    }
    return res;
}

void __cdecl hk_Scr_EndLoadScripts(scriptInstance_t inst) {
    if (!g_debugCommandsRegistered) {
        SE_RegisterDebugCommands();
    }
    if (!g_tlsInHotReload && (inst == SCRIPTINSTANCE_SERVER || inst == SCRIPTINSTANCE_CLIENT)) {
        CaptureAllLoadedScriptsFromCompilePub(inst);
        ReResolveAllBreakpointsForInstance(inst);
    }
    Scr_EndLoadScripts_o(inst);
}

// =========================================================================
// Live Mid-Match Hot-Reload Implementation
// =========================================================================

void CleanupTempCompileObjects(scriptInstance_t inst, const std::uint32_t (&tmpObjs)[5]) {
    for (std::uint32_t obj : tmpObjs) {
        if (obj != 0u) {
            kClearObject(inst, obj);
            kRemoveRefToObject(inst, obj);
        }
    }
}

void* ReadCurrentThreadTempHunkUser() {
#if defined(_M_IX86)
    const auto* tlsIdxPtr = reinterpret_cast<const std::uint32_t*>(kExeTlsIndexAddr);
    if (!IsReadableRange(tlsIdxPtr, sizeof(std::uint32_t))) return nullptr;
    const std::uint32_t tlsIdx = *tlsIdxPtr;
    if (tlsIdx > 1024u) return nullptr;
    const auto* tlsArray = reinterpret_cast<void* const*>(__readfsdword(0x2Cu));
    if (!tlsArray || !IsReadableRange(tlsArray + tlsIdx, sizeof(void*))) return nullptr;
    const auto* tlsBlock = reinterpret_cast<const std::uint8_t*>(tlsArray[tlsIdx]);
    if (!tlsBlock || !IsReadableRange(tlsBlock + 0x5Cu, sizeof(void*))) return nullptr;
    return *reinterpret_cast<void* const*>(tlsBlock + 0x5Cu);
#else
    return nullptr;
#endif
}

void* GetScriptProgramHunkUser(scriptInstance_t inst) {
    // Retail BlackOps.exe stores gScrVarPub[inst].programHunkUser at 0x032C86C4 (+inst*stride),
    // immediately 4 bytes before gScrVarPub[inst].programBuffer (0x032C86C8), verified at 0x0063D1F6.
    const auto* progBufAddr = reinterpret_cast<const std::uint8_t*>(&gScrVarPub[inst].programBuffer);
    const auto* hunkUserSlot = reinterpret_cast<void* const*>(progBufAddr - 4u);
    if (!IsReadableRange(hunkUserSlot, sizeof(void*))) return nullptr;
    return *hunkUserSlot;
}

bool ReloadScriptInternal(const char* rawPath, char* outErrorBuf, std::uint32_t outErrorCap) {
    if (outErrorBuf && outErrorCap > 0u) outErrorBuf[0] = '\0';

    auto setErr = [&](const std::string& msg) {
        if (outErrorBuf && outErrorCap > 0u) {
            CopyTruncated(outErrorBuf, outErrorCap, msg.c_str());
        }
    };

    const auto norm = se::hotreload::ValidateAndNormalizeScriptPath(rawPath ? rawPath : "");
    if (!norm.valid) {
        const std::string err = "invalid script path: " + norm.error_reason;
        setErr(err);
        se::log::Warn("hotreload", "rejected path='%s' reason=%s", rawPath ? rawPath : "", norm.error_reason.c_str());
        Com_Printf(0, "[hotreload] compile_error script=%s error=%s\n", rawPath ? rawPath : "", err.c_str());
        return false;
    }

    const scriptInstance_t inst = (norm.script_instance == 1) ? SCRIPTINSTANCE_CLIENT : SCRIPTINSTANCE_SERVER;
    if (!se::vm::IsVmActive(inst)) {
        const std::string err = "script VM is not active";
        setErr(err);
        se::hotreload::GlobalHotReload().RecordCompileFailure(static_cast<int>(inst), norm.without_ext, err);
        se::debugger::GlobalDebugger().DispatchScriptReload(static_cast<int>(inst), norm.with_ext.c_str(), 0u, false, err.c_str());
        Com_Printf(0, "[hotreload] compile_error script=%s error=%s\n", norm.with_ext.c_str(), err.c_str());
        return false;
    }

    if (!g_helpersVerified || !g_hotreloadErrorTrapReady) {
        const std::string err = "hot-reload engine helpers or compile-error traps failed verification";
        setErr(err);
        se::log::Error("hotreload", "%s", err.c_str());
        return false;
    }

    // Verify loose file exists inside active mod directory and cannot escape via symlink/junction
    std::string fsGame;
    const std::filesystem::path modRoot = ResolveActiveModDir(fsGame);
    if (modRoot.empty()) {
        const std::string err = "no active mod directory (fs_game is empty)";
        setErr(err);
        se::hotreload::GlobalHotReload().RecordCompileFailure(static_cast<int>(inst), norm.without_ext, err);
        se::debugger::GlobalDebugger().DispatchScriptReload(static_cast<int>(inst), norm.with_ext.c_str(), 0u, false, err.c_str());
        Com_Printf(0, "[hotreload] compile_error script=%s error=%s\n", norm.with_ext.c_str(), err.c_str());
        return false;
    }

    std::filesystem::path looseFilePath;
    std::string resolveReason;
    if (!se::sfs::ResolveReadableModAsset(modRoot / "userdata", norm.with_ext, {".gsc", ".csc"},
                                          looseFilePath, &resolveReason)) {
        const std::string err = "loose script not found or blocked: " + resolveReason;
        setErr(err);
        se::hotreload::GlobalHotReload().RecordCompileFailure(static_cast<int>(inst), norm.without_ext, err);
        se::debugger::GlobalDebugger().DispatchScriptReload(static_cast<int>(inst), norm.with_ext.c_str(), 0u, false, err.c_str());
        Com_Printf(0, "[hotreload] compile_error script=%s error=%s\n", norm.with_ext.c_str(), err.c_str());
        return false;
    }

    // Read file bytes upfront to confirm readability and non-empty size
    {
        std::ifstream ifs(looseFilePath, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) {
            const std::string err = "failed to open loose script file on disk";
            setErr(err);
            se::hotreload::GlobalHotReload().RecordCompileFailure(static_cast<int>(inst), norm.without_ext, err);
            se::debugger::GlobalDebugger().DispatchScriptReload(static_cast<int>(inst), norm.with_ext.c_str(), 0u, false, err.c_str());
            Com_Printf(0, "[hotreload] compile_error script=%s error=%s\n", norm.with_ext.c_str(), err.c_str());
            return false;
        }
        const auto sz = ifs.tellg();
        if (sz <= 0 || static_cast<std::uint64_t>(sz) > se::sfs::kMaxFileBytes) {
            const std::string err = "loose script file is empty or exceeds size limit";
            setErr(err);
            se::hotreload::GlobalHotReload().RecordCompileFailure(static_cast<int>(inst), norm.without_ext, err);
            se::debugger::GlobalDebugger().DispatchScriptReload(static_cast<int>(inst), norm.with_ext.c_str(), 0u, false, err.c_str());
            Com_Printf(0, "[hotreload] compile_error script=%s error=%s\n", norm.with_ext.c_str(), err.c_str());
            return false;
        }
    }

    // Bind this thread's TLS+0x5C TempMemory HunkUser to gScrVarPub[inst].programHunkUser
    // (retail map load sets TLS+0x5C on main thread; mid-match server worker threads have TLS+0x5C == NULL).
    void* progHunkUser = GetScriptProgramHunkUser(inst);
    if (!progHunkUser || !IsReadableRange(progHunkUser, 16u)) {
        const std::string err = "programHunkUser unavailable for active script instance";
        setErr(err);
        se::hotreload::GlobalHotReload().RecordCompileFailure(static_cast<int>(inst), norm.without_ext, err);
        se::debugger::GlobalDebugger().DispatchScriptReload(static_cast<int>(inst), norm.with_ext.c_str(), 0u, false, err.c_str());
        Com_Printf(0, "[hotreload] compile_error script=%s error=%s\n", norm.with_ext.c_str(), err.c_str());
        return false;
    }

    const auto tStart = std::chrono::steady_clock::now();

    // Temporarily ensure Scr_ReadFile prefers loose disk files (Scr_ReadFile_LoadObj)
    int savedUseFastFileOnly = 0;
    bool patchedFastFileDvar = false;
    if (scr_useFastFileOnly && scr_useFastFileOnly->current.integer != 0) {
        savedUseFastFileOnly = scr_useFastFileOnly->current.integer;
        scr_useFastFileOnly->current.integer = 0;
        patchedFastFileDvar = true;
    }

    // Save gScrCompilePub compile tables and allocate clean temporary objects
    const CompilePubLayout pub = GetCompilePubLayout(inst);
    const std::uint32_t savedObjs[5] = {
        *pub.loadedscripts,
        *pub.scriptsPos,
        *pub.scriptsCount,
        *pub.builtinFunc,
        *pub.builtinMeth,
    };
    const std::uint8_t savedScriptLoading = *pub.scriptLoading;

    std::uint32_t tmpObjs[5] = {
        kScr_AllocObject(inst),
        kScr_AllocObject(inst),
        kScr_AllocObject(inst),
        kScr_AllocObject(inst),
        kScr_AllocObject(inst),
    };

    *pub.loadedscripts = tmpObjs[0];
    *pub.scriptsPos    = tmpObjs[1];
    *pub.scriptsCount  = tmpObjs[2];
    *pub.builtinFunc   = tmpObjs[3];
    *pub.builtinMeth   = tmpObjs[4];
    *pub.scriptLoading = 1u;

    void* savedTlsHunk = ReadCurrentThreadTempHunkUser();
    kTempMemoryReset(progHunkUser);

    g_tlsInHotReload = true;
    unsigned int loadResult = 0u;
    char compileErrBuf[512]{};
    const bool noErrorTrap = InvokeLoadScriptProtected(inst, norm.without_ext.c_str(),
                                                       &loadResult, compileErrBuf, sizeof(compileErrBuf));
    g_tlsInHotReload = false;

    const char* newTempEnd = (noErrorTrap && loadResult != 0u) ? kTempMallocAlignStrict(0) : nullptr;
    kTempMemoryReset(savedTlsHunk);

    if (patchedFastFileDvar && scr_useFastFileOnly) {
        scr_useFastFileOnly->current.integer = savedUseFastFileOnly;
    }

    if (!noErrorTrap || loadResult == 0u) {
        // Compile error rollback: always free temporary objects and restore compile tables
        CleanupTempCompileObjects(inst, tmpObjs);
        *pub.loadedscripts = savedObjs[0];
        *pub.scriptsPos    = savedObjs[1];
        *pub.scriptsCount  = savedObjs[2];
        *pub.builtinFunc   = savedObjs[3];
        *pub.builtinMeth   = savedObjs[4];
        *pub.scriptLoading = savedScriptLoading;

        const std::string errMsg = compileErrBuf[0]
            ? std::string(compileErrBuf)
            : std::string("Scr_LoadScript returned 0");
        setErr(errMsg);
        se::hotreload::GlobalHotReload().RecordCompileFailure(static_cast<int>(inst), norm.without_ext, errMsg);
        se::debugger::GlobalDebugger().DispatchScriptReload(
            static_cast<int>(inst), norm.with_ext.c_str(), 0u, false, errMsg.c_str());

        Com_Printf(0, "[hotreload] compile_error script=%s error=%s\n", norm.with_ext.c_str(), errMsg.c_str());
        se::log::Warn("hotreload", "compile_error script=%s error=%s", norm.with_ext.c_str(), errMsg.c_str());
        se::log::Flush();
        return false;
    }

    // Advance endScriptBuffer if newly emitted bytecode extended past the previous end marker
    const char* progBegin = gScrVarPub[inst].programBuffer;
    const char* prevEnd = gScrVarPub[inst].endScriptBuffer;
    const char* opcodePos = gScrCompilePub[inst].opcodePos;
    if (progBegin && prevEnd && newTempEnd && newTempEnd > prevEnd &&
        static_cast<std::size_t>(newTempEnd - progBegin) < (128u * 1024u * 1024u)) {
        gScrVarPub[inst].endScriptBuffer = newTempEnd;
        prevEnd = newTempEnd;
    }
    if (progBegin && prevEnd && opcodePos && opcodePos > prevEnd &&
        static_cast<std::size_t>(opcodePos - progBegin) < (128u * 1024u * 1024u)) {
        gScrVarPub[inst].endScriptBuffer = opcodePos + 16;
    }

    // Read all newly compiled functions from temporary compile objects BEFORE cleanup
    std::unordered_map<std::string, std::uintptr_t> newFuncs;
    CaptureSingleScriptFromCompilePub(inst, norm.without_ext.c_str(), newFuncs);

    // Supplement via Scr_GetFunctionHandle for every previously recorded function name
    const auto origFuncs = se::hotreload::GlobalHotReload().GetOriginalFunctions(static_cast<int>(inst), norm.without_ext);
    for (const auto& kv : origFuncs) {
        if (newFuncs.find(kv.first) != newFuncs.end()) continue;
        const int handle = se::vm::GetFunctionHandle(inst, norm.without_ext.c_str(), kv.first.c_str());
        if (handle > 0 && progBegin) {
            const char* newPos = progBegin + static_cast<std::size_t>(handle);
            if (newPos >= gScrVarPub[inst].endScriptBuffer &&
                static_cast<std::size_t>(newPos - progBegin) < (128u * 1024u * 1024u)) {
                gScrVarPub[inst].endScriptBuffer = newPos + 16;
            }
            newFuncs[kv.first] = reinterpret_cast<std::uintptr_t>(newPos);
        }
    }

    // Ensure endScriptBuffer covers all discovered new function pointers
    for (const auto& kv : newFuncs) {
        const char* p = reinterpret_cast<const char*>(kv.second);
        if (progBegin && p >= gScrVarPub[inst].endScriptBuffer &&
            static_cast<std::size_t>(p - progBegin) < (128u * 1024u * 1024u)) {
            gScrVarPub[inst].endScriptBuffer = p + 16;
        }
    }

    // Always clean up temporary compile objects and restore compile tables
    CleanupTempCompileObjects(inst, tmpObjs);
    *pub.loadedscripts = savedObjs[0];
    *pub.scriptsPos    = savedObjs[1];
    *pub.scriptsCount  = savedObjs[2];
    *pub.builtinFunc   = savedObjs[3];
    *pub.builtinMeth   = savedObjs[4];
    *pub.scriptLoading = savedScriptLoading;

    const auto reloadRes = se::hotreload::GlobalHotReload().ApplyCompiledFunctions(
        static_cast<int>(inst), norm.without_ext, newFuncs);

    if (!reloadRes.succeeded) {
        setErr(reloadRes.error_message);
        se::debugger::GlobalDebugger().DispatchScriptReload(
            static_cast<int>(inst), norm.with_ext.c_str(), 0u, false, reloadRes.error_message.c_str());
        Com_Printf(0, "[hotreload] compile_error script=%s error=%s\n",
                   norm.with_ext.c_str(), reloadRes.error_message.c_str());
        se::log::Warn("hotreload", "apply_failed script=%s error=%s",
                      norm.with_ext.c_str(), reloadRes.error_message.c_str());
        se::log::Flush();
        return false;
    }

    // Refresh breakpoints so any breakpoint inside the reloaded script binds to new bytecode
    se::debugger::GlobalDebugger().InvalidateResolvedAddresses(static_cast<int>(inst));
    ReResolveAllBreakpointsForInstance(inst);

    const auto elapsedMs = static_cast<unsigned long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tStart).count());

    Com_Printf(0, "[hotreload] reloaded script=%s funcs=%u elapsed_ms=%llu\n",
               norm.with_ext.c_str(), reloadRes.rebound_count, elapsedMs);
    se::log::Info("hotreload", "reloaded script=%s funcs=%u added=%u gen=%u elapsed_ms=%llu",
                  norm.with_ext.c_str(), reloadRes.rebound_count, reloadRes.added_count,
                  reloadRes.generation, elapsedMs);
    se::log::Flush();

    se::debugger::GlobalDebugger().DispatchScriptReload(
        static_cast<int>(inst), norm.with_ext.c_str(), reloadRes.rebound_count, true, "");
    return true;
}

// =========================================================================
// Zero-Overhead Console Output Tap (Com_PrintMessageSink 0x0043C520)
// =========================================================================

void __cdecl hk_Com_PrintMessageSink(int channel, char* msg, int flags) {
    if (se::debugger::g_se_has_console_taps != 0u && msg != nullptr) {
        se::debugger::GlobalDebugger().DispatchConsoleOutput(channel, msg);
    }
    Com_PrintMessageSink_o(channel, msg, flags);
}

// =========================================================================
// Zero-Overhead VM_Execute_0 Opcode Dispatch Hook (0x008A8E06)
// =========================================================================

struct ScopedDebugHookGuard {
    bool& flag;
    explicit ScopedDebugHookGuard(bool& f) noexcept : flag(f) { flag = true; }
    ~ScopedDebugHookGuard() noexcept { flag = false; }
    ScopedDebugHookGuard(const ScopedDebugHookGuard&) = delete;
    ScopedDebugHookGuard& operator=(const ScopedDebugHookGuard&) = delete;
};

extern "C" void __cdecl SE_DebugOnVmOpcode_C(int inst, const char* codePos, unsigned int localId) {
    if ((inst != 0 && inst != 1) || !codePos) return;
    thread_local bool inDebugHook = false;
    if (inDebugHook) return;
    ScopedDebugHookGuard hookGuard(inDebugHook);

    auto& dbg = se::debugger::GlobalDebugger();
    const scriptInstance_t sinst = static_cast<scriptInstance_t>(inst);
    const int callDepth = gScrVmPub[sinst].function_count;
    const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(codePos);

    // Resolve the outermost non-zero frame localId for thread pinning.
    unsigned int rootThreadId = localId;
    if (callDepth >= 1 && callDepth <= 32) {
        for (int i = 0; i < callDepth; ++i) {
            const unsigned int fLocal = gScrVmPub[sinst].function_frame_start[i].fs.localId;
            if (fLocal != 0u) {
                rootThreadId = fLocal;
                break;
            }
        }
    }

    se::debugger::BreakHit hit{};
    SE_CodePosOrigin origin{};
    bool resolvedOrigin = false;

    if (dbg.HasUnresolvedBreakpoints(inst) || dbg.HasActiveStep()) {
        origin = SE_ResolveCodePos(sinst, codePos);
        resolvedOrigin = true;
        hit = dbg.ShouldBreakAt(inst, addr, callDepth, origin.file, origin.line, rootThreadId);
    } else {
        hit = dbg.ShouldBreakAt(inst, addr, callDepth, {}, 0u, rootThreadId);
    }

    if (hit.should_break) {
        if (!resolvedOrigin) {
            origin = SE_ResolveCodePos(sinst, codePos);
        }

        dbg.EnterPause(inst, addr, callDepth, localId, origin.file, origin.line, rootThreadId);
        dbg.DispatchBreakpointHit(inst, hit.breakpoint_id, origin.file.c_str(), origin.line, origin.column);

        // Only pump Win32 messages when paused on the thread that actually owns the game window.
        // Server worker threads stay responsive by sleeping briefly and checking shutdown/restart flags.
        const HWND gameHwnd = R_GetGameWindow();
        const bool onWindowThread = (gameHwnd != nullptr && IsWindow(gameHwnd) &&
                                     GetWindowThreadProcessId(gameHwnd, nullptr) == GetCurrentThreadId());

        while (!dbg.IsResumeRequested()) {
            if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState(VK_F9) & 0x8000)) {
                se::log::Warn("debugger", "Shift+F9 emergency resume triggered");
                dbg.RequestEmergencyResume();
                break;
            }
            const int connState = *reinterpret_cast<const int*>(kClsStateAddr);
            const int svState = *reinterpret_cast<const int*>(kSvStateAddr);
            const int restartPending = *reinterpret_cast<const int*>(kSvRestartPendingAddr);
            const int comErrorEntered = *reinterpret_cast<const int*>(kComErrorEnteredAddr);
            if (connState == 0 ||
                (inst == 0 && svState != 2) ||
                restartPending != 0 ||
                comErrorEntered != 0 ||
                !se::vm::IsVmActive(sinst)) {
                se::log::Info("debugger",
                    "auto-resume on disconnect/shutdown (conn=%d sv=%d restart=%d err=%d)",
                    connState, svState, restartPending, comErrorEntered);
                dbg.RequestEmergencyResume();
                break;
            }

            if (onWindowThread) {
                MSG msg{};
                bool sawExitMsg = false;
                while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) {
                        PostQuitMessage(static_cast<int>(msg.wParam));
                        dbg.RequestEmergencyResume();
                        sawExitMsg = true;
                        break;
                    }
                    if (msg.message == WM_CLOSE) {
                        se::log::Info("debugger", "auto-resume on WM_CLOSE");
                        dbg.RequestEmergencyResume();
                        TranslateMessage(&msg);
                        DispatchMessageA(&msg);
                        sawExitMsg = true;
                        break;
                    }
                    TranslateMessage(&msg);
                    DispatchMessageA(&msg);
                }
                if (sawExitMsg) {
                    break;
                }
            }
            Sleep(1);
        }

        dbg.ExitPause();
    }
}

#if defined(_M_IX86)
static const std::uintptr_t kVmDispatchReturnAddr = 0x008A8E14u;

void __declspec(naked) mfh_VM_Execute_0_OpcodeDispatch() {
    __asm {
        cmp byte ptr [se::debugger::g_se_debugger_active], 0
        jz fast_path
        pushfd
        pushad
        push dword ptr [ebp + 0x60]
        push ebx
        push esi
        call SE_DebugOnVmOpcode_C
        add esp, 12
        popad
        popfd
    fast_path:
        movzx ecx, byte ptr [ebx]
        inc ebx
        mov dword ptr [esi * 4 + 0x032D1E20], ecx
        mov dword ptr [ebp + 0x5C], ebx
        jmp kVmDispatchReturnAddr
    }
}
#endif

// =========================================================================
// Thread / Variable / Entity / Telemetry Inspection Helpers
// =========================================================================

// Build reverse lookup canonicalId -> SL stringId from verified gScrCompilePub[inst].canonicalStrings[65536] (+0x1C).
std::vector<std::uint16_t> BuildCanonicalReverseMap(scriptInstance_t inst) {
    std::vector<std::uint16_t> rev;
    const auto* canon = reinterpret_cast<const std::uint16_t*>(
        kScrCompilePubBaseAddr + static_cast<std::size_t>(inst) * kScrCompilePubStride + 0x1Cu);
    if (!IsReadableRange(canon, 65536u * sizeof(std::uint16_t))) {
        return rev;
    }
    rev.assign(65536u, 0u);
    for (std::uint32_t strId = 1u; strId < 65536u; ++strId) {
        const std::uint16_t cid = canon[strId];
        if (cid != 0u) {
            rev[cid] = static_cast<std::uint16_t>(strId);
        }
    }
    return rev;
}

bool IsValidFieldIdentifier(const char* s) {
    if (!s || !s[0]) return false;
    std::size_t n = 0u;
    for (; s[n] != '\0'; ++n) {
        if (n >= 63u) return false;
        const unsigned char c = static_cast<unsigned char>(s[n]);
        if (!(std::isalnum(c) || c == '_')) return false;
    }
    return n > 0u;
}

void FillVarInfoFromChild(scriptInstance_t inst, const se::vm::ChildVarEntry& child,
                          LmseDebugVarInfo& out, std::vector<std::uint16_t>* canonicalRevCache = nullptr) {
    std::memset(&out, 0, sizeof(out));
    out.structSize = sizeof(LmseDebugVarInfo);
    out.varType = child.valueType;
    out.entNum = -1;

    if (child.isIntKey) {
        std::snprintf(out.name, sizeof(out.name), "%d", child.intKey);
    } else {
        // T5 entity/struct/local child rawName values are canonical field IDs; resolve via
        // canonicalStrings FIRST so unrelated SL strings (e.g. developer source lines) at the
        // same numeric index in child.stringKey never shadow the real field identifier.
        if (canonicalRevCache && child.rawName > 0u && child.rawName < 65536u) {
            if (canonicalRevCache->empty()) {
                *canonicalRevCache = BuildCanonicalReverseMap(inst);
            }
            if (child.rawName < canonicalRevCache->size()) {
                const std::uint16_t strId = (*canonicalRevCache)[child.rawName];
                if (strId != 0u) {
                    const char* resolved = se::vm::SL_ConvertToString(strId, inst);
                    if (resolved && IsLikelyCString(resolved)) {
                        CopyTruncated(out.name, sizeof(out.name), resolved);
                    }
                }
            }
        }
        if (!out.name[0] && child.isStringKey && !child.stringKey.empty() &&
            IsValidFieldIdentifier(child.stringKey.c_str())) {
            CopyTruncated(out.name, sizeof(out.name), child.stringKey.c_str());
        }
        if (!out.name[0] && child.rawName > 0u && child.rawName < 65536u) {
            const char* direct = se::vm::SL_ConvertToString(child.rawName, inst);
            if (direct && IsValidFieldIdentifier(direct)) {
                CopyTruncated(out.name, sizeof(out.name), direct);
            }
        }
    }

    switch (child.valueType) {
    case se::vm::kVarInteger:
        out.intValue = child.u.intValue;
        break;
    case se::vm::kVarFloat:
        out.floatValue = child.u.floatValue;
        break;
    case se::vm::kVarString:
    case se::vm::kVarIString: {
        const char* s = se::vm::SL_ConvertToString(child.u.stringValue, inst);
        CopyTruncated(out.stringValue, sizeof(out.stringValue), s ? s : "");
        break;
    }
    case se::vm::kVarVector:
        if (child.u.vectorValue && IsReadableRange(child.u.vectorValue, sizeof(float) * 3u)) {
            out.vecValue[0] = child.u.vectorValue[0];
            out.vecValue[1] = child.u.vectorValue[1];
            out.vecValue[2] = child.u.vectorValue[2];
        }
        break;
    case se::vm::kVarPointer: {
        const unsigned int objId = child.u.pointerValue;
        if (objId != 0u) {
            const unsigned int objType = se::vm::GetObjectType(inst, objId);
            if (objType == se::vm::kObjTypeArray || objType == se::vm::kObjTypeStruct ||
                objType == se::vm::kObjTypeObject) {
                std::vector<se::vm::ChildVarEntry> sub;
                if (se::vm::ReadArrayOrStructChildren(inst, objId, sub)) {
                    out.arraySize = static_cast<std::uint32_t>(sub.size());
                }
            }
        }
        break;
    }
    default:
        break;
    }
}

void CountVmUsageSafe(int inst, std::uint32_t& outVars, std::uint32_t& outThreads) {
    outVars = 0u;
    outThreads = 0u;
    const auto* varBase = *reinterpret_cast<const std::uint8_t* const*>(
        kScrVarGlobAddr + static_cast<std::uintptr_t>(inst) * 0x80u);
    if (!varBase || !IsReadableRange(varBase, 16u)) return;
    const std::uint32_t childStart = (inst == 0) ? 0x6000u : 0x4002u;
    constexpr std::uint32_t kChildSlots = 0xFFFDu;
    const std::uint8_t* cur = varBase + static_cast<std::size_t>(childStart + 1u) * 16u;
    for (std::uint32_t i = 0u; i < kChildSlots; ++i) {
        const std::uint8_t flags = cur[8];
        if ((flags & 0x60u) != 0u) {
            ++outVars;
            if ((flags & 0x1Fu) == 0x0Au) {
                ++outThreads;
            }
        }
        cur += 16u;
    }
}

std::uint32_t CountPoolUsedSafe(int type, const se::pools::PoolSpec& spec, std::uint32_t cap) {
    void* poolPtr = DB_XAssetPool[type];
    if (!poolPtr || cap == 0u) return 0u;

    if (spec.header_offset > 0u && cap > 1u && spec.entry_stride > 0u) {
        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(poolPtr);
        const std::uintptr_t entriesBegin = base + spec.header_offset;
        const std::uintptr_t entriesEnd = entriesBegin + static_cast<std::uintptr_t>(cap) * spec.entry_stride;

        kSys_EnterCriticalSection(kCritSect_DB);
        std::uint32_t freeCount = 0u;
        void* node = *reinterpret_cast<void* const*>(base);
        while (node && freeCount < cap) {
            const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(node);
            if (addr < entriesBegin || addr >= entriesEnd) {
                break;
            }
            ++freeCount;
            node = *reinterpret_cast<void* const*>(addr);
        }
        kSys_LeaveCriticalSection(kCritSect_DB);

        return (freeCount <= cap) ? (cap - freeCount) : 0u;
    }

    const int linked = kDB_GetAllXAssetOfType(type, nullptr);
    return (linked > 0) ? static_cast<std::uint32_t>(linked) : 0u;
}

const char* SafeEntityStringField(const std::uint8_t* ent, std::size_t offset) {
    const std::uint16_t strId = *reinterpret_cast<const std::uint16_t*>(ent + offset);
    if (strId == 0u) return "";
    const char* s = se::vm::SL_ConvertToString(strId, SCRIPTINSTANCE_SERVER);
    return (s && IsLikelyCString(s)) ? s : "";
}

// =========================================================================
// LmseDebugApi C Implementation
// =========================================================================

int LMSE_CALL Api_Debug_ReloadScript(const char* scriptPath, char* outErrorBuf, uint32_t outErrorCap) {
    return ReloadScriptInternal(scriptPath, outErrorBuf, outErrorCap) ? 1 : 0;
}

uint32_t LMSE_CALL Api_Debug_ListThreads(int32_t scriptInstance, LmseDebugThreadInfo* outThreads, uint32_t maxThreads) {
    if ((scriptInstance != 0 && scriptInstance != 1) || !outThreads || maxThreads == 0u) return 0u;
    const scriptInstance_t inst = static_cast<scriptInstance_t>(scriptInstance);
    if (!se::vm::IsVmActive(inst)) return 0u;

    const char* progBegin = gScrVarPub[inst].programBuffer;
    const char* progEnd = gScrVarPub[inst].endScriptBuffer;
    uint32_t written = 0u;

    // 1. Active call stack frames
    const int fnCount = gScrVmPub[inst].function_count;
    if (fnCount > 0 && fnCount <= 32) {
        for (int i = fnCount - 1; i >= 0 && written < maxThreads; --i) {
            const auto& fs = gScrVmPub[inst].function_frame_start[i].fs;
            const char* pos = fs.pos;
            if (!pos || pos <= progBegin || pos >= progEnd) continue;

            const auto origin = SE_ResolveCodePos(inst, pos);
            LmseDebugThreadInfo& dst = outThreads[written++];
            std::memset(&dst, 0, sizeof(dst));
            dst.structSize = sizeof(LmseDebugThreadInfo);
            dst.scriptInstance = scriptInstance;
            dst.threadId = fs.localId;
            dst.isActive = 1;
            dst.stackDepth = static_cast<uint32_t>(i + 1);
            dst.codePosOffset = origin.offset;
            dst.line = origin.line;
            dst.column = origin.column;
            CopyTruncated(dst.file, sizeof(dst.file), origin.file.c_str());
        }
    }

    // 2. Suspended VAR_STACK threads in gScrVarGlob
    const auto* varBase = *reinterpret_cast<const std::uint8_t* const*>(
        kScrVarGlobAddr + static_cast<std::uintptr_t>(inst) * 0x80u);
    if (varBase && IsReadableRange(varBase, 16u)) {
        const std::uint32_t childStart = (inst == SCRIPTINSTANCE_SERVER) ? 0x6000u : 0x4002u;
        constexpr std::uint32_t kChildSlots = 0xFFFDu;
        const std::uint8_t* cur = varBase + static_cast<std::size_t>(childStart + 1u) * 16u;
        for (std::uint32_t i = 0u; i < kChildSlots && written < maxThreads; ++i) {
            const std::uint8_t flags = cur[8];
            if ((flags & 0x60u) != 0u && (flags & 0x1Fu) == 0x0Au) {
                const auto* stackBuf = *reinterpret_cast<const std::uint8_t* const*>(cur + 4u);
                if (stackBuf && IsReadableRange(stackBuf, 4u)) {
                    const char* pos = *reinterpret_cast<const char* const*>(stackBuf);
                    if (pos && pos > progBegin && pos < progEnd) {
                        const auto origin = SE_ResolveCodePos(inst, pos);
                        LmseDebugThreadInfo& dst = outThreads[written++];
                        std::memset(&dst, 0, sizeof(dst));
                        dst.structSize = sizeof(LmseDebugThreadInfo);
                        dst.scriptInstance = scriptInstance;
                        dst.threadId = childStart + 1u + i;
                        dst.isActive = 0;
                        dst.stackDepth = 1u;
                        dst.codePosOffset = origin.offset;
                        dst.line = origin.line;
                        dst.column = origin.column;
                        CopyTruncated(dst.file, sizeof(dst.file), origin.file.c_str());
                    }
                }
            }
            cur += 16u;
        }
    }

    return written;
}

struct RawStackFrame {
    const char* pos = nullptr;
    unsigned int localId = 0u;
    std::uint32_t stackDepth = 0u;
};

uint32_t CaptureRawStackFramesSeh(scriptInstance_t inst,
                                  bool pausedHere,
                                  std::uintptr_t pausedCodePos,
                                  unsigned int pausedLocalId,
                                  RawStackFrame* outFrames,
                                  uint32_t maxFrames) {
    if (!outFrames || maxFrames == 0u) return 0u;
    uint32_t count = 0u;
    __try {
        const char* progBegin = gScrVarPub[inst].programBuffer;
        const char* progEnd = gScrVarPub[inst].endScriptBuffer;
        if (!progBegin || !progEnd || progEnd <= progBegin) return 0u;

        const int fnCount = gScrVmPub[inst].function_count;
        if (fnCount <= 0 || fnCount > 32) return 0u;

        for (int i = fnCount - 1; i >= 0 && count < maxFrames; --i) {
            const auto& fs = gScrVmPub[inst].function_frame_start[i].fs;
            const char* pos = fs.pos;
            unsigned int localId = fs.localId;

            if (count == 0u && pausedHere) {
                if (pausedCodePos != 0u) {
                    pos = reinterpret_cast<const char*>(pausedCodePos);
                }
                if (pausedLocalId != 0u) {
                    localId = pausedLocalId;
                }
            }
            if (!pos || pos <= progBegin || pos >= progEnd) continue;

            outFrames[count].pos = pos;
            outFrames[count].localId = localId;
            outFrames[count].stackDepth = static_cast<std::uint32_t>(i + 1);
            ++count;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0u;
    }
    return count;
}

uint32_t LMSE_CALL Api_Debug_GetStackTrace(int32_t scriptInstance, LmseDebugThreadInfo* outFrames, uint32_t maxFrames) {
    if ((scriptInstance != 0 && scriptInstance != 1) || !outFrames || maxFrames == 0u) return 0u;
    const scriptInstance_t inst = static_cast<scriptInstance_t>(scriptInstance);
    if (!se::vm::IsVmActive(inst)) return 0u;

    const auto pausedCtx = se::debugger::GlobalDebugger().GetPausedContext();
    const bool pausedHere = pausedCtx.paused && pausedCtx.script_instance == scriptInstance;

    RawStackFrame rawFrames[32]{};
    const uint32_t cap = (maxFrames < 32u) ? maxFrames : 32u;
    const uint32_t captured = CaptureRawStackFramesSeh(
        inst, pausedHere, pausedCtx.codepos, pausedCtx.local_id, rawFrames, cap);

    uint32_t written = 0u;
    for (uint32_t i = 0u; i < captured && written < maxFrames; ++i) {
        const auto origin = SE_ResolveCodePos(inst, rawFrames[i].pos);
        LmseDebugThreadInfo& dst = outFrames[written++];
        std::memset(&dst, 0, sizeof(dst));
        dst.structSize = sizeof(LmseDebugThreadInfo);
        dst.scriptInstance = scriptInstance;
        dst.threadId = rawFrames[i].localId;
        dst.isActive = 1;
        dst.stackDepth = rawFrames[i].stackDepth;
        dst.codePosOffset = origin.offset;
        dst.line = origin.line;
        dst.column = origin.column;
        CopyTruncated(dst.file, sizeof(dst.file), origin.file.c_str());
    }

    return written;
}

uint32_t LMSE_CALL Api_Debug_InspectLocalVars(int32_t scriptInstance, uint32_t frameIndex,
                                              LmseDebugVarInfo* outVars, uint32_t maxVars) {
    if ((scriptInstance != 0 && scriptInstance != 1) || !outVars || maxVars == 0u) return 0u;
    const scriptInstance_t inst = static_cast<scriptInstance_t>(scriptInstance);
    if (!se::vm::IsVmActive(inst)) return 0u;

    const int fnCount = gScrVmPub[inst].function_count;
    if (fnCount <= 0 || fnCount > 32 || frameIndex >= static_cast<uint32_t>(fnCount)) {
        return 0u;
    }

    const int idx = fnCount - 1 - static_cast<int>(frameIndex);
    unsigned int localId = gScrVmPub[inst].function_frame_start[idx].fs.localId;

    const auto pausedCtx = se::debugger::GlobalDebugger().GetPausedContext();
    if (frameIndex == 0u && pausedCtx.paused && pausedCtx.script_instance == scriptInstance && pausedCtx.local_id != 0u) {
        localId = pausedCtx.local_id;
    }
    if (localId == 0u) return 0u;

    std::vector<se::vm::ChildVarEntry> children;
    if (!se::vm::ReadArrayOrStructChildren(inst, localId, children)) {
        return 0u;
    }

    std::vector<std::uint16_t> canonicalRevCache;
    uint32_t written = 0u;
    for (const auto& child : children) {
        if (written >= maxVars) break;
        FillVarInfoFromChild(inst, child, outVars[written++], &canonicalRevCache);
    }
    return written;
}

uint32_t LMSE_CALL Api_Debug_InspectEntityFields(int32_t entNum, LmseDebugVarInfo* outFields, uint32_t maxFields) {
    if (entNum < 0 || entNum >= MAX_GENTITIES || !outFields || maxFields == 0u) return 0u;
    if (!se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) return 0u;

    const auto* ent = reinterpret_cast<const std::uint8_t*>(
        kGEntitiesBaseAddr + static_cast<std::size_t>(entNum) * kGEntityStride);
    if (!IsReadableRange(ent, kGEntityStride)) return 0u;

    uint32_t written = 0u;
    auto pushInt = [&](const char* name, int val) {
        if (written >= maxFields) return;
        auto& f = outFields[written++];
        std::memset(&f, 0, sizeof(f));
        f.structSize = sizeof(LmseDebugVarInfo);
        f.varType = se::vm::kVarInteger;
        f.intValue = val;
        f.entNum = entNum;
        CopyTruncated(f.name, sizeof(f.name), name);
    };
    auto pushStr = [&](const char* name, const char* val) {
        if (written >= maxFields) return;
        auto& f = outFields[written++];
        std::memset(&f, 0, sizeof(f));
        f.structSize = sizeof(LmseDebugVarInfo);
        f.varType = se::vm::kVarString;
        f.entNum = entNum;
        CopyTruncated(f.name, sizeof(f.name), name);
        CopyTruncated(f.stringValue, sizeof(f.stringValue), val ? val : "");
    };
    auto pushVec = [&](const char* name, const float* v3) {
        if (written >= maxFields) return;
        auto& f = outFields[written++];
        std::memset(&f, 0, sizeof(f));
        f.structSize = sizeof(LmseDebugVarInfo);
        f.varType = se::vm::kVarVector;
        f.entNum = entNum;
        f.vecValue[0] = v3[0];
        f.vecValue[1] = v3[1];
        f.vecValue[2] = v3[2];
        CopyTruncated(f.name, sizeof(f.name), name);
    };

    const int inUse = (ent[0xDDu] != 0u) ? 1 : 0;
    const auto* origin = reinterpret_cast<const float*>(ent + 0x11Cu);
    const auto* angles = reinterpret_cast<const float*>(ent + 0x128u);
    const int health = *reinterpret_cast<const int*>(ent + 0x184u);
    const int maxHealth = *reinterpret_cast<const int*>(ent + 0x188u);
    const char* className = SafeEntityStringField(ent, 0x15Cu);
    const char* targetName = SafeEntityStringField(ent, 0x164u);

    pushInt("entnum", entNum);
    pushInt("inuse", inUse);
    pushVec("origin", origin);
    pushVec("angles", angles);
    pushInt("health", health);
    pushInt("maxhealth", maxHealth);
    pushStr("classname", className);
    pushStr("targetname", targetName);

    // Append dynamic script fields attached to this entity via GetEntityId (entity field keys are canonical string IDs)
    if (inUse != 0) {
        const unsigned int entObjId = se::vm::GetEntityId(SCRIPTINSTANCE_SERVER, entNum, 0, 0);
        if (entObjId != 0u) {
            std::vector<se::vm::ChildVarEntry> children;
            if (se::vm::ReadArrayOrStructChildren(SCRIPTINSTANCE_SERVER, entObjId, children)) {
                std::vector<std::uint16_t> canonicalRevCache;
                for (const auto& child : children) {
                    if (written >= maxFields) break;
                    FillVarInfoFromChild(SCRIPTINSTANCE_SERVER, child, outFields[written], &canonicalRevCache);
                    outFields[written].entNum = entNum;
                    ++written;
                }
            }
        }
    }

    return written;
}

uint32_t LMSE_CALL Api_Debug_SetBreakpoint(int32_t scriptInstance, const char* file, uint32_t line) {
    if ((scriptInstance != 0 && scriptInstance != 1) || !file || !*file || line == 0u) return 0u;
    const std::string normFile = se::debugger::NormalizeBreakpointFile(file);
    const std::uintptr_t resolved = ResolveSourceLineToCodePos(
        static_cast<scriptInstance_t>(scriptInstance), normFile, line);
    return se::debugger::GlobalDebugger().AddBreakpoint(scriptInstance, normFile, line, resolved);
}

int LMSE_CALL Api_Debug_ClearBreakpoint(uint32_t breakpointId) {
    return se::debugger::GlobalDebugger().RemoveBreakpoint(breakpointId) ? 1 : 0;
}

void LMSE_CALL Api_Debug_ClearAllBreakpoints() {
    se::debugger::GlobalDebugger().ClearBreakpoints();
}

uint32_t LMSE_CALL Api_Debug_ListBreakpoints(LmseBreakpointInfo* outList, uint32_t maxCount) {
    if (!outList || maxCount == 0u) return 0u;
    const auto bps = se::debugger::GlobalDebugger().ListBreakpoints();
    uint32_t written = 0u;
    for (const auto& bp : bps) {
        if (written >= maxCount) break;
        auto& dst = outList[written++];
        std::memset(&dst, 0, sizeof(dst));
        dst.structSize = sizeof(LmseBreakpointInfo);
        dst.id = bp.id;
        dst.scriptInstance = bp.script_instance;
        dst.line = bp.line;
        dst.hitCount = bp.hit_count;
        dst.enabled = bp.enabled ? 1 : 0;
        CopyTruncated(dst.file, sizeof(dst.file), bp.file.c_str());
    }
    return written;
}

int LMSE_CALL Api_Debug_Continue() { return se::debugger::GlobalDebugger().Continue() ? 1 : 0; }
int LMSE_CALL Api_Debug_StepOver() { return se::debugger::GlobalDebugger().StepOver() ? 1 : 0; }
int LMSE_CALL Api_Debug_StepInto() { return se::debugger::GlobalDebugger().StepInto() ? 1 : 0; }
int LMSE_CALL Api_Debug_StepOut()  { return se::debugger::GlobalDebugger().StepOut() ? 1 : 0; }
int LMSE_CALL Api_Debug_IsPaused() { return se::debugger::GlobalDebugger().IsPaused() ? 1 : 0; }

uint32_t LMSE_CALL Api_Debug_RegisterBreakpointHitCb(LmseBreakpointHitCb cb, void* userData) {
    se::debugger::GlobalDebugger().SetTapFaultCallback(&SE_MarkPluginFaultedWithAddress);
    const std::uint32_t pluginId = SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb));
    return se::debugger::GlobalDebugger().RegisterBreakpointHitTap(cb, userData, pluginId);
}

uint32_t LMSE_CALL Api_Debug_RegisterConsoleOutputCb(LmseConsoleOutputCb cb, void* userData) {
    se::debugger::GlobalDebugger().SetTapFaultCallback(&SE_MarkPluginFaultedWithAddress);
    const std::uint32_t pluginId = SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb));
    return se::debugger::GlobalDebugger().RegisterConsoleTap(cb, userData, pluginId);
}

uint32_t LMSE_CALL Api_Debug_RegisterScriptReloadCb(LmseScriptReloadCb cb, void* userData) {
    se::debugger::GlobalDebugger().SetTapFaultCallback(&SE_MarkPluginFaultedWithAddress);
    const std::uint32_t pluginId = SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb));
    return se::debugger::GlobalDebugger().RegisterScriptReloadTap(cb, userData, pluginId);
}

int LMSE_CALL Api_Debug_UnregisterCallback(uint32_t handle) {
    return se::debugger::GlobalDebugger().UnregisterTap(handle) ? 1 : 0;
}

int LMSE_CALL Api_Debug_GetTelemetrySnapshot(LmseDebugTelemetrySnapshot* outSnapshot) {
    if (!outSnapshot) return 0;
    std::memset(outSnapshot, 0, sizeof(*outSnapshot));
    outSnapshot->structSize = sizeof(LmseDebugTelemetrySnapshot);

    // 1. All 43 asset pools
    outSnapshot->poolCount = static_cast<uint32_t>(se::pools::kAssetTypeCount);
    for (int i = 0; i < se::pools::kAssetTypeCount; ++i) {
        const se::pools::PoolSpec* spec = se::pools::GetPoolSpec(i);
        auto& dst = outSnapshot->pools[i];
        dst.structSize = sizeof(LmseDebugPoolInfo);
        dst.type = i;
        if (spec) {
            const std::uint32_t cap = static_cast<std::uint32_t>(g_poolSize[i]);
            dst.cap = cap;
            dst.stockCap = spec->stock_capacity;
            dst.used = CountPoolUsedSafe(i, *spec, cap);
            CopyTruncated(dst.name, sizeof(dst.name), spec->name);
        }
    }

    // 2. XAssetEntryPool
    outSnapshot->entryPoolUsed = static_cast<uint32_t>(*reinterpret_cast<const int*>(kEntryPoolUsedAddr));
    outSnapshot->entryPoolPeak = static_cast<uint32_t>(*reinterpret_cast<const int*>(kEntryPoolPeakAddr));
    outSnapshot->entryPoolCap  = se::pools::GetAssetEntryPoolCapacity();

    // 3. Entity stats
    const int svState = *reinterpret_cast<const int*>(kSvStateAddr);
    outSnapshot->maxEntities = MAX_GENTITIES;
    if (svState == 2) {
        const int rawNum = *reinterpret_cast<const int*>(kLevelNumEntitiesAddr);
        const int clamped = (rawNum < 0) ? 0 : ((rawNum > MAX_GENTITIES) ? MAX_GENTITIES : rawNum);
        outSnapshot->peakEntities = static_cast<uint32_t>(clamped);
        std::uint32_t activeEnts = 0u;
        for (int i = 0; i < clamped; ++i) {
            const auto* ent = reinterpret_cast<const std::uint8_t*>(
                kGEntitiesBaseAddr + static_cast<std::size_t>(i) * kGEntityStride);
            if (ent[0xDDu] != 0u) ++activeEnts;
        }
        outSnapshot->activeEntities = activeEnts;
    }

    // 4. String & configstring stats
    std::uint32_t slServer = 0u;
    std::uint32_t slClient = 0u;
    kSys_EnterCriticalSection(kCritSect_SL);
    const auto* srvTable = *reinterpret_cast<const std::uint32_t* const*>(kScrStringGlobAddr);
    if (srvTable) {
        for (std::uint32_t i = 1u; i < 0x8000u; ++i) {
            if ((srvTable[i * 2u] & 0x30000u) != 0u) ++slServer;
        }
    }
    const auto* cliTable = *reinterpret_cast<const std::uint32_t* const*>(kScrStringGlobAddr + 0x80u);
    if (cliTable) {
        for (std::uint32_t i = 1u; i < 0x4000u; ++i) {
            if ((cliTable[i * 2u] & 0x30000u) != 0u) ++slClient;
        }
    }
    kSys_LeaveCriticalSection(kCritSect_SL);

    outSnapshot->slServer = slServer;
    outSnapshot->slServerCap = 32767u;
    outSnapshot->slClient = slClient;
    outSnapshot->slClientCap = 16383u;
    outSnapshot->configStringsCap = static_cast<uint32_t>(kMaxConfigstrings);

    if (svState == 2) {
        std::uint32_t csUsed = 0u;
        const auto* csTable = reinterpret_cast<const std::uint16_t*>(kSvConfigstringsAddr);
        for (int i = 0; i < kMaxConfigstrings; ++i) {
            const std::uint16_t h = csTable[i];
            if (h == 0u) continue;
            const char* s = se::vm::SL_ConvertToString(h, SCRIPTINSTANCE_SERVER);
            if (s && *s) ++csUsed;
        }
        outSnapshot->configStrings = csUsed;
    }

    // 5. Memory & VM stats
    constexpr float kMiB = 1024.0f * 1024.0f;
    const bool pmemInit = (*reinterpret_cast<const std::uint8_t*>(kPMemInitializedAddr)) != 0u;
    const std::uint32_t pmemTotal = pmemInit ? *reinterpret_cast<const std::uint32_t*>(kPMemTotalSizeAddr) : 0u;
    const std::uint32_t pmemLow = pmemInit ? *reinterpret_cast<const std::uint32_t*>(kPMemLowPosAddr) : 0u;
    const std::uint32_t pmemHighPos = pmemInit ? *reinterpret_cast<const std::uint32_t*>(kPMemHighPosAddr) : 0u;
    const std::uint32_t pmemHighUsed = (pmemTotal >= pmemHighPos) ? (pmemTotal - pmemHighPos) : 0u;
    const std::uint32_t pmemUsed = pmemLow + pmemHighUsed;

    outSnapshot->pmemUsedMiB = static_cast<float>(pmemUsed) / kMiB;
    outSnapshot->pmemCapMiB = static_cast<float>(pmemTotal) / kMiB;
    outSnapshot->compilerArenaMiB = static_cast<float>(se::compiler_arena::GetTelemetry().total_bytes) / kMiB;

    std::uint32_t srvVars = 0u, srvThreads = 0u;
    std::uint32_t cliVars = 0u, cliThreads = 0u;
    CountVmUsageSafe(0, srvVars, srvThreads);
    CountVmUsageSafe(1, cliVars, cliThreads);
    outSnapshot->vmSrvVars = srvVars;
    outSnapshot->vmSrvThreads = srvThreads;
    outSnapshot->vmCliVars = cliVars;

    // 6. Frame / connection / player pose / map / active mod
    outSnapshot->fps = g_debugSmoothedFps.load(std::memory_order_relaxed);
    outSnapshot->connState = *reinterpret_cast<const int32_t*>(kClsStateAddr);
    outSnapshot->isPaused = se::debugger::GlobalDebugger().IsPaused() ? 1 : 0;

    // Player pose: prefer g_entities[0] when server is active, fallback to cg refdef
    bool poseFilled = false;
    if (svState == 2) {
        const auto* p0 = reinterpret_cast<const std::uint8_t*>(kGEntitiesBaseAddr);
        if (IsReadableRange(p0, kGEntityStride) && p0[0xDDu] != 0u) {
            const auto* org = reinterpret_cast<const float*>(p0 + 0x11Cu);
            const auto* ang = reinterpret_cast<const float*>(p0 + 0x128u);
            if (std::isfinite(org[0]) && std::isfinite(org[1]) && std::isfinite(org[2])) {
                outSnapshot->playerOrigin[0] = org[0];
                outSnapshot->playerOrigin[1] = org[1];
                outSnapshot->playerOrigin[2] = org[2];
                outSnapshot->playerAngles[0] = ang[0];
                outSnapshot->playerAngles[1] = ang[1];
                outSnapshot->playerAngles[2] = ang[2];
                poseFilled = true;
            }
        }
    }
    if (!poseFilled && outSnapshot->connState == 10) {
        const auto* cg = *reinterpret_cast<const std::uint8_t* const*>(kCgArrayPtrAddr);
        if (cg && IsReadableRange(cg + 0x8C120u, sizeof(float) * 3u)) {
            const auto* rdOrg = reinterpret_cast<const float*>(cg + 0x8C120u);
            outSnapshot->playerOrigin[0] = rdOrg[0];
            outSnapshot->playerOrigin[1] = rdOrg[1];
            outSnapshot->playerOrigin[2] = rdOrg[2];
        }
        if (cg && IsReadableRange(cg + 0xA4620u, sizeof(float) * 3u)) {
            const auto* rdAng = reinterpret_cast<const float*>(cg + 0xA4620u);
            outSnapshot->playerAngles[0] = rdAng[0];
            outSnapshot->playerAngles[1] = rdAng[1];
            outSnapshot->playerAngles[2] = rdAng[2];
        }
    }

    const char* mapName = Dvar_GetString("mapname");
    CopyTruncated(outSnapshot->mapName, sizeof(outSnapshot->mapName), mapName ? mapName : "");

    std::string activeMod;
    ResolveActiveModDir(activeMod);
    CopyTruncated(outSnapshot->activeMod, sizeof(outSnapshot->activeMod), activeMod.c_str());

    return 1;
}

const LmseDebugApi g_debugApi = {
    sizeof(LmseDebugApi),
    &Api_Debug_ReloadScript,
    &Api_Debug_ListThreads,
    &Api_Debug_GetStackTrace,
    &Api_Debug_InspectLocalVars,
    &Api_Debug_InspectEntityFields,
    &Api_Debug_SetBreakpoint,
    &Api_Debug_ClearBreakpoint,
    &Api_Debug_ClearAllBreakpoints,
    &Api_Debug_ListBreakpoints,
    &Api_Debug_Continue,
    &Api_Debug_StepOver,
    &Api_Debug_StepInto,
    &Api_Debug_StepOut,
    &Api_Debug_IsPaused,
    &Api_Debug_RegisterBreakpointHitCb,
    &Api_Debug_RegisterConsoleOutputCb,
    &Api_Debug_RegisterScriptReloadCb,
    &Api_Debug_UnregisterCallback,
    &Api_Debug_GetTelemetrySnapshot,
    &SE_DebugApi_SetEntityPose,
    &SE_DebugApi_SetEntityModel,
    &SE_DebugApi_SpawnTempEntity,
    &SE_DebugApi_DeleteEntity,
    &SE_DebugApi_TriggerFx,
    &SE_DebugApi_PlaySoundAlias,
    &SE_DebugApi_HotReloadAsset,
    &SE_DebugApi_GetProfilerSnapshot,
};

// =========================================================================
// Console Command: se_reloadscript <script_path>
// =========================================================================

void __cdecl Cmd_SE_ReloadScript_f() {
    if (Cmd_Argc() < 2) {
        Com_Printf(0, "Usage: se_reloadscript <script_path.gsc|script_path.csc>\n");
        return;
    }
    const char* arg = Cmd_Argv(1);
    char errBuf[512]{};
    ReloadScriptInternal(arg, errBuf, sizeof(errBuf));
}

// =========================================================================
// GSC / CSC Script Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ReloadScript() {
    if (se::vm::GetNumParam(Inst) < 1 || se::vm::GetType(0, Inst) != se::vm::kVarString) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* path = se::vm::GetString(0, Inst);
    char errBuf[512]{};
    const bool ok = ReloadScriptInternal(path, errBuf, sizeof(errBuf));
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_DebugGetThreadCount() {
    std::uint32_t vars = 0u;
    std::uint32_t threads = 0u;
    CountVmUsageSafe(static_cast<int>(Inst), vars, threads);
    const int activeFrames = se::vm::IsVmActive(Inst) ? gScrVmPub[Inst].function_count : 0;
    const int total = static_cast<int>(threads) + ((activeFrames > 0) ? 1 : 0);
    se::vm::AddInt(total, Inst);
}

void PushEntityInspectionArray(int entNum) {
    if (entNum < 0 || entNum >= MAX_GENTITIES) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    std::vector<LmseDebugVarInfo> fields(512u);
    const uint32_t count = Api_Debug_InspectEntityFields(entNum, fields.data(), static_cast<uint32_t>(fields.size()));
    if (count == 0u) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }

    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    int scriptFieldCount = 0;
    std::unordered_set<std::string> emittedKeys;
    emittedKeys.insert("script_field_count");

    for (uint32_t i = 0u; i < count; ++i) {
        const auto& f = fields[i];
        if (!IsValidFieldIdentifier(f.name)) continue;
        if (!emittedKeys.insert(f.name).second) continue;
        if (i >= 8u) ++scriptFieldCount;

        const unsigned int keyStr = se::vm::SL_GetString(f.name, 0, SCRIPTINSTANCE_SERVER);
        if (keyStr == 0u) continue;
        switch (f.varType) {
        case se::vm::kVarInteger:
            se::vm::AddInt(f.intValue, SCRIPTINSTANCE_SERVER);
            se::vm::AddArrayStringIndexed(keyStr, SCRIPTINSTANCE_SERVER);
            break;
        case se::vm::kVarFloat:
            se::vm::AddFloat(f.floatValue, SCRIPTINSTANCE_SERVER);
            se::vm::AddArrayStringIndexed(keyStr, SCRIPTINSTANCE_SERVER);
            break;
        case se::vm::kVarString:
        case se::vm::kVarIString:
            se::vm::AddString(f.stringValue, SCRIPTINSTANCE_SERVER);
            se::vm::AddArrayStringIndexed(keyStr, SCRIPTINSTANCE_SERVER);
            break;
        case se::vm::kVarVector:
            se::vm::AddVector(f.vecValue, SCRIPTINSTANCE_SERVER);
            se::vm::AddArrayStringIndexed(keyStr, SCRIPTINSTANCE_SERVER);
            break;
        default:
            break;
        }
        se::vm::SL_RemoveRefToString(SCRIPTINSTANCE_SERVER, keyStr);
    }

    se::vm::AddArrayKeyInt("script_field_count", scriptFieldCount, SCRIPTINSTANCE_SERVER);
}

void __cdecl Builtin_SE_DebugInspectEntity() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    int entNum = -1;
    const int t0 = se::vm::GetType(0, SCRIPTINSTANCE_SERVER);
    if (t0 == se::vm::kVarInteger) {
        entNum = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    } else if (t0 == se::vm::kVarPointer) {
        const unsigned int objId = se::vm::GetObject(0, SCRIPTINSTANCE_SERVER);
        if (objId != 0u && se::vm::GetObjectType(SCRIPTINSTANCE_SERVER, objId) == se::vm::kObjTypeEntity) {
            const scr_entref_t ref = se::vm::GetEntityRef(0, SCRIPTINSTANCE_SERVER);
            if (ref.classnum == 0) {
                entNum = static_cast<int>(ref.entnum);
            }
        }
    }
    PushEntityInspectionArray(entNum);
}

void __cdecl Method_SE_DebugInspectEntity(scr_entref_t entref) {
    if (entref.classnum != 0) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    PushEntityInspectionArray(static_cast<int>(entref.entnum));
}

} // namespace

// =========================================================================
// Exported Coordinator Integration Hooks
// =========================================================================

void SE_RegisterDebugBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    Register(Domain::ServerFunc, "se_reloadscript",
             reinterpret_cast<void*>(&Builtin_SE_ReloadScript<SCRIPTINSTANCE_SERVER>));
    Register(Domain::ClientFunc, "se_reloadscript",
             reinterpret_cast<void*>(&Builtin_SE_ReloadScript<SCRIPTINSTANCE_CLIENT>));

    Register(Domain::ServerFunc, "se_debuggetthreadcount",
             reinterpret_cast<void*>(&Builtin_SE_DebugGetThreadCount<SCRIPTINSTANCE_SERVER>));
    Register(Domain::ClientFunc, "se_debuggetthreadcount",
             reinterpret_cast<void*>(&Builtin_SE_DebugGetThreadCount<SCRIPTINSTANCE_CLIENT>));

    Register(Domain::ServerFunc, "se_debuginspectentity",
             reinterpret_cast<void*>(&Builtin_SE_DebugInspectEntity));
    Register(Domain::ServerMethod, "se_debuginspectentity",
             reinterpret_cast<void*>(&Method_SE_DebugInspectEntity));

    se::script_reg::RegisterFeature("hotreload");
    se::script_reg::RegisterFeature("live_debugger");
}

void SE_RegisterDebugCommands() {
    if (g_debugCommandsRegistered) return;
    g_debugCommandsRegistered = true;
    Cmd_AddCommandInternal("se_reloadscript", Cmd_SE_ReloadScript_f, &g_cmdReloadScript);
    SE_RegisterProfilerCommands();
    se::log::Info("debugger", "registered console command: se_reloadscript");
}

void SE_InstallDebugHooks() {
    if (g_debugHooksInstalled) return;
    g_debugHooksInstalled = true;
    se::debugger::GlobalDebugger().SetTapFaultCallback(&SE_MarkPluginFaultedWithAddress);

    // Verify all retail helper entry prologues before enabling hot-reload
    static constexpr std::uint8_t kExpScrAllocObject[16] = {
        0x56, 0x8B, 0x74, 0x24, 0x08, 0x8B, 0xC6, 0xE8, 0x14, 0xE5, 0x46, 0x00, 0x0F, 0xB7, 0xC0, 0x8D
    };
    static constexpr std::uint8_t kExpScrGetFuncHandle[16] = {
        0x8B, 0x44, 0x24, 0x08, 0x83, 0xEC, 0x08, 0x53, 0x55, 0x56, 0x8B, 0x74, 0x24, 0x18, 0x57, 0x50
    };
    static constexpr std::uint8_t kExpClearObject[16] = {
        0x53, 0x8B, 0x5C, 0x24, 0x08, 0x55, 0x8B, 0x6C, 0x24, 0x10, 0x56, 0x8B, 0xC3, 0xC1, 0xE0, 0x07
    };
    static constexpr std::uint8_t kExpRemoveRefToObject[16] = {
        0x56, 0x8B, 0x74, 0x24, 0x08, 0x57, 0x8B, 0x7C, 0x24, 0x10, 0x8B, 0xC6, 0xC1, 0xE0, 0x07, 0x8D
    };
    static constexpr std::uint8_t kExpTempMemoryReset[16] = {
        0xA1, 0x08, 0x65, 0x95, 0x03, 0x64, 0x8B, 0x0D, 0x2C, 0x00, 0x00, 0x00, 0x8B, 0x14, 0x81, 0x8B
    };
    static constexpr std::uint8_t kExpTempMallocAlign[16] = {
        0x8B, 0x44, 0x24, 0x04, 0x8B, 0x0D, 0x08, 0x65, 0x95, 0x03, 0x64, 0x8B, 0x15, 0x2C, 0x00, 0x00
    };

    const bool hAlloc  = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00438800u), kExpScrAllocObject, sizeof(kExpScrAllocObject));
    const bool hGetFn  = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x004E3470u), kExpScrGetFuncHandle, sizeof(kExpScrGetFuncHandle));
    const bool hClear  = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00603EA0u), kExpClearObject, sizeof(kExpClearObject));
    const bool hRemRef = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x005517B0u), kExpRemoveRefToObject, sizeof(kExpRemoveRefToObject));
    const bool hTmpRst = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x004458B0u), kExpTempMemoryReset, sizeof(kExpTempMemoryReset));
    const bool hTmpAlc = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00489170u), kExpTempMallocAlign, sizeof(kExpTempMallocAlign));
    g_helpersVerified = hAlloc && hGetFn && hClear && hRemRef && hTmpRst && hTmpAlc;

    // Exact 16-byte entry prologues for retail hooks
    static constexpr std::uint8_t kExpScrLoadScript[16] = {
        0xB8, 0x00, 0x38, 0x00, 0x00, 0xE8, 0x06, 0x44, 0x30, 0x00, 0x8B, 0x8C, 0x24, 0x08, 0x38, 0x00
    };
    static constexpr std::uint8_t kExpScrEndLoadScripts[16] = {
        0x53, 0x56, 0x57, 0x8B, 0x7C, 0x24, 0x10, 0x6A, 0x02, 0x57, 0xE8, 0xD1, 0x60, 0x1A, 0x00, 0x8B
    };
    static constexpr std::uint8_t kExpCompileError1[16] = {
        0x8B, 0x4C, 0x24, 0x0C, 0x81, 0xEC, 0x04, 0x08, 0x00, 0x00, 0x55, 0x56, 0x8D, 0x84, 0x24, 0x1C
    };
    static constexpr std::uint8_t kExpCompileError2[16] = {
        0x81, 0xEC, 0x00, 0x08, 0x00, 0x00, 0x56, 0x57, 0x68, 0xA8, 0xF7, 0x9C, 0x00, 0x6A, 0x18, 0xE8
    };
    static constexpr std::uint8_t kExpComError[16] = {
        0x56, 0x8B, 0x74, 0x24, 0x08, 0x83, 0xFE, 0x01, 0x74, 0x05, 0x83, 0xFE, 0x05, 0x75, 0x44, 0xE8
    };
    static constexpr std::uint8_t kExpComPrintSink[16] = {
        0x55, 0x8B, 0x6C, 0x24, 0x08, 0x83, 0xFD, 0x1F, 0x0F, 0x8D, 0x17, 0x01, 0x00, 0x00, 0x57, 0x8B
    };
    static constexpr std::uint8_t kExpVmDispatch[14] = {
        0x0F, 0xB6, 0x0B, 0x43, 0x89, 0x0C, 0xB5, 0x20, 0x1E, 0x2D, 0x03, 0x89, 0x5D, 0x5C
    };

    const bool okLoad = g_debugPatchGuard.VerifyAndDetour(
        "Scr_LoadScript", 0x00661AF0u, kExpScrLoadScript, sizeof(kExpScrLoadScript),
        reinterpret_cast<void*>(&hk_Scr_LoadScript), reinterpret_cast<void**>(&Scr_LoadScript_o));

    const bool okEndLoad = g_debugPatchGuard.VerifyAndDetour(
        "Scr_EndLoadScripts", 0x0040F200u, kExpScrEndLoadScripts, sizeof(kExpScrEndLoadScripts),
        reinterpret_cast<void*>(&hk_Scr_EndLoadScripts), reinterpret_cast<void**>(&Scr_EndLoadScripts_o));

    const bool okPrint = g_debugPatchGuard.VerifyAndDetour(
        "Com_PrintMessageSink", 0x0043C520u, kExpComPrintSink, sizeof(kExpComPrintSink),
        reinterpret_cast<void*>(&hk_Com_PrintMessageSink), reinterpret_cast<void**>(&Com_PrintMessageSink_o));

    bool okCe1 = false;
    bool okCe2 = false;
    bool okComErr = false;
    bool okVmDisp = false;

#if defined(_M_IX86)
    okCe1 = g_debugPatchGuard.VerifyAndDetour(
        "CompileError_004E21F0", 0x004E21F0u, kExpCompileError1, sizeof(kExpCompileError1),
        reinterpret_cast<void*>(&hk_CompileError1_Naked), &CompileError1_o);

    okCe2 = g_debugPatchGuard.VerifyAndDetour(
        "CompileError_0051BA60", 0x0051BA60u, kExpCompileError2, sizeof(kExpCompileError2),
        reinterpret_cast<void*>(&hk_CompileError2_Naked), &CompileError2_o);

    okComErr = g_debugPatchGuard.VerifyAndDetour(
        "Com_Error", 0x00651D90u, kExpComError, sizeof(kExpComError),
        reinterpret_cast<void*>(&hk_Com_Error_Naked), &Com_Error_o);

    const std::uintptr_t targetAddr = reinterpret_cast<std::uintptr_t>(&mfh_VM_Execute_0_OpcodeDispatch);
    const std::uint32_t rel = static_cast<std::uint32_t>(targetAddr - (0x008A8E06u + 5u));
    std::uint8_t jmpPatch[14] = {
        0xE9u, 0, 0, 0, 0,
        0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u
    };
    std::memcpy(jmpPatch + 1, &rel, sizeof(rel));
    okVmDisp = g_debugPatchGuard.VerifyAndPatchBytes(
        "VM_Execute_0_OpcodeDispatch", 0x008A8E06u,
        kExpVmDispatch, sizeof(kExpVmDispatch), jmpPatch, sizeof(jmpPatch));
#endif

    g_hotreloadErrorTrapReady = okCe1 && okCe2 && okComErr;

    se::log::Info("debugger",
        "debug/hotreload hooks installed load=%d endload=%d print=%d ce1=%d ce2=%d com_err=%d vm_disp=%d helpers=%d",
        okLoad ? 1 : 0, okEndLoad ? 1 : 0, okPrint ? 1 : 0,
        okCe1 ? 1 : 0, okCe2 ? 1 : 0, okComErr ? 1 : 0,
        okVmDisp ? 1 : 0, g_helpersVerified ? 1 : 0);
}

void SE_UninstallDebugHooks() {
    if (!g_debugHooksInstalled) return;
    g_se_hotreload_trap_active = 0u;
    g_hotreloadErrorTrapReady = false;
    se::debugger::GlobalDebugger().RequestEmergencyResume();
    se::debugger::GlobalDebugger().ResetAll();
    se::hotreload::GlobalHotReload().ResetAll();
    g_debugPatchGuard.RevertAll();
    g_debugHooksInstalled = false;
    se::log::Info("debugger", "debug/hotreload hooks uninstalled cleanly");
}

void SE_ShutdownDebug(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER && inst != SCRIPTINSTANCE_CLIENT) return;
    se::debugger::GlobalDebugger().OnMapShutdown(static_cast<int>(inst));
    se::hotreload::GlobalHotReload().ResetInstance(static_cast<int>(inst));
}

const LmseDebugApi* SE_GetDebugApi() {
    return &g_debugApi;
}

void SE_DebugRecordScriptFunction(int inst, const char* scriptPath, const char* funcName, std::uintptr_t codePos) {
    if (!scriptPath || !funcName || codePos == 0u) return;
    se::hotreload::GlobalHotReload().RecordOriginalFunction(inst, scriptPath, funcName, codePos);
}

void SE_DebugRecordFrameDelta(float dtSeconds) {
    if (dtSeconds > 0.0001f && dtSeconds < 2.0f) {
        const float cur = g_debugSmoothedFps.load(std::memory_order_relaxed);
        const float instFps = 1.0f / dtSeconds;
        const float next = (cur > 0.0f) ? (cur * 0.9f + instFps * 0.1f) : instFps;
        g_debugSmoothedFps.store(next, std::memory_order_relaxed);
    }
}
