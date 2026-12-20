#include "stdafx.h"
#include "se_vm_provenance.hpp"
#include "se_script_vm.hpp"

#include "../se_core/se_event_registry.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_script_detours.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr std::uintptr_t kScrVarGlobAddr = 0x032C8580u;
constexpr std::uintptr_t kScrParserGlobAddr = 0x03268380u;
constexpr std::uintptr_t kScrParserPubAddr = 0x032683ECu;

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

std::string NormalizeScriptFile(const char* raw) {
    if (!raw) return {};
    std::string out;
    for (std::size_t i = 0; i < 256u; ++i) {
        if (!IsReadableRange(raw + i, 1)) break;
        const char ch = raw[i];
        if (ch == '\0') break;
        out.push_back(ch == '\\' ? '/' : ch);
    }
    return out;
}

void CollectVmCounts(scriptInstance_t inst, std::uint32_t& outVars, std::uint32_t& outThreads) {
    outVars = 0;
    outThreads = 0;
    const auto* varBase = *reinterpret_cast<const std::uint8_t* const*>(
        kScrVarGlobAddr + static_cast<std::uintptr_t>(inst) * 0x80u);
    if (!varBase || !IsReadableRange(varBase, 16u)) return;
    const std::uint32_t childStart = (inst == SCRIPTINSTANCE_SERVER) ? 0x6000u : 0x4002u;
    constexpr std::uint32_t kChildSlots = 0xFFFDu;
    const std::uint8_t* cur = varBase + static_cast<std::size_t>(childStart + 1u) * 16u;
    for (std::uint32_t i = 0; i < kChildSlots; ++i) {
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

std::vector<std::string> CollectActiveThreadLocations(scriptInstance_t inst, unsigned int maxCount) {
    std::vector<std::string> out;
    if (!se::vm::IsVmActive(inst) || maxCount == 0) return out;
    if (maxCount > 256u) maxCount = 256u;

    const char* progBegin = gScrVarPub[inst].programBuffer;
    const char* progEnd = gScrVarPub[inst].endScriptBuffer;

    // 1. Active call frames currently on the VM stack (newest frame first)
    const int fnCount = gScrVmPub[inst].function_count;
    if (fnCount > 0 && fnCount <= 32) {
        for (int i = fnCount - 1; i >= 0 && out.size() < maxCount; --i) {
            const char* pos = gScrVmPub[inst].function_frame_start[i].fs.pos;
            if (pos && pos > progBegin && pos < progEnd) {
                out.push_back(SE_FormatOrigin(SE_ResolveCodePos(inst, pos)));
            }
        }
    }

    // 2. Suspended/waiting script threads in gScrVarGlob (VAR_STACK child slots)
    const auto* varBase = *reinterpret_cast<const std::uint8_t* const*>(
        kScrVarGlobAddr + static_cast<std::uintptr_t>(inst) * 0x80u);
    if (varBase && IsReadableRange(varBase, 16u)) {
        const std::uint32_t childStart = (inst == SCRIPTINSTANCE_SERVER) ? 0x6000u : 0x4002u;
        constexpr std::uint32_t kChildSlots = 0xFFFDu;
        const std::uint8_t* cur = varBase + static_cast<std::size_t>(childStart + 1u) * 16u;
        for (std::uint32_t i = 0; i < kChildSlots && out.size() < maxCount; ++i) {
            const std::uint8_t flags = cur[8];
            if ((flags & 0x60u) != 0u && (flags & 0x1Fu) == 0x0Au) {
                const auto* stackBuf = *reinterpret_cast<const std::uint8_t* const*>(cur + 4u);
                if (stackBuf && IsReadableRange(stackBuf, 4u)) {
                    const char* pos = *reinterpret_cast<const char* const*>(stackBuf);
                    if (pos && pos > progBegin && pos < progEnd) {
                        out.push_back(SE_FormatOrigin(SE_ResolveCodePos(inst, pos)));
                    }
                }
            }
            cur += 16u;
        }
    }
    return out;
}

void FormatStackForCrashBuf(scriptInstance_t inst, char* outBuf, std::size_t outCap) {
    if (!outBuf || outCap == 0) return;
    outBuf[0] = '\0';
    if (!se::vm::IsVmActive(inst)) return;
    const char* progBegin = gScrVarPub[inst].programBuffer;
    const char* progEnd = gScrVarPub[inst].endScriptBuffer;
    const int fnCount = gScrVmPub[inst].function_count;
    if (fnCount <= 0 || fnCount > 32) return;

    std::size_t posOut = 0;
    const int hdr = std::snprintf(outBuf, outCap, "%s depth=%d\n",
        (inst == SCRIPTINSTANCE_SERVER) ? "  [SERVER GSC]" : "  [CLIENT CSC]", fnCount);
    if (hdr > 0) posOut = (static_cast<std::size_t>(hdr) < outCap) ? static_cast<std::size_t>(hdr) : (outCap - 1u);

    for (int i = fnCount - 1; i >= 0 && posOut + 1u < outCap; --i) {
        const char* pc = gScrVmPub[inst].function_frame_start[i].fs.pos;
        if (pc && pc > progBegin && pc < progEnd) {
            const auto origin = SE_ResolveCodePos(inst, pc);
            int n = 0;
            if (origin.resolved && !origin.file.empty()) {
                n = std::snprintf(outBuf + posOut, outCap - posOut, "    #%d %s:%u:%u\n",
                    fnCount - 1 - i, origin.file.c_str(), origin.line, origin.column);
            } else {
                n = std::snprintf(outBuf + posOut, outCap - posOut, "    #%d @0x%X\n",
                    fnCount - 1 - i, origin.offset);
            }
            if (n > 0) {
                posOut += (static_cast<std::size_t>(n) < (outCap - posOut))
                    ? static_cast<std::size_t>(n)
                    : (outCap - posOut - 1u);
            }
        }
    }
}

void AppendCrashReportSafeSEH(char* srvBuf, std::size_t srvCap, char* cliBuf, std::size_t cliCap) {
    __try {
        FormatStackForCrashBuf(SCRIPTINSTANCE_SERVER, srvBuf, srvCap);
        FormatStackForCrashBuf(SCRIPTINSTANCE_CLIENT, cliBuf, cliCap);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        std::snprintf(srvBuf, srvCap, "  <VM stack unavailable during exception>\n");
        if (cliCap > 0) cliBuf[0] = '\0';
    }
}

} // namespace

SE_CodePosOrigin SE_ResolveCodePos(scriptInstance_t inst, const char* codePos) {
    SE_CodePosOrigin out{};
    if (!se::vm::IsVmActive(inst) || !codePos) {
        return out;
    }
    const char* progBegin = gScrVarPub[inst].programBuffer;
    const char* progEnd = gScrVarPub[inst].endScriptBuffer;
    if (codePos <= progBegin || codePos >= progEnd) {
        return out;
    }

    out.offset = static_cast<std::uint32_t>(codePos - progBegin);
    const char* prevPc = codePos - 1;

    const auto* parserGlob = reinterpret_cast<const scrParserGlob_t*>(
        kScrParserGlobAddr + static_cast<std::size_t>(inst) * sizeof(scrParserGlob_t));
    const auto* parserPub = reinterpret_cast<const scrParserPub_t*>(
        kScrParserPubAddr + static_cast<std::size_t>(inst) * sizeof(scrParserPub_t));

    if (!parserGlob->opcodeLookup || parserGlob->opcodeLookupLen == 0 ||
        !parserGlob->sourcePosLookup || !parserPub->sourceBufferLookup ||
        parserPub->sourceBufferLookupLen == 0) {
        return out;
    }
    if (!IsReadableRange(parserGlob->opcodeLookup, sizeof(OpcodeLookup)) ||
        !IsReadableRange(parserPub->sourceBufferLookup, sizeof(SourceBufferInfo))) {
        return out;
    }

    // Binary search for last OpcodeLookup entry with entry.codePos <= prevPc
    std::uint32_t low = 0;
    std::uint32_t high = parserGlob->opcodeLookupLen;
    while (low < high) {
        const std::uint32_t mid = low + (high - low) / 2u;
        const OpcodeLookup& entry = parserGlob->opcodeLookup[mid];
        if (entry.codePos <= prevPc) {
            low = mid + 1u;
        } else {
            high = mid;
        }
    }
    if (low == 0) {
        return out;
    }
    const OpcodeLookup& chosen = parserGlob->opcodeLookup[low - 1u];
    if (chosen.sourcePosCount == 0) {
        return out;
    }

    const SourceLookup& posEntry = parserGlob->sourcePosLookup[chosen.sourcePosIndex];
    const std::uint32_t sourcePos = posEntry.sourcePos;

    // Reverse scan sourceBufferLookup for last non-null codePos <= prevPc
    const SourceBufferInfo* chosenBuf = nullptr;
    for (std::uint32_t i = parserPub->sourceBufferLookupLen; i > 0; --i) {
        const SourceBufferInfo& sb = parserPub->sourceBufferLookup[i - 1u];
        if (sb.codePos && sb.codePos <= prevPc) {
            chosenBuf = &sb;
            break;
        }
    }
    if (!chosenBuf || !chosenBuf->buf || !chosenBuf->sourceBuf || chosenBuf->len < 0) {
        return out;
    }

    const std::uint32_t bufLen = static_cast<std::uint32_t>(chosenBuf->len);
    if (sourcePos > bufLen || (bufLen > 0 && !IsReadableRange(chosenBuf->sourceBuf, bufLen))) {
        return out;
    }

    out.file = NormalizeScriptFile(chosenBuf->buf);
    if (out.file.empty()) {
        return out;
    }

    // Compiler splits source lines with NUL bytes in sourceBuf
    std::uint32_t line = 1;
    std::uint32_t lastLineStart = 0;
    const auto* text = reinterpret_cast<const unsigned char*>(chosenBuf->sourceBuf);
    for (std::uint32_t i = 0; i < sourcePos; ++i) {
        if (text[i] == 0) {
            ++line;
            lastLineStart = i + 1u;
        }
    }
    out.line = line;
    out.column = sourcePos - lastLineStart + 1u;
    out.resolved = true;
    return out;
}

std::string SE_FormatOrigin(const SE_CodePosOrigin& origin) {
    char buf[320]{};
    if (origin.resolved && !origin.file.empty()) {
        std::snprintf(buf, sizeof(buf), "%s:%u:%u",
            origin.file.c_str(), origin.line, origin.column);
    } else {
        std::snprintf(buf, sizeof(buf), "@0x%X", origin.offset);
    }
    return buf;
}

std::string SE_BuildCrashVmStackReport() {
    char srvBuf[2048]{};
    char cliBuf[2048]{};
    AppendCrashReportSafeSEH(srvBuf, sizeof(srvBuf), cliBuf, sizeof(cliBuf));
    std::string out;
    if (srvBuf[0] != '\0') out += srvBuf;
    if (cliBuf[0] != '\0') out += cliBuf;
    return out;
}

void SE_DumpActiveThreadsConsole(scriptInstance_t inst, unsigned int maxCount) {
    const auto locs = CollectActiveThreadLocations(inst, maxCount);
    const char* tag = (inst == SCRIPTINSTANCE_SERVER) ? "server" : "client";
    std::uint32_t vars = 0, threads = 0;
    CollectVmCounts(inst, vars, threads);

    Com_Printf(0, "[LMSE/dumpthreads] inst=%s vars=%u/65533 threads=%u shown=%u\n",
        tag, vars, threads, static_cast<unsigned int>(locs.size()));
    const std::size_t preview = (locs.size() < 24u) ? locs.size() : 24u;
    for (std::size_t i = 0; i < preview; ++i) {
        Com_Printf(0, "  [%2u] %s\n", static_cast<unsigned int>(i), locs[i].c_str());
    }
    se::log::Info("vm_provenance", "dumpthreads inst=%s vars=%u threads=%u shown=%u first=%s",
        tag, vars, threads, static_cast<unsigned int>(locs.size()),
        locs.empty() ? "<none>" : locs[0].c_str());
    se::log::Flush();
}

void SE_Builtin_DumpActiveThreads(scriptInstance_t inst, unsigned int maxCount) {
    const auto locs = CollectActiveThreadLocations(inst, maxCount);
    se::log::Info("vm_provenance", "script_dumpthreads inst=%d count=%u first=%s",
        static_cast<int>(inst), static_cast<unsigned int>(locs.size()),
        locs.empty() ? "<none>" : locs[0].c_str());
    se::vm::MakeArray(inst);
    for (const auto& s : locs) {
        se::vm::AddString(s.c_str(), inst);
        se::vm::AddArray(inst);
    }
}

void SE_Builtin_PrintStackTrace(scriptInstance_t inst) {
    std::vector<std::string> frames;
    if (se::vm::IsVmActive(inst)) {
        const char* progBegin = gScrVarPub[inst].programBuffer;
        const char* progEnd = gScrVarPub[inst].endScriptBuffer;
        const int fnCount = gScrVmPub[inst].function_count;
        if (fnCount > 0 && fnCount <= 32) {
            for (int i = fnCount - 1; i >= 0; --i) {
                const char* pos = gScrVmPub[inst].function_frame_start[i].fs.pos;
                if (pos && pos > progBegin && pos < progEnd) {
                    frames.push_back(SE_FormatOrigin(SE_ResolveCodePos(inst, pos)));
                }
            }
        }
    }

    Com_Printf(0, "[LMSE/stacktrace] inst=%d depth=%u\n",
        static_cast<int>(inst), static_cast<unsigned int>(frames.size()));
    for (std::size_t i = 0; i < frames.size(); ++i) {
        Com_Printf(0, "  #%u %s\n", static_cast<unsigned int>(i), frames[i].c_str());
    }
    se::log::Info("vm_provenance", "stacktrace inst=%d depth=%u top=%s",
        static_cast<int>(inst), static_cast<unsigned int>(frames.size()),
        frames.empty() ? "<none>" : frames[0].c_str());

    se::vm::MakeArray(inst);
    for (const auto& f : frames) {
        se::vm::AddString(f.c_str(), inst);
        se::vm::AddArray(inst);
    }
}

void SE_Builtin_GetVMStats(scriptInstance_t inst) {
    std::uint32_t vars = 0, threads = 0;
    CollectVmCounts(inst, vars, threads);

    const std::uint32_t programBytes = se::vm::IsVmActive(inst)
        ? static_cast<std::uint32_t>(gScrVarPub[inst].endScriptBuffer - gScrVarPub[inst].programBuffer)
        : 0u;
    const auto* parserGlob = reinterpret_cast<const scrParserGlob_t*>(
        kScrParserGlobAddr + static_cast<std::size_t>(inst) * sizeof(scrParserGlob_t));
    const auto* parserPub = reinterpret_cast<const scrParserPub_t*>(
        kScrParserPubAddr + static_cast<std::size_t>(inst) * sizeof(scrParserPub_t));

    se::vm::MakeArray(inst);
    se::vm::AddArrayKeyInt("vars", static_cast<int>(vars), inst);
    se::vm::AddArrayKeyInt("vars_max", 65533, inst);
    se::vm::AddArrayKeyInt("threads", static_cast<int>(threads), inst);
    se::vm::AddArrayKeyInt("function_depth", gScrVmPub[inst].function_count, inst);
    se::vm::AddArrayKeyInt("program_bytes", static_cast<int>(programBytes), inst);
    se::vm::AddArrayKeyInt("source_buffers", static_cast<int>(parserPub->sourceBufferLookupLen), inst);
    se::vm::AddArrayKeyInt("opcodes", static_cast<int>(parserGlob->opcodeLookupLen), inst);
    se::vm::AddArrayKeyInt("detours", static_cast<int>(se::detours::ActiveDetourCount(static_cast<int>(inst))), inst);
    se::vm::AddArrayKeyInt("listeners", static_cast<int>(se::events::TotalListenerCount(static_cast<int>(inst))), inst);
}
