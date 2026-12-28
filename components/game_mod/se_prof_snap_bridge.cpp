#include "stdafx.h"
#include "se_prof_snap_bridge.hpp"
#include "se_debug_bridge.hpp"
#include "se_plugin_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_vm_provenance.hpp"

#include "../se_core/se_log.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_profiler.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../../sdk/include/lmse/lmse_api.h"

#include "../shared/imgui/imgui.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

// =========================================================================
// Verified Retail BlackOps.exe Addresses (0x00400000)
// Proofs: wave19_prof_snap.json, wave13_assets.json, wave3c_gameplay.json
// =========================================================================

using SetClientOrigin_t             = void(__cdecl*)(gentity_s* ent, const float* origin);
using SetClientViewAngle_t          = void(__cdecl*)(gentity_s* ent, const float* angles);
using SV_LinkEntity_t               = void(__cdecl*)(gentity_s* ent);
using G_TempEntity_t                = gentity_s*(__cdecl*)(const float* origin, int event);
using G_AddEvent_t                  = int(__cdecl*)(void* ent, int event, unsigned int eventParm);
using G_PlaySoundAlias_t            = void*(__cdecl*)(void* ent, unsigned int aliasHash, int notify, int tagHash);
using SND_HashName_t                = unsigned int(__cdecl*)(const char* name);
using SND_PlayByName_t              = int(__cdecl*)(const char* aliasName, int fadeTimeMs, float attenuation,
                                                    unsigned int entHandle, const float* origin,
                                                    const float* dir, bool notify);
using CG_PlaySoundAliasByNameWld_t  = void(__cdecl*)(int localClientNum, const float* origin, int fadeTimeMs,
                                                     int notify, float attenuation, const char* aliasName);
using DB_FindXAssetHeader_t         = XAssetHeader(__cdecl*)(XAssetType type, const char* name,
                                                             bool errorIfMissing, int waitTime);
using FX_PlayOrientedEffect_t       = int(__cdecl*)(int localClientNum, const void* def, int startMsec,
                                                    const float* origin, const float (*axis)[3]);
using AnglesToAxis_t                = void(__cdecl*)(const float* angles, float (*axis)[3]);
using GScr_GetMethod_t              = void*(__cdecl*)(const char** pName, int* type);
using Scr_EntMethod_t               = void(__cdecl*)(scr_entref_t entref);

const auto kSetClientOrigin            = reinterpret_cast<SetClientOrigin_t>(0x00646210u);
const auto kSetClientViewAngle         = reinterpret_cast<SetClientViewAngle_t>(0x00606320u);
const auto kSV_LinkEntity              = reinterpret_cast<SV_LinkEntity_t>(0x005C7350u);
const auto kG_TempEntity               = reinterpret_cast<G_TempEntity_t>(0x00456E70u);
const auto kG_AddEvent                 = reinterpret_cast<G_AddEvent_t>(0x004E2130u);
const auto kG_PlaySoundAlias           = reinterpret_cast<G_PlaySoundAlias_t>(0x00534A90u);
const auto kSND_HashName               = reinterpret_cast<SND_HashName_t>(0x00661B40u);
const auto kSND_PlayByName             = reinterpret_cast<SND_PlayByName_t>(0x005E5060u);
const auto kCG_PlaySoundAliasByNameWld = reinterpret_cast<CG_PlaySoundAliasByNameWld_t>(0x00527900u);
const auto kDB_FindXAssetHeader        = reinterpret_cast<DB_FindXAssetHeader_t>(0x00699370u);
const auto kFX_PlayOrientedEffect      = reinterpret_cast<FX_PlayOrientedEffect_t>(0x006816B0u);
const auto kAnglesToAxis               = reinterpret_cast<AnglesToAxis_t>(0x00442990u);
const auto kGScr_GetMethod             = reinterpret_cast<GScr_GetMethod_t>(0x0068A640u);

constexpr std::uintptr_t kSvStateAddr      = 0x027F7688u;
constexpr std::uintptr_t kLevelTimeAddr    = 0x01C04890u;
constexpr std::uintptr_t kClsRealtimeAddr  = 0x02B10CACu;
constexpr std::uintptr_t kGEntitiesBase    = 0x01A796F8u;
constexpr std::size_t    kGEntityStride    = 0x34Cu;
constexpr int            kWorldEntNum      = 1022;
constexpr int            kAssetTypeFx      = 28;

se::PatchGuard g_profilerPatchGuard;
dvar_s* g_seProfilerDvar = nullptr;
bool g_profilerHooksInstalled = false;
bool g_profilerCommandsRegistered = false;
std::atomic<bool> g_lastDvarEnabled{false};
std::atomic<bool> g_pendingDvarSyncFromUi{false};
std::atomic<bool> g_pendingDvarValueFromUi{false};

bool g_v3SetClientPoseVerified = false;
bool g_v3TempEntVerified = false;
bool g_v3FxVerified = false;
bool g_v3SoundVerified = false;
Scr_EntMethod_t g_stockDeleteMethod = nullptr;

// Per-instance cached codePos -> display name resolution to minimize active profiling cost
std::mutex g_nameCacheMutex;
std::array<std::unordered_map<std::uintptr_t, std::string>, se::profiler::kNumScriptInstances> g_nameCache;

// ImGui Profiler tab UI filter state
struct ProfilerTabUiState {
    int instFilter = -1; // -1 = all, 0 = server, 1 = client
    int sortMode = 0;    // 0 = self_us, 1 = inclusive_us, 2 = calls, 3 = max_us
    char filterBuf[64]{};
};

ProfilerTabUiState g_profUi{};

// =========================================================================
// Memory & String Safety Helpers
// =========================================================================

bool IsReadableRange(const void* ptr, std::size_t bytes) {
    if (!ptr || bytes == 0u) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(ptr, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
    const auto end = base + mbi.RegionSize;
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    return (addr >= base) && (addr + bytes >= addr) && (addr + bytes <= end);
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

int ClampU64ToInt(std::uint64_t v) noexcept {
    constexpr std::uint64_t kMaxInt = static_cast<std::uint64_t>((std::numeric_limits<int>::max)());
    return (v > kMaxInt) ? (std::numeric_limits<int>::max)() : static_cast<int>(v);
}

bool ContainsCaseInsensitive(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    auto it = std::search(
        hay.begin(), hay.end(), needle.begin(), needle.end(),
        [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) ==
                   std::tolower(static_cast<unsigned char>(b));
        });
    return it != hay.end();
}

std::string ToLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool EndsWithCaseInsensitive(std::string_view path, std::string_view ext) {
    if (path.size() < ext.size()) return false;
    const std::string tail = ToLowerAscii(path.substr(path.size() - ext.size()));
    return tail == ext;
}

void EnsureProfilerDvar() {
    if (!g_seProfilerDvar) {
        g_seProfilerDvar = Dvar_FindVar("se_profiler");
        if (!g_seProfilerDvar) {
            g_seProfilerDvar = Dvar_RegisterBool(
                "se_profiler", false, DVAR_EXTERNAL,
                "Enable LinkerMod-SE zero-overhead live GSC/CSC flamegraph profiler (0/1)");
        }
    }
}

void RequestProfilerDvarSyncFromUi(bool active) {
    g_pendingDvarValueFromUi.store(active, std::memory_order_relaxed);
    g_pendingDvarSyncFromUi.store(true, std::memory_order_release);
}

void SyncProfilerDvarFromEngine(bool active) {
    // Game-thread only: never call retail Dvar_SetBool from the D3D9 render thread.
    g_pendingDvarSyncFromUi.store(false, std::memory_order_release);
    EnsureProfilerDvar();
    g_lastDvarEnabled.store(active, std::memory_order_release);
    if (g_seProfilerDvar && g_seProfilerDvar->current.enabled != active) {
        Dvar_SetBool(g_seProfilerDvar, active);
    }
}

void SyncEngineFromProfilerDvar() {
    // Game-thread only: drain deferred UI requests before polling console DVAR edits.
    if (g_pendingDvarSyncFromUi.exchange(false, std::memory_order_acq_rel)) {
        const bool desired = g_pendingDvarValueFromUi.load(std::memory_order_acquire);
        SyncProfilerDvarFromEngine(desired);
        return;
    }

    EnsureProfilerDvar();
    if (!g_seProfilerDvar) return;
    const bool dvarEnabled = g_seProfilerDvar->current.enabled;
    const bool prevEnabled = g_lastDvarEnabled.exchange(dvarEnabled, std::memory_order_acq_rel);
    if (dvarEnabled != prevEnabled) {
        if (dvarEnabled) {
            se::profiler::StartProfiling();
        } else {
            se::profiler::StopProfiling();
        }
    }
}

std::string ResolveCachedCodePosLabel(int inst, std::uintptr_t codePos) {
    if (inst < 0 || inst >= se::profiler::kNumScriptInstances || codePos == 0u) {
        return "<unknown>";
    }
    {
        std::lock_guard<std::mutex> lock(g_nameCacheMutex);
        const auto& map = g_nameCache[static_cast<std::size_t>(inst)];
        auto it = map.find(codePos);
        if (it != map.end()) {
            return it->second;
        }
    }

    const scriptInstance_t sinst = static_cast<scriptInstance_t>(inst);
    std::string label;
    if (se::vm::IsVmActive(sinst)) {
        const SE_CodePosOrigin origin = SE_ResolveCodePos(sinst, reinterpret_cast<const char*>(codePos));
        if (origin.resolved && !origin.file.empty()) {
            label = origin.file + ":" + std::to_string(origin.line);
        }
    }
    if (label.empty()) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(codePos));
        label = buf;
    }

    {
        std::lock_guard<std::mutex> lock(g_nameCacheMutex);
        auto& map = g_nameCache[static_cast<std::size_t>(inst)];
        if (map.size() < 8192u) {
            map.emplace(codePos, label);
        }
    }
    return label;
}

void VerifyV3RetailHelpersOnce() {
    static constexpr std::uint8_t kExpSetClientOrigin[16] = {
        0x8B, 0x4C, 0x24, 0x08, 0xD9, 0x01, 0x56, 0x8B, 0x74, 0x24, 0x08, 0x8B, 0x86, 0x3C, 0x01, 0x00
    };
    static constexpr std::uint8_t kExpSetClientViewAngle[16] = {
        0x83, 0xEC, 0x0C, 0x8B, 0x44, 0x24, 0x14, 0xF3, 0x0F, 0x10, 0x00, 0xF3, 0x0F, 0x11, 0x04, 0x24
    };
    static constexpr std::uint8_t kExpGTempEntity[16] = {
        0xA1, 0x20, 0x17, 0x48, 0x02, 0x8B, 0x48, 0x18, 0x53, 0x8B, 0x5C, 0x24, 0x0C, 0x56, 0x57, 0x33
    };
    static constexpr std::uint8_t kExpGAddEvent[16] = {
        0x56, 0x8B, 0x74, 0x24, 0x08, 0x8B, 0x86, 0x3C, 0x01, 0x00, 0x00, 0x85, 0xC0, 0x74, 0x21, 0x8B
    };
    static constexpr std::uint8_t kExpFXPlayOriented[15] = {
        0x8B, 0x0D, 0xA4, 0x8B, 0xA4, 0x01, 0x89, 0x4C, 0x24, 0x04, 0xE9, 0x81, 0x57, 0xFA, 0xFF
    };
    static constexpr std::uint8_t kExpDBFindXAsset[16] = {
        0x83, 0xEC, 0x48, 0x33, 0xC0, 0x89, 0x04, 0x24, 0x89, 0x44, 0x24, 0x04, 0xB8, 0xE8, 0x3C, 0x9C
    };
    static constexpr std::uint8_t kExpSNDHashName[16] = {
        0x55, 0x8B, 0x6C, 0x24, 0x08, 0x85, 0xED, 0x74, 0x51, 0x80, 0x7D, 0x00, 0x00, 0x74, 0x4B, 0x8B
    };
    static constexpr std::uint8_t kExpGPlaySoundAlias[16] = {
        0x53, 0x8B, 0x5C, 0x24, 0x0C, 0x55, 0x8B, 0x6C, 0x24, 0x14, 0x56, 0x8B, 0x74, 0x24, 0x10, 0x57
    };
    static constexpr std::uint8_t kExpCGPlaySoundWld[16] = {
        0x8B, 0x44, 0x24, 0x18, 0x50, 0xE8, 0x76, 0xB9, 0x12, 0x00, 0xD9, 0x44, 0x24, 0x18, 0x8B, 0x54
    };
    static constexpr std::uint8_t kExpSNDPlayByName[16] = {
        0xE8, 0x2B, 0x64, 0xE7, 0xFF, 0x85, 0xC0, 0x74, 0x39, 0x8B, 0x44, 0x24, 0x1C, 0xD9, 0x44, 0x24
    };

    g_v3SetClientPoseVerified =
        se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00646210u), kExpSetClientOrigin, sizeof(kExpSetClientOrigin)) &&
        se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00606320u), kExpSetClientViewAngle, sizeof(kExpSetClientViewAngle));

    g_v3TempEntVerified =
        se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00456E70u), kExpGTempEntity, sizeof(kExpGTempEntity)) &&
        se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x004E2130u), kExpGAddEvent, sizeof(kExpGAddEvent));

    g_v3FxVerified =
        se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x006816B0u), kExpFXPlayOriented, sizeof(kExpFXPlayOriented)) &&
        se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00699370u), kExpDBFindXAsset, sizeof(kExpDBFindXAsset));

    g_v3SoundVerified =
        se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00661B40u), kExpSNDHashName, sizeof(kExpSNDHashName)) &&
        se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00534A90u), kExpGPlaySoundAlias, sizeof(kExpGPlaySoundAlias)) &&
        se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00527900u), kExpCGPlaySoundWld, sizeof(kExpCGPlaySoundWld)) &&
        se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x005E5060u), kExpSNDPlayByName, sizeof(kExpSNDPlayByName));
}

// =========================================================================
// Zero-Overhead x86 Mid-Function Call/Return Hooks (Non-Conflicting)
// - 0x008AAEAB (8 bytes): tail of VM_Execute_0_CallPush AFTER Wave 2's
//   0x008AAEA3..0x008AAEAA detour resolution so ebx is the final codePos.
// - 0x008A8EBD (13 bytes): OP_End frame pop.
// - 0x008A8F90 (13 bytes): OP_Return frame pop.
// - 0x008AB24D (13 bytes): OP_JumpBack watchdog abort frame pop.
// =========================================================================

extern "C" void __cdecl SE_ProfilerOnVmCallEnter_C(int inst, std::uintptr_t codePos) {
    SE_ProfilerOnVmCallEnter(inst, codePos);
}

extern "C" void __cdecl SE_ProfilerOnVmCallExit_C(int inst) {
    SE_ProfilerOnVmCallExit(inst);
}

#if defined(_M_IX86)
static const std::uintptr_t kVmCallPushReturnAddr    = 0x008AAEB3u;
static const std::uintptr_t kVmOpEndPopReturnAddr    = 0x008A8ECAu;
static const std::uintptr_t kVmOpReturnPopReturnAddr = 0x008A8F9Du;
static const std::uintptr_t kVmOpWatchdogReturnAddr  = 0x008AB25Au;

void __declspec(naked) mfh_VM_Profiler_CallPush() {
    __asm {
        cmp byte ptr [se::profiler::g_se_profiler_active], 0
        jz fast_path
        pushfd
        pushad
        push ebx
        push esi
        call SE_ProfilerOnVmCallEnter_C
        add esp, 8
        popad
        popfd
    fast_path:
        mov ecx, dword ptr [ebp + 0x70]
        inc dword ptr [ecx]
        add dword ptr [eax], 0x18
        jmp kVmCallPushReturnAddr
    }
}

void __declspec(naked) mfh_VM_Profiler_OpEndPop() {
    __asm {
        cmp byte ptr [se::profiler::g_se_profiler_active], 0
        jz fast_path
        pushfd
        pushad
        push esi
        call SE_ProfilerOnVmCallExit_C
        add esp, 4
        popad
        popfd
    fast_path:
        dec dword ptr [ebx + 0x032C8740]
        add dword ptr [ebx + 0x032C8744], -0x18
        jmp kVmOpEndPopReturnAddr
    }
}

void __declspec(naked) mfh_VM_Profiler_OpReturnPop() {
    __asm {
        cmp byte ptr [se::profiler::g_se_profiler_active], 0
        jz fast_path
        pushfd
        pushad
        push esi
        call SE_ProfilerOnVmCallExit_C
        add esp, 4
        popad
        popfd
    fast_path:
        dec dword ptr [ebx + 0x032C8740]
        add dword ptr [ebx + 0x032C8744], -0x18
        jmp kVmOpReturnPopReturnAddr
    }
}

void __declspec(naked) mfh_VM_Profiler_OpWatchdogPop() {
    __asm {
        cmp byte ptr [se::profiler::g_se_profiler_active], 0
        jz fast_path
        pushfd
        pushad
        push esi
        call SE_ProfilerOnVmCallExit_C
        add esp, 4
        popad
        popfd
    fast_path:
        dec dword ptr [ebx + 0x032C8740]
        add dword ptr [ebx + 0x032C8744], -0x18
        jmp kVmOpWatchdogReturnAddr
    }
}
#endif

// =========================================================================
// GSC / CSC Parameter Helpers
// =========================================================================

bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

int SafeFloatToInt(float v, int defVal) noexcept {
    if (!std::isfinite(v)) return defVal;
    const double d = static_cast<double>(v);
    if (d >= static_cast<double>((std::numeric_limits<int>::max)())) {
        return (std::numeric_limits<int>::max)();
    }
    if (d <= static_cast<double>((std::numeric_limits<int>::min)())) {
        return (std::numeric_limits<int>::min)();
    }
    return static_cast<int>(d);
}

bool TryReadFiniteFloatParam(scriptInstance_t inst, unsigned int idx, float& outVal) {
    if (idx >= se::vm::GetNumParam(inst)) return false;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(idx, inst);
        if (!std::isfinite(v)) return false;
        outVal = v;
        return true;
    }
    if (t == se::vm::kVarInteger) {
        outVal = static_cast<float>(se::vm::GetInt(idx, inst));
        return true;
    }
    return false;
}

bool ReadOptionalFiniteFloatParam(scriptInstance_t inst, unsigned int idx, float defVal, float& outVal) {
    if (idx >= se::vm::GetNumParam(inst) || se::vm::GetType(idx, inst) == se::vm::kVarUndefined) {
        outVal = defVal;
        return true;
    }
    return TryReadFiniteFloatParam(inst, idx, outVal);
}

int ReadIntParam(scriptInstance_t inst, unsigned int idx, int defVal) {
    if (idx >= se::vm::GetNumParam(inst)) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return SafeFloatToInt(se::vm::GetFloat(idx, inst), defVal);
    return defVal;
}

bool TryReadIntParam(scriptInstance_t inst, unsigned int idx, int& outVal) {
    if (idx >= se::vm::GetNumParam(inst)) return false;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) {
        outVal = se::vm::GetInt(idx, inst);
        return true;
    }
    if (t == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(idx, inst);
        if (!std::isfinite(v)) return false;
        outVal = SafeFloatToInt(v, 0);
        return true;
    }
    return false;
}

std::string ReadStringParam(scriptInstance_t inst, unsigned int idx, const char* defVal = "") {
    if (idx >= se::vm::GetNumParam(inst)) return defVal ? defVal : "";
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarString || t == se::vm::kVarIString) {
        const char* s = se::vm::GetString(idx, inst);
        return s ? s : "";
    }
    return defVal ? defVal : "";
}

bool ReadVec3Param(scriptInstance_t inst, unsigned int idx, float outVec[3]) {
    if (idx >= se::vm::GetNumParam(inst)) return false;
    if (se::vm::GetType(idx, inst) != se::vm::kVarVector) return false;
    se::vm::GetVector(idx, outVec, inst);
    return IsFiniteVec3(outVec);
}

// =========================================================================
// GSC / CSC Builtins: Flamegraph Profiler
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ProfileStart() {
    se::profiler::StartProfiling();
    SyncProfilerDvarFromEngine(true);
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ProfileStop() {
    se::profiler::StopProfiling();
    SyncProfilerDvarFromEngine(false);
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ProfileReset() {
    se::profiler::ResetProfilerSamples();
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ProfileMark() {
    const std::string label = ReadStringParam(Inst, 0u, "mark");
    se::profiler::RecordMark(label);
    se::vm::AddBool(se::profiler::IsProfiling(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ProfileGetReport() {
    int maxEntries = ReadIntParam(Inst, 0u, 32);
    if (maxEntries <= 0) maxEntries = 32;
    if (maxEntries > 256) maxEntries = 256;

    const auto top = se::profiler::GetTopFunctions(
        static_cast<int>(Inst), static_cast<std::size_t>(maxEntries), se::profiler::SortBy::SelfUs);

    se::vm::MakeArray(Inst);
    for (const auto& entry : top) {
        se::vm::MakeArray(Inst);
        se::vm::AddArrayKeyString("name", entry.name.c_str(), Inst);
        se::vm::AddArrayKeyInt("calls", ClampU64ToInt(entry.call_count), Inst);
        se::vm::AddArrayKeyInt("self_us", ClampU64ToInt(entry.self_us), Inst);
        se::vm::AddArrayKeyInt("inclusive_us", ClampU64ToInt(entry.inclusive_us), Inst);
        se::vm::AddArrayKeyInt("max_us", ClampU64ToInt(entry.max_single_us), Inst);
        se::vm::AddArray(Inst);
    }
}

// =========================================================================
// GSC / CSC Builtins: Cinematic Freecam & Catmull-Rom Spline
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_FreecamSetEnabled() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    int enabledInt = 0;
    if (!TryReadIntParam(Inst, 0u, enabledInt)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const bool enabled = (enabledInt != 0);
    float origin[3]{0.0f, 0.0f, 0.0f};
    float angles[3]{0.0f, 0.0f, 0.0f};
    bool hasOrigin = false;
    bool hasAngles = false;
    if (argc >= 2u && se::vm::GetType(1u, Inst) != se::vm::kVarUndefined) {
        if (!ReadVec3Param(Inst, 1u, origin)) {
            se::vm::AddBool(false, Inst);
            return;
        }
        hasOrigin = true;
    }
    if (argc >= 3u && se::vm::GetType(2u, Inst) != se::vm::kVarUndefined) {
        if (!ReadVec3Param(Inst, 2u, angles)) {
            se::vm::AddBool(false, Inst);
            return;
        }
        hasAngles = true;
    }
    float fov = -1.0f;
    if (!ReadOptionalFiniteFloatParam(Inst, 3u, -1.0f, fov)) {
        se::vm::AddBool(false, Inst);
        return;
    }

    se::profiler::SetFreecamEnabled(enabled,
                                    hasOrigin ? origin : nullptr,
                                    hasAngles ? angles : nullptr,
                                    fov);
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_FreecamAddSplinePoint() {
    float origin[3]{0.0f, 0.0f, 0.0f};
    float angles[3]{0.0f, 0.0f, 0.0f};
    if (!ReadVec3Param(Inst, 0u, origin) || !ReadVec3Param(Inst, 1u, angles)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    float fov = 65.0f;
    float timeSec = 0.0f;
    if (!ReadOptionalFiniteFloatParam(Inst, 2u, 65.0f, fov) ||
        !ReadOptionalFiniteFloatParam(Inst, 3u, 0.0f, timeSec)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const bool ok = se::profiler::AddSplinePoint(origin, angles, fov, timeSec);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_FreecamClearSpline() {
    se::profiler::ClearSpline();
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_FreecamPlaySpline() {
    const bool loop = ReadIntParam(Inst, 0u, 0) != 0;
    const bool ok = se::profiler::PlaySpline(loop);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_FreecamStopSpline() {
    se::profiler::StopSpline();
    se::vm::AddBool(true, Inst);
}

// =========================================================================
// GSC / CSC Builtins: Input / Pose Replay Engine
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ReplayStartRecord() {
    const int maxFrames = ReadIntParam(Inst, 0u, static_cast<int>(se::profiler::kDefaultReplayMaxFrames));
    const std::size_t cap = (maxFrames > 0)
        ? static_cast<std::size_t>(maxFrames)
        : se::profiler::kDefaultReplayMaxFrames;
    const bool ok = se::profiler::ReplayStartRecord(cap);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ReplayStop() {
    se::profiler::ReplayStop();
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ReplayPlay() {
    const bool ok = se::profiler::ReplayStartPlay();
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ReplayGetFrameCount() {
    se::vm::AddInt(static_cast<int>(se::profiler::ReplayGetFrameCount()), Inst);
}

} // namespace

// =========================================================================
// Coordinator Integration Entry Points
// =========================================================================

void SE_RegisterProfilerBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };

    // Flamegraph profiler builtins
    regBoth("se_profilestart",
            reinterpret_cast<void*>(&Builtin_SE_ProfileStart<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_ProfileStart<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_profilestop",
            reinterpret_cast<void*>(&Builtin_SE_ProfileStop<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_ProfileStop<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_profilereset",
            reinterpret_cast<void*>(&Builtin_SE_ProfileReset<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_ProfileReset<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_profilemark",
            reinterpret_cast<void*>(&Builtin_SE_ProfileMark<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_ProfileMark<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_profilegetreport",
            reinterpret_cast<void*>(&Builtin_SE_ProfileGetReport<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_ProfileGetReport<SCRIPTINSTANCE_CLIENT>));

    // Freecam & Catmull-Rom spline builtins
    regBoth("se_freecamsetenabled",
            reinterpret_cast<void*>(&Builtin_SE_FreecamSetEnabled<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_FreecamSetEnabled<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_freecamaddsplinepoint",
            reinterpret_cast<void*>(&Builtin_SE_FreecamAddSplinePoint<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_FreecamAddSplinePoint<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_freecamclearspline",
            reinterpret_cast<void*>(&Builtin_SE_FreecamClearSpline<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_FreecamClearSpline<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_freecamplayspline",
            reinterpret_cast<void*>(&Builtin_SE_FreecamPlaySpline<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_FreecamPlaySpline<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_freecamstopspline",
            reinterpret_cast<void*>(&Builtin_SE_FreecamStopSpline<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_FreecamStopSpline<SCRIPTINSTANCE_CLIENT>));

    // Deterministic replay builtins
    regBoth("se_replaystartrecord",
            reinterpret_cast<void*>(&Builtin_SE_ReplayStartRecord<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_ReplayStartRecord<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_replaystop",
            reinterpret_cast<void*>(&Builtin_SE_ReplayStop<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_ReplayStop<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_replayplay",
            reinterpret_cast<void*>(&Builtin_SE_ReplayPlay<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_ReplayPlay<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_replaygetframecount",
            reinterpret_cast<void*>(&Builtin_SE_ReplayGetFrameCount<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_ReplayGetFrameCount<SCRIPTINSTANCE_CLIENT>));

    se::script_reg::RegisterFeature("profiler");
    se::script_reg::RegisterFeature("freecam");
    se::script_reg::RegisterFeature("replay");
}

void SE_RegisterProfilerCommands() {
    if (g_profilerCommandsRegistered) return;
    g_profilerCommandsRegistered = true;
    EnsureProfilerDvar();
    se::log::Info("profiler", "registered dvar: se_profiler (0/1)");
}

void SE_InstallProfilerHooks() {
    if (g_profilerHooksInstalled) return;
    g_profilerHooksInstalled = true;

    VerifyV3RetailHelpersOnce();

    bool okCall = false;
    bool okEnd = false;
    bool okRet = false;
    bool okWd = false;

#if defined(_M_IX86)
    static constexpr std::uint8_t kExpCallPushTail[8] = {
        0x8B, 0x4D, 0x70, 0xFF, 0x01, 0x83, 0x00, 0x18
    };
    static constexpr std::uint8_t kExpFramePop[13] = {
        0xFF, 0x8B, 0x40, 0x87, 0x2C, 0x03, 0x83, 0x83, 0x44, 0x87, 0x2C, 0x03, 0xE8
    };

    auto makeJmpPatch8 = [](std::uintptr_t site, void* target, std::uint8_t (&out)[8]) {
        const std::uint32_t rel = static_cast<std::uint32_t>(
            reinterpret_cast<std::uintptr_t>(target) - (site + 5u));
        out[0] = 0xE9u;
        std::memcpy(out + 1, &rel, sizeof(rel));
        out[5] = 0x90u;
        out[6] = 0x90u;
        out[7] = 0x90u;
    };

    auto makeJmpPatch13 = [](std::uintptr_t site, void* target, std::uint8_t (&out)[13]) {
        const std::uint32_t rel = static_cast<std::uint32_t>(
            reinterpret_cast<std::uintptr_t>(target) - (site + 5u));
        out[0] = 0xE9u;
        std::memcpy(out + 1, &rel, sizeof(rel));
        for (std::size_t i = 5u; i < 13u; ++i) out[i] = 0x90u;
    };

    std::uint8_t callPatch[8]{};
    makeJmpPatch8(0x008AAEABu, reinterpret_cast<void*>(&mfh_VM_Profiler_CallPush), callPatch);
    okCall = g_profilerPatchGuard.VerifyAndPatchBytes(
        "VM_Execute_0_ProfilerCallPush", 0x008AAEABu,
        kExpCallPushTail, sizeof(kExpCallPushTail), callPatch, sizeof(callPatch));

    std::uint8_t endPatch[13]{};
    makeJmpPatch13(0x008A8EBDu, reinterpret_cast<void*>(&mfh_VM_Profiler_OpEndPop), endPatch);
    okEnd = g_profilerPatchGuard.VerifyAndPatchBytes(
        "VM_Execute_0_ProfilerOpEndPop", 0x008A8EBDu,
        kExpFramePop, sizeof(kExpFramePop), endPatch, sizeof(endPatch));

    std::uint8_t retPatch[13]{};
    makeJmpPatch13(0x008A8F90u, reinterpret_cast<void*>(&mfh_VM_Profiler_OpReturnPop), retPatch);
    okRet = g_profilerPatchGuard.VerifyAndPatchBytes(
        "VM_Execute_0_ProfilerOpReturnPop", 0x008A8F90u,
        kExpFramePop, sizeof(kExpFramePop), retPatch, sizeof(retPatch));

    std::uint8_t wdPatch[13]{};
    makeJmpPatch13(0x008AB24Du, reinterpret_cast<void*>(&mfh_VM_Profiler_OpWatchdogPop), wdPatch);
    okWd = g_profilerPatchGuard.VerifyAndPatchBytes(
        "VM_Execute_0_ProfilerOpWatchdogPop", 0x008AB24Du,
        kExpFramePop, sizeof(kExpFramePop), wdPatch, sizeof(wdPatch));
#endif

    se::log::Info("profiler",
        "hooks installed call=%d op_end=%d op_ret=%d op_wd=%d v3_pose=%d v3_temp=%d v3_fx=%d v3_snd=%d",
        okCall ? 1 : 0, okEnd ? 1 : 0, okRet ? 1 : 0, okWd ? 1 : 0,
        g_v3SetClientPoseVerified ? 1 : 0, g_v3TempEntVerified ? 1 : 0,
        g_v3FxVerified ? 1 : 0, g_v3SoundVerified ? 1 : 0);
}

void SE_UninstallProfilerHooks() {
    if (!g_profilerHooksInstalled) return;
    se::profiler::ResetAll();
    g_profilerPatchGuard.RevertAll();
    g_profilerHooksInstalled = false;
    {
        std::lock_guard<std::mutex> lock(g_nameCacheMutex);
        for (auto& m : g_nameCache) m.clear();
    }
    se::log::Info("profiler", "profiler hooks uninstalled cleanly");
}

void SE_ShutdownProfiler(scriptInstance_t inst) {
    if (inst == SCRIPTINSTANCE_SERVER || inst == SCRIPTINSTANCE_CLIENT) {
        const int idx = static_cast<int>(inst);
        if (inst == SCRIPTINSTANCE_SERVER) {
            se::profiler::StopProfiling();
            SyncProfilerDvarFromEngine(false);
        }
        se::profiler::ResetInstance(idx);
        {
            std::lock_guard<std::mutex> lock(g_nameCacheMutex);
            g_nameCache[static_cast<std::size_t>(idx)].clear();
        }
    }
    // Always stop freecam, splines, and replays cleanly on map shutdown / restart
    se::profiler::SetFreecamEnabled(false);
    se::profiler::ClearSpline();
    se::profiler::ReplayClear();
}

// =========================================================================
// VM Call / Exit & Per-Frame Entry Points
// =========================================================================

void SE_ProfilerOnVmCallEnter(int inst, std::uintptr_t codePos) {
    if (!se::profiler::IsProfiling()) {
        return;
    }
    const std::string label = ResolveCachedCodePosLabel(inst, codePos);
    se::profiler::EnterFrame(inst, codePos, label);
}

void SE_ProfilerOnVmCallExit(int inst) {
    if (!se::profiler::IsProfiling()) {
        return;
    }
    se::profiler::ExitFrame(inst);
}

void SE_ProfilerOnFrameEnd() {
    SyncEngineFromProfilerDvar();
    if (!se::profiler::IsProfiling()) {
        return;
    }
    se::profiler::CommitFrame();
}

// =========================================================================
// Freecam Camera Hook (Zero-Overhead Atomic Skip When Disabled)
// =========================================================================

bool SE_FreecamApplyToCalcView(float origin[3], float angles[3], float& fov, float dtSec) {
    if (!se::profiler::IsFreecamEnabled()) {
        return false;
    }
    return se::profiler::TickFreecam(dtSec, origin, angles, fov);
}

// =========================================================================
// 7th ImGui Dev Inspector Tab ("Profiler") inside se_devoverlay
// =========================================================================

void SE_ProfilerRenderImGuiTab() {
    if (!ImGui::BeginTabItem("Profiler")) {
        return;
    }

    // Do NOT call retail Dvar_SetBool / Dvar_RegisterBool on the D3D9 render thread;
    // defer DVAR sync to the game thread in SE_ProfilerOnFrameEnd().
    const bool active = se::profiler::IsProfiling();
    if (active) {
        if (ImGui::Button("Stop Profiling")) {
            se::profiler::StopProfiling();
            RequestProfilerDvarSyncFromUi(false);
        }
    } else {
        if (ImGui::Button("Start Profiling")) {
            se::profiler::StartProfiling();
            RequestProfilerDvarSyncFromUi(true);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset")) {
        se::profiler::ResetProfilerSamples();
    }
    ImGui::SameLine();
    ImGui::TextColored(active ? ImVec4(0.30f, 0.95f, 0.45f, 1.0f) : ImVec4(0.65f, 0.68f, 0.74f, 1.0f),
                       "%s  |  Samples: %llu",
                       active ? "RECORDING" : "IDLE",
                       static_cast<unsigned long long>(se::profiler::GetTotalSamples()));

    // Rolling 120-frame script time graph
    const auto history = se::profiler::GetFrameHistory();
    std::array<float, se::profiler::kFrameHistoryCapacity> totalMsPlot{};
    float maxMs = 1.0f;
    const std::size_t count = (std::min)(history.size(), totalMsPlot.size());
    for (std::size_t i = 0u; i < count; ++i) {
        const float ms = static_cast<float>(history[i].server_script_us + history[i].client_script_us) * 0.001f;
        totalMsPlot[i] = ms;
        if (ms > maxMs) maxMs = ms;
    }
    char plotOverlay[64]{};
    const float latestMs = (count > 0u) ? totalMsPlot[count - 1u] : 0.0f;
    std::snprintf(plotOverlay, sizeof(plotOverlay), "Script Frame: %.2f ms (peak %.2f ms)", latestMs, maxMs);
    ImGui::PlotHistogram("##prof_frame_hist", totalMsPlot.data(),
                         static_cast<int>((count > 0u) ? count : 1u),
                         0, plotOverlay, 0.0f, maxMs * 1.15f, ImVec2(-FLT_MIN, 48.0f));

    // Instance filter + Sort selector + Search
    ImGui::SetNextItemWidth(115.0f);
    static const char* kInstLabels[] = {"All VMs", "Server GSC", "Client CSC"};
    int instIdx = g_profUi.instFilter + 1;
    if (ImGui::Combo("##prof_inst", &instIdx, kInstLabels, 3)) {
        g_profUi.instFilter = instIdx - 1;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f);
    static const char* kSortLabels[] = {"Sort: Self us", "Sort: Incl us", "Sort: Calls", "Sort: Max us"};
    ImGui::Combo("##prof_sort", &g_profUi.sortMode, kSortLabels, 4);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##prof_filter", "Filter function...", g_profUi.filterBuf, sizeof(g_profUi.filterBuf));

    const auto sortBy = static_cast<se::profiler::SortBy>(g_profUi.sortMode);
    const auto top = se::profiler::GetTopFunctions(g_profUi.instFilter, 64u, sortBy);

    std::uint64_t totalSelf = 1u;
    for (const auto& f : top) {
        totalSelf += f.self_us;
    }

    if (ImGui::BeginTable("prof_tbl", 7,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                          ImVec2(0.0f, 185.0f))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Function", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("VM", ImGuiTableColumnFlags_WidthFixed, 34.0f);
        ImGui::TableSetupColumn("Calls", ImGuiTableColumnFlags_WidthFixed, 54.0f);
        ImGui::TableSetupColumn("Self us", ImGuiTableColumnFlags_WidthFixed, 68.0f);
        ImGui::TableSetupColumn("Incl us", ImGuiTableColumnFlags_WidthFixed, 68.0f);
        ImGui::TableSetupColumn("Max us", ImGuiTableColumnFlags_WidthFixed, 58.0f);
        ImGui::TableSetupColumn("Share", ImGuiTableColumnFlags_WidthFixed, 62.0f);
        ImGui::TableHeadersRow();

        for (const auto& row : top) {
            if (!ContainsCaseInsensitive(row.name, g_profUi.filterBuf)) continue;
            const float share = static_cast<float>(row.self_us) / static_cast<float>(totalSelf);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(row.name.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(row.script_instance == 0 ? "GSC" : "CSC");
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%llu", static_cast<unsigned long long>(row.call_count));
            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%llu", static_cast<unsigned long long>(row.self_us));
            ImGui::TableSetColumnIndex(4);
            ImGui::Text("%llu", static_cast<unsigned long long>(row.inclusive_us));
            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%llu", static_cast<unsigned long long>(row.max_single_us));
            ImGui::TableSetColumnIndex(6);
            ImGui::ProgressBar(share, ImVec2(-FLT_MIN, 0.0f));
        }
        ImGui::EndTable();
    }

    // Marks & Freecam/Replay summary footer
    const auto marks = se::profiler::GetMarks();
    if (!marks.empty() && ImGui::TreeNode("Profile Marks")) {
        for (const auto& m : marks) {
            ImGui::BulletText("+%.2f ms : %s",
                              static_cast<double>(m.delta_from_start_us) * 0.001,
                              m.label.c_str());
        }
        ImGui::TreePop();
    }

    const auto fc = se::profiler::GetFreecamState();
    ImGui::Separator();
    ImGui::TextDisabled("Freecam: %s (FOV %.1f)  |  Spline pts: %u (%s)  |  Replay: %u frames (%s)",
                        fc.enabled ? "ON" : "OFF", fc.fov,
                        static_cast<unsigned int>(se::profiler::GetSplinePointCount()),
                        fc.spline_playing ? (fc.spline_loop ? "LOOP" : "PLAY") : "STOP",
                        static_cast<unsigned int>(se::profiler::ReplayGetFrameCount()),
                        se::profiler::IsReplayRecording() ? "REC"
                            : (se::profiler::IsReplayPlaying() ? "PLAY" : "IDLE"));

    ImGui::EndTabItem();
}

// =========================================================================
// LmseDebugApi v3 Tail Callback Implementations
// =========================================================================

int LMSE_CALL SE_DebugApi_SetEntityPose(int32_t entNum, const float origin[3], const float angles[3]) {
    if (entNum < 0 || entNum >= MAX_GENTITIES || (!origin && !angles)) {
        return 0;
    }
    if ((origin && !IsFiniteVec3(origin)) || (angles && !IsFiniteVec3(angles))) {
        return 0;
    }
    const int svState = *reinterpret_cast<const int*>(kSvStateAddr);
    if (svState != 2) {
        return 0;
    }

    auto* entBytes = reinterpret_cast<std::uint8_t*>(
        kGEntitiesBase + static_cast<std::size_t>(entNum) * kGEntityStride);
    if (!IsReadableRange(entBytes, kGEntityStride) || entBytes[0xDDu] == 0u) {
        return 0;
    }

    auto* ent = reinterpret_cast<gentity_s*>(entBytes);
    if (ent->client != nullptr && g_v3SetClientPoseVerified) {
        if (origin) {
            kSetClientOrigin(ent, origin);
        }
        if (angles) {
            kSetClientViewAngle(ent, angles);
        }
        return 1;
    }

    if (origin) {
        auto* dstOrg = reinterpret_cast<float*>(entBytes + 0x11Cu);
        dstOrg[0] = origin[0];
        dstOrg[1] = origin[1];
        dstOrg[2] = origin[2];
    }
    if (angles) {
        auto* dstAng = reinterpret_cast<float*>(entBytes + 0x128u);
        dstAng[0] = angles[0];
        dstAng[1] = angles[1];
        dstAng[2] = angles[2];
    }
    kSV_LinkEntity(ent);
    return 1;
}

int LMSE_CALL SE_DebugApi_SetEntityModel(int32_t entNum, const char* modelName) {
    if (entNum < 0 || entNum >= MAX_GENTITIES || !modelName || !*modelName) {
        return 0;
    }
    const int svState = *reinterpret_cast<const int*>(kSvStateAddr);
    if (svState != 2) {
        return 0;
    }

    auto* entBytes = reinterpret_cast<std::uint8_t*>(
        kGEntitiesBase + static_cast<std::size_t>(entNum) * kGEntityStride);
    if (!IsReadableRange(entBytes, kGEntityStride) || entBytes[0xDDu] == 0u) {
        return 0;
    }

    const int modelIdx = G_ModelIndex(modelName);
    if (modelIdx <= 0 || modelIdx > 0xFFFF) {
        return 0;
    }
    *reinterpret_cast<std::uint16_t*>(entBytes + 0x154u) = static_cast<std::uint16_t>(modelIdx);
    kSV_LinkEntity(reinterpret_cast<gentity_s*>(entBytes));
    return 1;
}

int32_t LMSE_CALL SE_DebugApi_SpawnTempEntity(const float origin[3], int32_t eventId, uint32_t eventParm) {
    if (!origin || !IsFiniteVec3(origin) || eventId < 0 || !g_v3TempEntVerified) {
        return -1;
    }
    const int svState = *reinterpret_cast<const int*>(kSvStateAddr);
    if (svState != 2) {
        return -1;
    }

    gentity_s* ent = kG_TempEntity(origin, eventId);
    if (!ent) {
        return -1;
    }
    if (eventParm != 0u) {
        kG_AddEvent(ent, eventId, eventParm);
    }
    return ent->s.number;
}

int LMSE_CALL SE_DebugApi_DeleteEntity(int32_t entNum) {
    if (entNum < 0 || entNum >= MAX_GENTITIES || entNum == kWorldEntNum) {
        return 0;
    }
    const int svState = *reinterpret_cast<const int*>(kSvStateAddr);
    if (svState != 2 || !se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        return 0;
    }

    auto* entBytes = reinterpret_cast<std::uint8_t*>(
        kGEntitiesBase + static_cast<std::size_t>(entNum) * kGEntityStride);
    if (!IsReadableRange(entBytes, kGEntityStride) || entBytes[0xDDu] == 0u) {
        return 0;
    }
    auto* ent = reinterpret_cast<gentity_s*>(entBytes);
    if (ent->client != nullptr) {
        // Refuse deleting live player client entities for safety
        return 0;
    }

    if (!g_stockDeleteMethod) {
        const char* methName = "delete";
        int methType = 0;
        g_stockDeleteMethod = reinterpret_cast<Scr_EntMethod_t>(kGScr_GetMethod(&methName, &methType));
    }
    if (!g_stockDeleteMethod) {
        return 0;
    }

    scr_entref_t ref{};
    ref.entnum = static_cast<unsigned short>(entNum);
    ref.classnum = 0u;
    auto& inParamCount = *reinterpret_cast<std::uint32_t*>(
        reinterpret_cast<std::uint8_t*>(&gScrVmPub[SCRIPTINSTANCE_SERVER]) + 0x1Cu);
    const std::uint32_t savedInParams = inParamCount;
    inParamCount = 0u;
    g_stockDeleteMethod(ref);
    inParamCount = savedInParams;
    return 1;
}

int LMSE_CALL SE_DebugApi_TriggerFx(const char* fxName, const float origin[3], const float angles[3]) {
    if (!fxName || !*fxName || !origin || !IsFiniteVec3(origin) ||
        (angles && !IsFiniteVec3(angles)) || !g_v3FxVerified) {
        return 0;
    }

    const XAssetHeader hdr = kDB_FindXAssetHeader(
        static_cast<XAssetType>(kAssetTypeFx), fxName, false, -1);
    if (!hdr.data) {
        return 0;
    }

    float defaultAngles[3]{0.0f, 0.0f, 0.0f};
    float axis[3][3]{};
    kAnglesToAxis(angles ? angles : defaultAngles, axis);

    const int svState = *reinterpret_cast<const int*>(kSvStateAddr);
    const int startMsec = (svState == 2)
        ? *reinterpret_cast<const int*>(kLevelTimeAddr)
        : *reinterpret_cast<const int*>(kClsRealtimeAddr);

    const int handle = kFX_PlayOrientedEffect(0, hdr.data, startMsec, origin, axis);
    return (handle != 0) ? 1 : 0;
}

int LMSE_CALL SE_DebugApi_PlaySoundAlias(const char* aliasName, const float origin[3], int32_t entNum) {
    if (!aliasName || !*aliasName || !g_v3SoundVerified) {
        return 0;
    }

    const int svState = *reinterpret_cast<const int*>(kSvStateAddr);
    if (entNum >= 0 && entNum < MAX_GENTITIES && svState == 2) {
        auto* entBytes = reinterpret_cast<std::uint8_t*>(
            kGEntitiesBase + static_cast<std::size_t>(entNum) * kGEntityStride);
        if (IsReadableRange(entBytes, kGEntityStride) && entBytes[0xDDu] != 0u) {
            const unsigned int hash = kSND_HashName(aliasName);
            if (hash == 0u) return 0;
            return (kG_PlaySoundAlias(entBytes, hash, 0, 0) != nullptr) ? 1 : 0;
        }
    }

    if (origin != nullptr) {
        if (!IsFiniteVec3(origin)) {
            return 0;
        }
        kCG_PlaySoundAliasByNameWld(0, origin, 0, 0, 1.0f, aliasName);
        return 1;
    }

    // 2D local UI sound playback (entHandle = 0x200FFF)
    return (kSND_PlayByName(aliasName, 0, 1.0f, 0x200FFFu, nullptr, nullptr, false) >= 0) ? 1 : 0;
}

int LMSE_CALL SE_DebugApi_HotReloadAsset(int32_t assetType, const char* assetName, const char* filePath,
                                         char* outErrorBuf, uint32_t outErrorCap) {
    if (outErrorBuf && outErrorCap > 0u) outErrorBuf[0] = '\0';
    if (!filePath || !*filePath) {
        CopyTruncated(outErrorBuf, outErrorCap, "filePath is empty");
        return 0;
    }

    int resolvedType = assetType;
    if (resolvedType == LMSE_HOTRELOAD_ASSET_AUTO) {
        if (EndsWithCaseInsensitive(filePath, ".gsc") || EndsWithCaseInsensitive(filePath, ".csc")) {
            resolvedType = LMSE_HOTRELOAD_ASSET_SCRIPT;
        } else if (EndsWithCaseInsensitive(filePath, ".png") || EndsWithCaseInsensitive(filePath, ".jpg") ||
                   EndsWithCaseInsensitive(filePath, ".jpeg") || EndsWithCaseInsensitive(filePath, ".dds") ||
                   EndsWithCaseInsensitive(filePath, ".tga") || EndsWithCaseInsensitive(filePath, ".bmp")) {
            resolvedType = LMSE_HOTRELOAD_ASSET_IMAGE;
        } else if (EndsWithCaseInsensitive(filePath, ".hlsl") || EndsWithCaseInsensitive(filePath, ".fx") ||
                   EndsWithCaseInsensitive(filePath, ".psh") || EndsWithCaseInsensitive(filePath, ".cso")) {
            resolvedType = LMSE_HOTRELOAD_ASSET_POSTSHADER;
        }
    }

    if (resolvedType == LMSE_HOTRELOAD_ASSET_SCRIPT) {
        const LmseDebugApi* dbgApi = SE_GetDebugApi();
        if (!dbgApi || !dbgApi->ReloadScript) {
            CopyTruncated(outErrorBuf, outErrorCap, "script reload API unavailable");
            return 0;
        }
        return dbgApi->ReloadScript(filePath, outErrorBuf, outErrorCap);
    }

    const LmseHostApi* hostApi = SE_GetPluginHostApiV2();
    if (!hostApi || !hostApi->render) {
        CopyTruncated(outErrorBuf, outErrorCap, "render host API unavailable");
        return 0;
    }

    if (resolvedType == LMSE_HOTRELOAD_ASSET_IMAGE) {
        if (!assetName || !*assetName) {
            CopyTruncated(outErrorBuf, outErrorCap, "assetName required for image hot-reload");
            return 0;
        }
        const int ok = hostApi->render->LoadImage ? hostApi->render->LoadImage(assetName, filePath) : 0;
        if (!ok) CopyTruncated(outErrorBuf, outErrorCap, "image load/override failed");
        return ok;
    }

    if (resolvedType == LMSE_HOTRELOAD_ASSET_POSTSHADER) {
        if (!assetName || !*assetName) {
            CopyTruncated(outErrorBuf, outErrorCap, "assetName required for post-shader hot-reload");
            return 0;
        }
        const int ok = hostApi->render->LoadPostShader ? hostApi->render->LoadPostShader(assetName, filePath) : 0;
        if (!ok) CopyTruncated(outErrorBuf, outErrorCap, "post-shader load/compile failed");
        return ok;
    }

    CopyTruncated(outErrorBuf, outErrorCap, "unsupported assetType for hot-reload");
    return 0;
}

int LMSE_CALL SE_DebugApi_GetProfilerSnapshot(int32_t scriptInstance,
                                              LmseProfilerSnapshot* outSnapshot,
                                              uint32_t maxEntries) {
    if (!outSnapshot) {
        return 0;
    }

    const int filter = (scriptInstance == 0 || scriptInstance == 1) ? static_cast<int>(scriptInstance) : -1;
    const std::size_t reqCap = (maxEntries > 0u) ? static_cast<std::size_t>(maxEntries) : 64u;
    const auto top = se::profiler::GetTopFunctions(filter, reqCap, se::profiler::SortBy::SelfUs);

    outSnapshot->structSize = sizeof(LmseProfilerSnapshot);
    outSnapshot->active = se::profiler::IsProfiling() ? 1 : 0;
    outSnapshot->totalSamples = se::profiler::GetTotalSamples();

    if (!outSnapshot->entries || maxEntries == 0u) {
        outSnapshot->entryCount = static_cast<uint32_t>(top.size());
        return 1;
    }

    const uint32_t count = static_cast<uint32_t>((std::min)(top.size(), static_cast<std::size_t>(maxEntries)));
    for (uint32_t i = 0u; i < count; ++i) {
        const auto& src = top[i];
        LmseProfilerEntry& dst = outSnapshot->entries[i];
        std::memset(&dst, 0, sizeof(dst));
        dst.structSize = sizeof(LmseProfilerEntry);
        dst.scriptInstance = src.script_instance;
        CopyTruncated(dst.name, sizeof(dst.name), src.name.c_str());
        dst.callCount = src.call_count;
        dst.selfUs = src.self_us;
        dst.inclusiveUs = src.inclusive_us;
        dst.maxUs = src.max_single_us;
    }
    outSnapshot->entryCount = count;
    return 1;
}
