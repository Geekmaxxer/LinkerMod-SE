#include "stdafx.h"
#include "se_plugin_bridge.hpp"
#include "se_render_bridge.hpp"
#include "se_events.hpp"
#include "se_script_vm.hpp"
#include "se_stdlib_bridge.hpp"
#include "se_ui_bridge.hpp"

#include "../../sdk/include/lmse/lmse_api.h"
#include "../se_core/se_audio_engine.hpp"
#include "../se_core/se_core.hpp"
#include "../se_core/se_debugger.hpp"
#include "../se_core/se_executable.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_manifest.hpp"
#include "../se_core/se_overlay_state.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_plugin_host.hpp"
#include "../se_core/se_pools.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../se_core/se_sha256.hpp"
#include "../se_core/se_version.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

// Wave 7/8/9/11/14/18/19 cross-module API providers and render v2 bridge helpers
const LmseDebugApi*      SE_GetDebugApi();
const LmseUiApi*         SE_GetUiApi();
const LmseNetApi*        SE_GetNetApi();
const LmseClientEntsApi* SE_GetClientEntsApi();
const LmseGamepadApi*    SE_GetGamepadApi();
const LmseSnapshotApi*   SE_GetSnapshotApi();

bool SE_RenderIsDepthSamplingAvailable();
bool SE_RenderSetEntityOutline(int entNum, float r, float g, float b, float a, float width, bool throughWalls);
void SE_RenderClearEntityOutline(int entNum);
void SE_RenderClearAllEntityOutlines();
bool SE_RenderLoadPostShaderOrdered(const char* id, const char* relPath, int passOrder);

namespace {

// =========================================================================
// Pure-C SEH Trampolines (ZERO C++ objects with destructors inside __try)
// =========================================================================

struct SehExceptionInfo {
    DWORD code = 0;
    const void* address = nullptr;
    std::uintptr_t faultAddr = 0;
    ULONG_PTR accessOp = 0;
    bool hasFaultAddr = false;
};

int CaptureSehFilter(EXCEPTION_POINTERS* ep, SehExceptionInfo* out) {
    if (out) {
        *out = SehExceptionInfo{};
        if (ep && ep->ExceptionRecord) {
            out->code = ep->ExceptionRecord->ExceptionCode;
            out->address = ep->ExceptionRecord->ExceptionAddress;
            if ((out->code == EXCEPTION_ACCESS_VIOLATION || out->code == EXCEPTION_IN_PAGE_ERROR) &&
                ep->ExceptionRecord->NumberParameters >= 2) {
                out->hasFaultAddr = true;
                out->accessOp = ep->ExceptionRecord->ExceptionInformation[0];
                out->faultAddr = static_cast<std::uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1]);
            }
        }
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

bool SehCallQuery(LmsePluginQueryFn fn, LmsePluginInfo* info, int* outRet, SehExceptionInfo* outExc) {
    *outRet = 0;
    if (outExc) *outExc = SehExceptionInfo{};
    __try {
        *outRet = fn(info);
        return true;
    } __except (CaptureSehFilter(GetExceptionInformation(), outExc)) {
        return false;
    }
}

bool SehCallLoad(LmsePluginLoadFn fn, const LmseHostApi* api, int* outRet, SehExceptionInfo* outExc) {
    *outRet = 0;
    if (outExc) *outExc = SehExceptionInfo{};
    __try {
        *outRet = fn(api);
        return true;
    } __except (CaptureSehFilter(GetExceptionInformation(), outExc)) {
        return false;
    }
}

bool SehCallUnload(LmsePluginUnloadFn fn, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try {
        fn();
        return true;
    } __except (CaptureSehFilter(GetExceptionInformation(), outExc)) {
        return false;
    }
}

bool SehCallScriptFunc(LmseScriptFunc fn, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try {
        fn();
        return true;
    } __except (CaptureSehFilter(GetExceptionInformation(), outExc)) {
        return false;
    }
}

bool SehCallScriptMethod(LmseScriptMethod fn, LmseEntRef ref, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try {
        fn(ref);
        return true;
    } __except (CaptureSehFilter(GetExceptionInformation(), outExc)) {
        return false;
    }
}

bool SehCallMapLoad(LmseMapLoadCb fn, const char* mapName, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(mapName, ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

bool SehCallMapShutdown(LmseMapShutdownCb fn, int inst, int sys, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(inst, sys, ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

bool SehCallPreMapRestart(LmsePreMapRestartCb fn, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

bool SehCallFrameTick(LmseFrameTickCb fn, float dt, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(dt, ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

bool SehCallPmove(LmsePmoveCb fn, void* pm, void* ps, int cid, int isCli, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(pm, ps, cid, isCli, ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

bool SehCallCalcView(LmseCalcViewCb fn, int lcn, float org[3], float ang[3], float* fov, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(lcn, org, ang, fov, ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

bool SehCallCalcViewmodel(LmseCalcViewmodelCb fn, int lcn, float gun[7], void* ps, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(lcn, gun, ps, ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

bool SehCallBulletFire(LmseBulletFireCb fn, int att, uint32_t weap, float* dmg, float* spr, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(att, weap, dmg, spr, ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

bool SehCallNetMessage(LmseNetMessageCb fn, int fromSrv, int cid, const char* ch, const char* pay, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(fromSrv, cid, ch, pay, ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

bool SehCallRenderDraw(LmseRenderDrawCb fn, const LmseRenderDrawInfo* info, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(info, ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

bool SehCallDeviceEvent(LmseDeviceEventCb fn, void* dev, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(dev, ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

bool SehCallCommand(LmseCommandCb fn, const char* args, void* ud, SehExceptionInfo* outExc) {
    if (outExc) *outExc = SehExceptionInfo{};
    __try { fn(args, ud); return true; }
    __except (CaptureSehFilter(GetExceptionInformation(), outExc)) { return false; }
}

void HandlePluginFault(std::uint32_t pluginId, const char* context,
                       const SehExceptionInfo& exc, const void* fallbackCbAddr = nullptr) {
    std::uint32_t resolvedId = pluginId;
    if (resolvedId == 0u && exc.address) {
        resolvedId = SE_ResolvePluginIdFromAddress(exc.address);
    }
    if (resolvedId == 0u && fallbackCbAddr) {
        resolvedId = SE_ResolvePluginIdFromAddress(fallbackCbAddr);
    }

    const std::string pname = se::plugins::GetPluginNameById(resolvedId);
    if (resolvedId != 0u) {
        se::plugins::MarkPluginFaulted(resolvedId);
        SE_UiRemovePluginCallbacks(resolvedId);
        se::debugger::GlobalDebugger().RemoveTapsForPlugin(resolvedId);
    }

    const char* safeCtx = (context && context[0]) ? context : "callback";
    if (exc.hasFaultAddr) {
        se::log::Error("plugins",
            "SEH fault plugin='%s' id=%u context=%s exc=0x%08lX addr=0x%p av_op=%lu av_addr=0x%p; plugin disabled",
            pname.c_str(), static_cast<unsigned int>(resolvedId), safeCtx,
            static_cast<unsigned long>(exc.code), exc.address,
            static_cast<unsigned long>(exc.accessOp),
            reinterpret_cast<const void*>(exc.faultAddr));
    } else {
        se::log::Error("plugins",
            "SEH fault plugin='%s' id=%u context=%s exc=0x%08lX addr=0x%p; plugin disabled",
            pname.c_str(), static_cast<unsigned int>(resolvedId), safeCtx,
            static_cast<unsigned long>(exc.code), exc.address);
    }
    se::log::Flush();
}

// =========================================================================
// SEH-Wrapped Plugin Script Builtin / Method Thunk Table (128 funcs + 128 methods)
// =========================================================================

constexpr std::size_t kMaxPluginScriptSlots = 128u;

struct PluginFuncSlot {
    std::uint32_t pluginId = 0u;
    LmseScriptFunc fn = nullptr;
    std::string name;
};

struct PluginMethodSlot {
    std::uint32_t pluginId = 0u;
    LmseScriptMethod fn = nullptr;
    std::string name;
};

std::mutex g_slotMutex;
std::array<PluginFuncSlot, kMaxPluginScriptSlots> g_funcSlots{};
std::array<PluginMethodSlot, kMaxPluginScriptSlots> g_methodSlots{};
std::size_t g_funcSlotCount = 0u;
std::size_t g_methodSlotCount = 0u;

template <std::size_t Idx>
void __cdecl PluginFuncThunk() {
    std::uint32_t pid = 0u;
    LmseScriptFunc fn = nullptr;
    std::string slotName;
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        const auto& slot = g_funcSlots[Idx];
        pid = slot.pluginId;
        fn = slot.fn;
        slotName = slot.name;
    }
    if (!fn || (pid != 0u && se::plugins::IsPluginFaulted(pid))) return;
    SehExceptionInfo exc{};
    if (!SehCallScriptFunc(fn, &exc)) {
        {
            std::lock_guard<std::mutex> lock(g_slotMutex);
            g_funcSlots[Idx].fn = nullptr;
        }
        HandlePluginFault(pid, slotName.c_str(), exc, reinterpret_cast<const void*>(fn));
    }
}

template <std::size_t Idx>
void __cdecl PluginMethodThunk(scr_entref_t entref) {
    std::uint32_t pid = 0u;
    LmseScriptMethod fn = nullptr;
    std::string slotName;
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        const auto& slot = g_methodSlots[Idx];
        pid = slot.pluginId;
        fn = slot.fn;
        slotName = slot.name;
    }
    if (!fn || (pid != 0u && se::plugins::IsPluginFaulted(pid))) return;
    LmseEntRef ref{entref.entnum, entref.classnum};
    SehExceptionInfo exc{};
    if (!SehCallScriptMethod(fn, ref, &exc)) {
        {
            std::lock_guard<std::mutex> lock(g_slotMutex);
            g_methodSlots[Idx].fn = nullptr;
        }
        HandlePluginFault(pid, slotName.c_str(), exc, reinterpret_cast<const void*>(fn));
    }
}

template <std::size_t... Is>
constexpr std::array<void*, sizeof...(Is)> MakeFuncThunkTable(std::index_sequence<Is...>) {
    return {reinterpret_cast<void*>(&PluginFuncThunk<Is>)...};
}

template <std::size_t... Is>
constexpr std::array<void*, sizeof...(Is)> MakeMethodThunkTable(std::index_sequence<Is...>) {
    return {reinterpret_cast<void*>(&PluginMethodThunk<Is>)...};
}

const auto kFuncThunks = MakeFuncThunkTable(std::make_index_sequence<kMaxPluginScriptSlots>{});
const auto kMethodThunks = MakeMethodThunkTable(std::make_index_sequence<kMaxPluginScriptSlots>{});

// =========================================================================
// Plugin Console Commands (Deferred until Com_Init registers Cmd system)
// =========================================================================

constexpr std::size_t kMaxPluginCmds = 64u;

struct PluginCmdSlot {
    std::uint32_t pluginId = 0u;
    LmseCommandCb cb = nullptr;
    void* userData = nullptr;
    std::string name;
    cmd_function_s cmdFunc{};
    bool registered = false;
};

std::mutex g_cmdMutex;
std::array<PluginCmdSlot, kMaxPluginCmds> g_pluginCmds{};
std::size_t g_pluginCmdCount = 0u;
bool g_cmdsFlushed = false;

template <std::size_t Idx>
void __cdecl PluginCmdThunk() {
    std::uint32_t pid = 0u;
    LmseCommandCb cb = nullptr;
    void* ud = nullptr;
    std::string cmdName;
    {
        std::lock_guard<std::mutex> lock(g_cmdMutex);
        const auto& slot = g_pluginCmds[Idx];
        pid = slot.pluginId;
        cb = slot.cb;
        ud = slot.userData;
        cmdName = slot.name;
    }
    if (!cb || (pid != 0u && se::plugins::IsPluginFaulted(pid))) return;
    const int argc = Cmd_Argc();
    std::string joined;
    for (int i = 1; i < argc; ++i) {
        if (i > 1) joined.push_back(' ');
        const char* a = Cmd_Argv(i);
        if (a) joined.append(a);
    }
    SehExceptionInfo exc{};
    if (!SehCallCommand(cb, joined.c_str(), ud, &exc)) {
        {
            std::lock_guard<std::mutex> lock(g_cmdMutex);
            g_pluginCmds[Idx].cb = nullptr;
        }
        HandlePluginFault(pid, cmdName.c_str(), exc, reinterpret_cast<const void*>(cb));
    }
}

template <std::size_t... Is>
constexpr std::array<void(__cdecl*)(), sizeof...(Is)> MakeCmdThunkTable(std::index_sequence<Is...>) {
    return {(&PluginCmdThunk<Is>)...};
}

const auto kCmdThunks = MakeCmdThunkTable(std::make_index_sequence<kMaxPluginCmds>{});

// =========================================================================
// Helpers for Host API Implementations
// =========================================================================

std::uint64_t NowSteadyMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool ReadFileBytes(const std::filesystem::path& absPath, std::vector<std::uint8_t>& outBytes) {
    outBytes.clear();
    std::ifstream ifs(absPath, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    const auto sz = ifs.tellg();
    if (sz <= 0 || static_cast<std::uint64_t>(sz) > se::sfs::kMaxFileBytes) return false;
    outBytes.resize(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(outBytes.data()), sz));
}

// =========================================================================
// 1. LmseScriptApi Implementation
// =========================================================================

int LMSE_CALL Api_RegisterServerFunc(const char* name, LmseScriptFunc fn) {
    if (!name || !name[0] || !fn) return 0;
    std::lock_guard<std::mutex> lock(g_slotMutex);
    if (g_funcSlotCount >= kMaxPluginScriptSlots) return 0;
    const std::size_t idx = g_funcSlotCount;
    g_funcSlots[idx] = {SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(fn)), fn, name};
    if (!se::script_reg::Register(se::script_reg::Domain::ServerFunc, name, kFuncThunks[idx])) {
        g_funcSlots[idx] = {};
        return 0;
    }
    ++g_funcSlotCount;
    return 1;
}

int LMSE_CALL Api_RegisterClientFunc(const char* name, LmseScriptFunc fn) {
    if (!name || !name[0] || !fn) return 0;
    std::lock_guard<std::mutex> lock(g_slotMutex);
    if (g_funcSlotCount >= kMaxPluginScriptSlots) return 0;
    const std::size_t idx = g_funcSlotCount;
    g_funcSlots[idx] = {SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(fn)), fn, name};
    if (!se::script_reg::Register(se::script_reg::Domain::ClientFunc, name, kFuncThunks[idx])) {
        g_funcSlots[idx] = {};
        return 0;
    }
    ++g_funcSlotCount;
    return 1;
}

int LMSE_CALL Api_RegisterServerMethod(const char* name, LmseScriptMethod fn) {
    if (!name || !name[0] || !fn) return 0;
    std::lock_guard<std::mutex> lock(g_slotMutex);
    if (g_methodSlotCount >= kMaxPluginScriptSlots) return 0;
    const std::size_t idx = g_methodSlotCount;
    g_methodSlots[idx] = {SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(fn)), fn, name};
    if (!se::script_reg::Register(se::script_reg::Domain::ServerMethod, name, kMethodThunks[idx])) {
        g_methodSlots[idx] = {};
        return 0;
    }
    ++g_methodSlotCount;
    return 1;
}

int LMSE_CALL Api_RegisterClientMethod(const char* name, LmseScriptMethod fn) {
    if (!name || !name[0] || !fn) return 0;
    std::lock_guard<std::mutex> lock(g_slotMutex);
    if (g_methodSlotCount >= kMaxPluginScriptSlots) return 0;
    const std::size_t idx = g_methodSlotCount;
    g_methodSlots[idx] = {SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(fn)), fn, name};
    if (!se::script_reg::Register(se::script_reg::Domain::ClientMethod, name, kMethodThunks[idx])) {
        g_methodSlots[idx] = {};
        return 0;
    }
    ++g_methodSlotCount;
    return 1;
}

scriptInstance_t ToScriptInst(int inst) {
    return (inst == LMSE_SCRIPT_CLIENT) ? SCRIPTINSTANCE_CLIENT : SCRIPTINSTANCE_SERVER;
}

uint32_t LMSE_CALL Api_GetNumParam(int inst) { return se::vm::GetNumParam(ToScriptInst(inst)); }
int LMSE_CALL Api_GetParamType(uint32_t idx, int inst) { return se::vm::GetType(idx, ToScriptInst(inst)); }
int32_t LMSE_CALL Api_GetInt(uint32_t idx, int inst) { return se::vm::GetInt(idx, ToScriptInst(inst)); }
float LMSE_CALL Api_GetFloat(uint32_t idx, int inst) { return se::vm::GetFloat(idx, ToScriptInst(inst)); }
const char* LMSE_CALL Api_GetString(uint32_t idx, int inst) { return se::vm::GetString(idx, ToScriptInst(inst)); }
void LMSE_CALL Api_GetVector(uint32_t idx, float outVec[3], int inst) { if (outVec) se::vm::GetVector(idx, outVec, ToScriptInst(inst)); }
void LMSE_CALL Api_AddInt(int32_t v, int inst) { se::vm::AddInt(v, ToScriptInst(inst)); }
void LMSE_CALL Api_AddFloat(float v, int inst) { se::vm::AddFloat(v, ToScriptInst(inst)); }
void LMSE_CALL Api_AddBool(int v, int inst) { se::vm::AddBool(v != 0, ToScriptInst(inst)); }
void LMSE_CALL Api_AddString(const char* v, int inst) { se::vm::AddString(v ? v : "", ToScriptInst(inst)); }
void LMSE_CALL Api_AddVector(const float v[3], int inst) { if (v) se::vm::AddVector(v, ToScriptInst(inst)); }
void LMSE_CALL Api_AddUndefined(int inst) { se::vm::AddUndefined(ToScriptInst(inst)); }
void LMSE_CALL Api_MakeArray(int inst) { se::vm::MakeArray(ToScriptInst(inst)); }
void LMSE_CALL Api_AddArray(int inst) { se::vm::AddArray(ToScriptInst(inst)); }
int LMSE_CALL Api_HasFeature(const char* name) { return (name && se::script_reg::HasFeature(name)) ? 1 : 0; }
void LMSE_CALL Api_RegisterFeature(const char* name) { if (name && name[0]) se::script_reg::RegisterFeature(name); }

const LmseScriptApi g_scriptApi = {
    sizeof(LmseScriptApi),
    &Api_RegisterServerFunc,
    &Api_RegisterClientFunc,
    &Api_RegisterServerMethod,
    &Api_RegisterClientMethod,
    &Api_GetNumParam,
    &Api_GetParamType,
    &Api_GetInt,
    &Api_GetFloat,
    &Api_GetString,
    &Api_GetVector,
    &Api_AddInt,
    &Api_AddFloat,
    &Api_AddBool,
    &Api_AddString,
    &Api_AddVector,
    &Api_AddUndefined,
    &Api_MakeArray,
    &Api_AddArray,
    &Api_HasFeature,
    &Api_RegisterFeature,
};

// =========================================================================
// 2. LmseEventApi Implementation
// =========================================================================

int LMSE_CALL Api_EventUnregister(uint32_t handle) { return se::plugins::RemoveCallback(handle) ? 1 : 0; }
uint32_t LMSE_CALL Api_OnMapLoad(LmseMapLoadCb cb, void* ud) {
    return se::plugins::AddCallback(se::plugins::CallbackKind::MapLoad, reinterpret_cast<void*>(cb), ud, nullptr,
                                    SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb)));
}
uint32_t LMSE_CALL Api_OnMapShutdown(LmseMapShutdownCb cb, void* ud) {
    return se::plugins::AddCallback(se::plugins::CallbackKind::MapShutdown, reinterpret_cast<void*>(cb), ud, nullptr,
                                    SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb)));
}
uint32_t LMSE_CALL Api_OnPreMapRestart(LmsePreMapRestartCb cb, void* ud) {
    return se::plugins::AddCallback(se::plugins::CallbackKind::PreMapRestart, reinterpret_cast<void*>(cb), ud, nullptr,
                                    SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb)));
}
uint32_t LMSE_CALL Api_OnFrameTick(LmseFrameTickCb cb, void* ud) {
    return se::plugins::AddCallback(se::plugins::CallbackKind::FrameTick, reinterpret_cast<void*>(cb), ud, nullptr,
                                    SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb)));
}
uint32_t LMSE_CALL Api_OnPmovePre(LmsePmoveCb cb, void* ud) {
    return se::plugins::AddCallback(se::plugins::CallbackKind::PmovePre, reinterpret_cast<void*>(cb), ud, nullptr,
                                    SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb)));
}
uint32_t LMSE_CALL Api_OnPmovePost(LmsePmoveCb cb, void* ud) {
    return se::plugins::AddCallback(se::plugins::CallbackKind::PmovePost, reinterpret_cast<void*>(cb), ud, nullptr,
                                    SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb)));
}
uint32_t LMSE_CALL Api_OnCalcView(LmseCalcViewCb cb, void* ud) {
    return se::plugins::AddCallback(se::plugins::CallbackKind::CalcView, reinterpret_cast<void*>(cb), ud, nullptr,
                                    SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb)));
}
uint32_t LMSE_CALL Api_OnCalcViewmodel(LmseCalcViewmodelCb cb, void* ud) {
    return se::plugins::AddCallback(se::plugins::CallbackKind::CalcViewmodel, reinterpret_cast<void*>(cb), ud, nullptr,
                                    SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb)));
}
uint32_t LMSE_CALL Api_OnBulletFire(LmseBulletFireCb cb, void* ud) {
    return se::plugins::AddCallback(se::plugins::CallbackKind::BulletFire, reinterpret_cast<void*>(cb), ud, nullptr,
                                    SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb)));
}
uint32_t LMSE_CALL Api_OnNetMessage(LmseNetMessageCb cb, void* ud) {
    return se::plugins::AddCallback(se::plugins::CallbackKind::NetMessage, reinterpret_cast<void*>(cb), ud, nullptr,
                                    SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb)));
}
int LMSE_CALL Api_SendToClient(int cid, const char* ch, const char* pay) { return SE_SendNetMessageToClient(cid, ch, pay) ? 1 : 0; }
int LMSE_CALL Api_SendToServer(const char* ch, const char* pay) { return SE_SendNetMessageToServer(ch, pay) ? 1 : 0; }

const LmseEventApi g_eventApi = {
    sizeof(LmseEventApi),
    &Api_EventUnregister,
    &Api_OnMapLoad,
    &Api_OnMapShutdown,
    &Api_OnPreMapRestart,
    &Api_OnFrameTick,
    &Api_OnPmovePre,
    &Api_OnPmovePost,
    &Api_OnCalcView,
    &Api_OnCalcViewmodel,
    &Api_OnBulletFire,
    &Api_OnNetMessage,
    &Api_SendToClient,
    &Api_SendToServer,
};

// =========================================================================
// 3. LmseRenderApi Implementation
// =========================================================================

uint32_t LMSE_CALL Api_RegisterDrawCb(LmseRenderDrawCb cb, void* ud) {
    return se::plugins::AddCallback(se::plugins::CallbackKind::D3D9Draw, reinterpret_cast<void*>(cb), ud, nullptr,
                                    SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb)));
}
uint32_t LMSE_CALL Api_RegisterDeviceResetCb(LmseDeviceEventCb onLost, LmseDeviceEventCb onReset, void* ud) {
    const void* probeAddr = onLost ? reinterpret_cast<const void*>(onLost) : reinterpret_cast<const void*>(onReset);
    return se::plugins::AddCallback(se::plugins::CallbackKind::D3D9DeviceReset,
                                    reinterpret_cast<void*>(onLost), ud, reinterpret_cast<void*>(onReset),
                                    SE_ResolvePluginIdFromAddress(probeAddr));
}
int LMSE_CALL Api_RenderUnregister(uint32_t handle) { return se::plugins::RemoveCallback(handle) ? 1 : 0; }

int LMSE_CALL Api_LoadImage(const char* assetName, const char* relPath) {
    if (!assetName || !assetName[0] || !relPath || !relPath[0]) return 0;
    SE_EnsureSandboxRootConfigured();
    std::filesystem::path absPath;
    if (!se::sfs::ResolveReadableModAsset(se::sfs::GlobalFs().GetRoot(), relPath,
                                          {".png", ".jpg", ".jpeg", ".dds", ".bmp", ".tga"}, absPath)) {
        return 0;
    }
    std::vector<std::uint8_t> bytes;
    if (!ReadFileBytes(absPath, bytes)) return 0;
    return se::overlay::RequestImageSwap(assetName, std::move(bytes), relPath) ? 1 : 0;
}
int LMSE_CALL Api_UnloadImage(const char* assetName) {
    return (assetName && se::overlay::RequestImageUnload(assetName)) ? 1 : 0;
}
int LMSE_CALL Api_LoadPostShader(const char* id, const char* relPath) {
    if (!id || !id[0] || !relPath || !relPath[0]) return 0;
    SE_EnsureSandboxRootConfigured();
    std::filesystem::path absPath;
    if (!se::sfs::ResolveReadableModAsset(se::sfs::GlobalFs().GetRoot(), relPath,
                                          {".hlsl", ".fx", ".ps", ".txt"}, absPath)) {
        return 0;
    }
    std::vector<std::uint8_t> bytes;
    if (!ReadFileBytes(absPath, bytes)) return 0;
    std::string src(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return se::overlay::RegisterPostShader(id, src, relPath) ? 1 : 0;
}
int LMSE_CALL Api_SetShaderParam(const char* id, int regIndex, float x, float y, float z, float w) {
    return (id && se::overlay::SetPostShaderParam(id, regIndex, x, y, z, w)) ? 1 : 0;
}
int LMSE_CALL Api_SetShaderEnabled(const char* id, int enabled) {
    return (id && se::overlay::SetPostShaderEnabled(id, enabled != 0)) ? 1 : 0;
}
int LMSE_CALL Api_UnloadPostShader(const char* id) {
    return (id && se::overlay::UnloadPostShader(id)) ? 1 : 0;
}
int LMSE_CALL Api_WorldToScreen(const float worldPos[3], float outScreen[2]) {
    if (!worldPos || !outScreen) return 0;
    const auto cam = se::overlay::GetCamera();
    if (!cam.valid) return 0;
    float sx = 0.0f, sy = 0.0f, dist = 0.0f;
    if (!se::overlay::WorldToScreen(cam, worldPos, sx, sy, dist)) return 0;
    outScreen[0] = sx;
    outScreen[1] = sy;
    return 1;
}
int LMSE_CALL Api_WorldDrawBeam(const float s[3], const float e[3], float w, const float rgba[4], uint32_t durMs) {
    if (!s || !e || !rgba) return 0;
    return se::overlay::AddBeam(s, e, w, rgba, NowSteadyMs(), durMs) ? 1 : 0;
}
int LMSE_CALL Api_WorldDrawBox3D(const float center[3], const float half[3], const float rgba[4], uint32_t durMs) {
    if (!center || !half || !rgba) return 0;
    const float mins[3] = {-half[0], -half[1], -half[2]};
    const float maxs[3] = {half[0], half[1], half[2]};
    return se::overlay::AddBox3D(center, mins, maxs, rgba, NowSteadyMs(), durMs) ? 1 : 0;
}
int LMSE_CALL Api_SetEntityHighlight(int entnum, const float rgb[3], float alpha, int throughWalls) {
    if (!rgb) return 0;
    const float c[4] = {rgb[0], rgb[1], rgb[2], alpha};
    return se::overlay::SetEntityHighlight(entnum, c, throughWalls != 0) ? 1 : 0;
}
int LMSE_CALL Api_ClearEntityHighlight(int entnum) {
    return se::overlay::ClearEntityHighlight(entnum) ? 1 : 0;
}
int LMSE_CALL Api_SetStockHudHidden(const char* component, int hidden) {
    return (component && se::overlay::SetStockHudHidden(component, hidden != 0)) ? 1 : 0;
}

int LMSE_CALL Api_GetEntityOrigin(int entNum, float outOrigin[3]) {
    if (entNum < 0 || entNum >= 1024 || !outOrigin) return 0;
    const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(0x02910164u);
    if (connState != 10) return 0;

    // 1. Prefer client-interpolated centity_s::pose.origin (updated every render frame)
    const auto* cgEnts = *reinterpret_cast<const std::uint8_t* const*>(0x02FF6684u);
    if (cgEnts) {
        const std::uint8_t* cent = cgEnts + static_cast<std::size_t>(entNum) * 0x31Cu;
        if ((cent[0x310u] & 2u) != 0u) {
            const auto* org = reinterpret_cast<const float*>(cent + 0x24u);
            if (std::isfinite(org[0]) && std::isfinite(org[1]) && std::isfinite(org[2])) {
                outOrigin[0] = org[0];
                outOrigin[1] = org[1];
                outOrigin[2] = org[2];
                return 1;
            }
        }
    }

    // 2. Fallback to server g_entities[entNum].r.currentOrigin when entity is in use
    const auto* gent = reinterpret_cast<const std::uint8_t*>(0x01A796F8u) + static_cast<std::size_t>(entNum) * 0x34Cu;
    if (gent[0xDDu] != 0u) {
        const auto* org = reinterpret_cast<const float*>(gent + 0x11Cu);
        if (std::isfinite(org[0]) && std::isfinite(org[1]) && std::isfinite(org[2])) {
            outOrigin[0] = org[0];
            outOrigin[1] = org[1];
            outOrigin[2] = org[2];
            return 1;
        }
    }
    return 0;
}

int LMSE_CALL Api_GetLocalPlayerViewState(float outViewOrg[3], float outViewFwd[3], int* outIsMeleeing) {
    const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(0x02910164u);
    if (connState != 10) return 0;

    const auto* cg = *reinterpret_cast<const std::uint8_t* const*>(0x02FF5354u);
    if (!cg) return 0;

    const std::uint8_t* refdef = cg + 0x8C100u;
    const auto* rdOrg = reinterpret_cast<const float*>(refdef + 0x20u);
    const auto* rdFwd = reinterpret_cast<const float*>(refdef + 0x34u);

    float viewOrg[3] = {rdOrg[0], rdOrg[1], rdOrg[2]};
    float viewFwd[3] = {rdFwd[0], rdFwd[1], rdFwd[2]};
    const float fwdLenSq = viewFwd[0] * viewFwd[0] + viewFwd[1] * viewFwd[1] + viewFwd[2] * viewFwd[2];
    if (!std::isfinite(viewOrg[0]) || !std::isfinite(viewOrg[1]) || !std::isfinite(viewOrg[2]) ||
        !std::isfinite(fwdLenSq) || fwdLenSq < 1e-4f) {
        const auto cam = se::overlay::GetCamera();
        if (!cam.valid) return 0;
        viewOrg[0] = cam.vieworg[0];
        viewOrg[1] = cam.vieworg[1];
        viewOrg[2] = cam.vieworg[2];
        viewFwd[0] = cam.viewaxis[0][0];
        viewFwd[1] = cam.viewaxis[0][1];
        viewFwd[2] = cam.viewaxis[0][2];
    }

    const std::int32_t ws = *reinterpret_cast<const std::int32_t*>(cg + 0x8A4BCu);
    const std::int32_t wsLeft = *reinterpret_cast<const std::int32_t*>(cg + 0x8A4C0u);
    const auto isMeleeState = [](std::int32_t s) -> bool {
        return s == 0x12 || s == 0x13 || s == 0x14; // WEAPON_MELEE_INIT / FIRE / END
    };
    const int isMeleeing = (isMeleeState(ws) || isMeleeState(wsLeft)) ? 1 : 0;

    if (outViewOrg) {
        outViewOrg[0] = viewOrg[0];
        outViewOrg[1] = viewOrg[1];
        outViewOrg[2] = viewOrg[2];
    }
    if (outViewFwd) {
        outViewFwd[0] = viewFwd[0];
        outViewFwd[1] = viewFwd[1];
        outViewFwd[2] = viewFwd[2];
    }
    if (outIsMeleeing) {
        *outIsMeleeing = isMeleeing;
    }
    return 1;
}

using Com_GetClientDObj_t = DObj*(__cdecl*)(int handle, int localClientNum);
using SL_FindLowercaseString_t = unsigned int(__cdecl*)(const char* str, int inst);
using DObjGetBoneIndex_pfn_t = int(__cdecl*)(DObj* obj, unsigned short name, unsigned char* index, int modelIndex);

const auto kCom_GetClientDObj = reinterpret_cast<Com_GetClientDObj_t>(0x00501850u);
const auto kSL_FindLowercaseString = reinterpret_cast<SL_FindLowercaseString_t>(0x0055ABF0u);
const auto kDObjGetBoneIndex = reinterpret_cast<DObjGetBoneIndex_pfn_t>(0x005F8A90u);

struct DObjAnimMatRaw {
    float quat[4];
    float trans[3];
    float transWeight;
};

std::mutex g_tagAtomCacheMutex;
std::unordered_map<std::string, std::uint16_t> g_tagAtomCache;

static int TryReadClientBoneOriginSeh(int entNum, std::uint16_t tagAtom, float outOrigin[3]) {
    __try {
        const auto* cgEnts = *reinterpret_cast<const std::uint8_t* const*>(0x02FF6684u);
        if (!cgEnts) return 0;
        const std::uint8_t* cent = cgEnts + static_cast<std::size_t>(entNum) * 0x31Cu;
        if ((cent[0x310u] & 2u) == 0u) return 0;
        const auto* entOrg = reinterpret_cast<const float*>(cent + 0x24u);
        if (!std::isfinite(entOrg[0]) || !std::isfinite(entOrg[1]) || !std::isfinite(entOrg[2])) return 0;

        DObj* dobj = kCom_GetClientDObj(entNum, 0);
        if (!dobj || dobj->locked != 0) return 0;
        const int numBones = static_cast<int>(static_cast<unsigned char>(dobj->numBones));
        if (numBones <= 0 || numBones > 160) return 0;

        unsigned char boneIdx = 0xFEu;
        if (kDObjGetBoneIndex(dobj, tagAtom, &boneIdx, -1) == 0) return 0;
        if (static_cast<int>(boneIdx) >= numBones) return 0;

        const auto* mats = reinterpret_cast<const DObjAnimMatRaw*>(dobj->skel.mat);
        if (!mats) return 0;

        const float* t = mats[boneIdx].trans;
        if (!std::isfinite(t[0]) || !std::isfinite(t[1]) || !std::isfinite(t[2])) return 0;

        // Verify world-space transform is coherent with entity pose origin (reject uninitialized zero skels)
        const float deltaX = t[0] - entOrg[0];
        const float deltaY = t[1] - entOrg[1];
        const float deltaZ = t[2] - entOrg[2];
        const float distSq = deltaX * deltaX + deltaY * deltaY + deltaZ * deltaZ;
        if (distSq <= 180.0f * 180.0f && (t[0] != 0.0f || t[1] != 0.0f || t[2] != 0.0f)) {
            outOrigin[0] = t[0];
            outOrigin[1] = t[1];
            outOrigin[2] = t[2];
            return 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

int LMSE_CALL Api_GetEntityTagOrigin(int entNum, const char* tagName, float outOrigin[3]) {
    if (entNum < 0 || entNum >= 1024 || !outOrigin) return 0;
    const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(0x02910164u);
    if (connState != 10) return 0;

    if (tagName && tagName[0] != '\0') {
        std::uint16_t tagAtom = 0u;
        {
            std::lock_guard<std::mutex> lock(g_tagAtomCacheMutex);
            auto it = g_tagAtomCache.find(tagName);
            if (it != g_tagAtomCache.end()) {
                tagAtom = it->second;
            }
        }
        if (tagAtom == 0u) {
            const unsigned int found = kSL_FindLowercaseString(tagName, 0);
            if (found != 0u && found <= 0xFFFFu) {
                tagAtom = static_cast<std::uint16_t>(found);
                std::lock_guard<std::mutex> lock(g_tagAtomCacheMutex);
                if (g_tagAtomCache.size() < 256u) {
                    g_tagAtomCache.emplace(tagName, tagAtom);
                }
            }
        }
        if (tagAtom != 0u && TryReadClientBoneOriginSeh(entNum, tagAtom, outOrigin) == 1) {
            return 1;
        }
    }

    return Api_GetEntityOrigin(entNum, outOrigin) ? 2 : 0;
}

int LMSE_CALL Api_AddDynamicLight(const float origin[3], const float rgb[3], float radius, float intensity, uint32_t durationMs) {
    if (!origin || !rgb) return 0;
    const std::uint32_t dur = (durationMs > 0u) ? durationMs : 100u;
    return se::overlay::AddDynamicLight(origin, rgb, radius, intensity, NowSteadyMs(), dur) ? 1 : 0;
}

void LMSE_CALL Api_ClearDynamicLights() {
    se::overlay::ClearDynamicLights();
}

int LMSE_CALL Api_LoadPostShaderOrdered(const char* id, const char* relPath, int32_t passOrder) {
    if (!id || !id[0] || !relPath || !relPath[0]) return 0;
    return SE_RenderLoadPostShaderOrdered(id, relPath, passOrder) ? 1 : 0;
}

int LMSE_CALL Api_IsDepthSamplingAvailable() {
    return SE_RenderIsDepthSamplingAvailable() ? 1 : 0;
}

int LMSE_CALL Api_SetEntityOutline(int entNum, const float rgb[3], float alpha, float width, int throughWalls) {
    if (entNum < 0 || entNum >= 1024 || !rgb) return 0;
    return SE_RenderSetEntityOutline(entNum, rgb[0], rgb[1], rgb[2], alpha, width, throughWalls != 0) ? 1 : 0;
}

int LMSE_CALL Api_ClearEntityOutline(int entNum) {
    if (entNum < 0 || entNum >= 1024) return 0;
    SE_RenderClearEntityOutline(entNum);
    return 1;
}

void LMSE_CALL Api_ClearAllEntityOutlines() {
    SE_RenderClearAllEntityOutlines();
}

const LmseRenderApi g_renderApi = {
    sizeof(LmseRenderApi),
    &Api_RegisterDrawCb,
    &Api_RegisterDeviceResetCb,
    &Api_RenderUnregister,
    &Api_LoadImage,
    &Api_UnloadImage,
    &Api_LoadPostShader,
    &Api_SetShaderParam,
    &Api_SetShaderEnabled,
    &Api_UnloadPostShader,
    &Api_WorldToScreen,
    &Api_WorldDrawBeam,
    &Api_WorldDrawBox3D,
    &Api_SetEntityHighlight,
    &Api_ClearEntityHighlight,
    &Api_SetStockHudHidden,
    &Api_GetEntityOrigin,
    &Api_GetLocalPlayerViewState,
    &Api_GetEntityTagOrigin,
    &Api_AddDynamicLight,
    &Api_ClearDynamicLights,
    &Api_LoadPostShaderOrdered,
    &Api_IsDepthSamplingAvailable,
    &Api_SetEntityOutline,
    &Api_ClearEntityOutline,
    &Api_ClearAllEntityOutlines,
};

// =========================================================================
// 4. LmseAudioApi Implementation
// =========================================================================

using SND_StopSounds_t = void(__cdecl*)(int which);
const auto kSND_StopSounds = reinterpret_cast<SND_StopSounds_t>(0x004AF2A0u);

void LMSE_CALL Api_SetMasterMute(int muted) { se::audio::Mixer().SetMasterMute(muted != 0); }
void LMSE_CALL Api_SetMasterVolumeScale(float s) { se::audio::Mixer().SetMasterVolumeScale(s); }
void LMSE_CALL Api_SetCinematicVolumeScale(float s) { se::audio::Mixer().SetCinematicVolumeScale(s); }
void LMSE_CALL Api_StopAllRetailSounds() { kSND_StopSounds(2); }

int LMSE_CALL Api_PlayFile2D(const char* relPath, float vol, int loop) {
    if (!relPath || !relPath[0]) return 0;
    SE_EnsureSandboxRootConfigured();
    std::filesystem::path absPath;
    if (!se::sfs::ResolveReadableModAsset(se::sfs::GlobalFs().GetRoot(), relPath,
                                          {".wav", ".mp3", ".ogg", ".flac"}, absPath)) {
        return 0;
    }
    return static_cast<int>(se::audio::Engine().PlayFile2D(absPath, vol, loop != 0));
}
int LMSE_CALL Api_PlayFile3D(const char* relPath, const float pos[3], float vol, float minD, float maxD, int loop) {
    if (!relPath || !relPath[0] || !pos) return 0;
    SE_EnsureSandboxRootConfigured();
    std::filesystem::path absPath;
    if (!se::sfs::ResolveReadableModAsset(se::sfs::GlobalFs().GetRoot(), relPath,
                                          {".wav", ".mp3", ".ogg", ".flac"}, absPath)) {
        return 0;
    }
    return static_cast<int>(se::audio::Engine().PlayFile3D(absPath, pos, vol, minD, maxD, loop != 0));
}
int LMSE_CALL Api_Update3D(int h, const float pos[3]) { return (h > 0 && pos && se::audio::Engine().Update3D(static_cast<std::uint32_t>(h), pos)) ? 1 : 0; }
int LMSE_CALL Api_AudioSetVolume(int h, float v) { return (h > 0 && se::audio::Engine().SetVolume(static_cast<std::uint32_t>(h), v)) ? 1 : 0; }
int LMSE_CALL Api_AudioSetPitch(int h, float p) { return (h > 0 && se::audio::Engine().SetPitch(static_cast<std::uint32_t>(h), p)) ? 1 : 0; }
int LMSE_CALL Api_AudioStop(int h) { return (h > 0 && se::audio::Engine().Stop(static_cast<std::uint32_t>(h))) ? 1 : 0; }
int LMSE_CALL Api_AudioPause(int h) { return (h > 0 && se::audio::Engine().Pause(static_cast<std::uint32_t>(h))) ? 1 : 0; }
int LMSE_CALL Api_AudioResume(int h) { return (h > 0 && se::audio::Engine().Resume(static_cast<std::uint32_t>(h))) ? 1 : 0; }
int LMSE_CALL Api_AudioIsPlaying(int h) { return (h > 0 && se::audio::Engine().IsPlaying(static_cast<std::uint32_t>(h))) ? 1 : 0; }

int LMSE_CALL Api_AudioSetFilter(int handleOrMaster, const char* type, float cutoffHz, float q) {
    if (!type || !type[0]) return 0;
    return se::audio::Engine().SetFilter(handleOrMaster, type, cutoffHz, q) ? 1 : 0;
}

int LMSE_CALL Api_AudioClearFilter(int handleOrMaster) {
    return se::audio::Engine().ClearFilter(handleOrMaster) ? 1 : 0;
}

int LMSE_CALL Api_AudioSetReverb(float wetMix, float roomSize, float damping) {
    return se::audio::Engine().SetReverb(wetMix, roomSize, damping) ? 1 : 0;
}

void LMSE_CALL Api_AudioClearReverb() {
    se::audio::Engine().ClearReverb();
}

int LMSE_CALL Api_AudioFadeVolume(int handle, float targetVol, uint32_t durationMs, int stopAtEnd) {
    if (handle <= 0) return 0;
    return se::audio::Engine().FadeVolume(handle, targetVol, durationMs, stopAtEnd != 0) ? 1 : 0;
}

int LMSE_CALL Api_AudioFadePitch(int handle, float targetPitch, uint32_t durationMs) {
    if (handle <= 0) return 0;
    return se::audio::Engine().FadePitch(handle, targetPitch, durationMs) ? 1 : 0;
}

float LMSE_CALL Api_AudioGetPeakLevel(int handleOrMaster) {
    return se::audio::Engine().GetPeakLevel(handleOrMaster);
}

const LmseAudioApi g_audioApi = {
    sizeof(LmseAudioApi),
    &Api_SetMasterMute,
    &Api_SetMasterVolumeScale,
    &Api_SetCinematicVolumeScale,
    &Api_StopAllRetailSounds,
    &Api_PlayFile2D,
    &Api_PlayFile3D,
    &Api_Update3D,
    &Api_AudioSetVolume,
    &Api_AudioSetPitch,
    &Api_AudioStop,
    &Api_AudioPause,
    &Api_AudioResume,
    &Api_AudioIsPlaying,
    &Api_AudioSetFilter,
    &Api_AudioClearFilter,
    &Api_AudioSetReverb,
    &Api_AudioClearReverb,
    &Api_AudioFadeVolume,
    &Api_AudioFadePitch,
    &Api_AudioGetPeakLevel,
};

// =========================================================================
// 5. LmseAssetApi Implementation
// =========================================================================

using DB_FindXAssetHeader_t = XAssetHeader(__cdecl*)(XAssetType type, const char* name, bool errorIfMissing, int waitTime);
using DB_GetAllXAssetOfType_t = int(__cdecl*)(XAssetType type, XAssetHeader* assets, int maxCount);
const auto kDB_FindXAssetHeader = reinterpret_cast<DB_FindXAssetHeader_t>(0x00699370u);
const auto kDB_GetAllXAssetOfType = reinterpret_cast<DB_GetAllXAssetOfType_t>(0x0055F740u);

void* LMSE_CALL Api_FindAssetHeader(int32_t assetType, const char* name) {
    if (assetType < 0 || assetType >= se::pools::kAssetTypeCount || !name || !name[0]) return nullptr;
    return kDB_FindXAssetHeader(static_cast<XAssetType>(assetType), name, false, -1).data;
}

int LMSE_CALL Api_GetPoolStats(int32_t assetType, LmsePoolStats* outStats) {
    if (!outStats || outStats->structSize < sizeof(LmsePoolStats)) return 0;
    const auto* spec = se::pools::GetPoolSpec(assetType);
    if (!spec) return 0;
    const auto* gPoolSizes = reinterpret_cast<const std::uint32_t*>(0x00B73EF8u);
    outStats->type = assetType;
    outStats->name = spec->name;
    outStats->stockCap = spec->stock_capacity;
    outStats->cap = gPoolSizes[assetType];
    outStats->used = static_cast<uint32_t>(kDB_GetAllXAssetOfType(static_cast<XAssetType>(assetType), nullptr, 0));
    return 1;
}

uint32_t LMSE_CALL Api_GetExpandedPoolCount() {
    return se::pools::GetExpansionSummary().expanded_pool_count;
}

const LmseAssetApi g_assetApi = {
    sizeof(LmseAssetApi),
    &Api_FindAssetHeader,
    &Api_GetPoolStats,
    &Api_GetExpandedPoolCount,
};

// =========================================================================
// 6. LmseDvarApi Implementation
// =========================================================================

using Dvar_Reset_t = void(__cdecl*)(dvar_s* dvar, int setSource);
const auto kDvar_Reset = reinterpret_cast<Dvar_Reset_t>(0x0051D1C0u);

int LMSE_CALL Api_DvarExists(const char* name) { return (name && Dvar_FindVar(name) != nullptr) ? 1 : 0; }
int LMSE_CALL Api_DvarGetBool(const char* name, int fb) {
    dvar_s* d = name ? Dvar_FindVar(name) : nullptr;
    return d ? (d->current.enabled ? 1 : 0) : fb;
}
int32_t LMSE_CALL Api_DvarGetInt(const char* name, int32_t fb) {
    dvar_s* d = name ? Dvar_FindVar(name) : nullptr;
    return d ? d->current.integer : fb;
}
float LMSE_CALL Api_DvarGetFloat(const char* name, float fb) {
    dvar_s* d = name ? Dvar_FindVar(name) : nullptr;
    return d ? d->current.value : fb;
}
const char* LMSE_CALL Api_DvarGetString(const char* name, const char* fb) {
    dvar_s* d = name ? Dvar_FindVar(name) : nullptr;
    return (d && d->current.string) ? d->current.string : (fb ? fb : "");
}
int LMSE_CALL Api_DvarSetString(const char* name, const char* val) {
    if (!name || !name[0] || !val) return 0;
    Dvar_SetFromStringByName(name, val);
    return 1;
}
int LMSE_CALL Api_DvarRegBool(const char* name, int def, int archive) {
    if (!name || !name[0]) return 0;
    const unsigned short flags = static_cast<unsigned short>(DVAR_EXTERNAL | (archive ? DVAR_ARCHIVE : 0u));
    return Dvar_RegisterBool(name, def != 0, flags, "LinkerMod-SE plugin dvar") != nullptr ? 1 : 0;
}
int LMSE_CALL Api_DvarRegInt(const char* name, int32_t def, int32_t mn, int32_t mx, int archive) {
    if (!name || !name[0]) return 0;
    const unsigned short flags = static_cast<unsigned short>(DVAR_EXTERNAL | (archive ? DVAR_ARCHIVE : 0u));
    return Dvar_RegisterInt(name, def, mn, mx, flags, "LinkerMod-SE plugin dvar") != nullptr ? 1 : 0;
}
int LMSE_CALL Api_DvarRegFloat(const char* name, float def, float mn, float mx, int archive) {
    if (!name || !name[0]) return 0;
    const unsigned short flags = static_cast<unsigned short>(DVAR_EXTERNAL | (archive ? DVAR_ARCHIVE : 0u));
    return Dvar_RegisterFloat(name, def, mn, mx, flags, "LinkerMod-SE plugin dvar") != nullptr ? 1 : 0;
}
int LMSE_CALL Api_DvarRegString(const char* name, const char* def, int archive) {
    if (!name || !name[0]) return 0;
    const unsigned short flags = static_cast<unsigned short>(DVAR_EXTERNAL | (archive ? DVAR_ARCHIVE : 0u));
    return Dvar_RegisterString(name, def ? def : "", flags, "LinkerMod-SE plugin dvar") != nullptr ? 1 : 0;
}
int LMSE_CALL Api_DvarReset(const char* name) {
    dvar_s* d = name ? Dvar_FindVar(name) : nullptr;
    if (!d) return 0;
    kDvar_Reset(d, 0);
    return 1;
}
int LMSE_CALL Api_RegisterCommand(const char* name, LmseCommandCb cb, void* ud) {
    if (!name || !name[0] || !cb) return 0;
    std::lock_guard<std::mutex> lock(g_cmdMutex);
    if (g_pluginCmdCount >= kMaxPluginCmds) return 0;
    const std::size_t idx = g_pluginCmdCount++;
    auto& slot = g_pluginCmds[idx];
    slot.pluginId = SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb));
    slot.cb = cb;
    slot.userData = ud;
    slot.name = name;
    slot.registered = false;
    if (g_cmdsFlushed) {
        Cmd_AddCommandInternal(slot.name.c_str(), kCmdThunks[idx], &slot.cmdFunc);
        slot.registered = true;
    }
    return 1;
}

const LmseDvarApi g_dvarApi = {
    sizeof(LmseDvarApi),
    &Api_DvarExists,
    &Api_DvarGetBool,
    &Api_DvarGetInt,
    &Api_DvarGetFloat,
    &Api_DvarGetString,
    &Api_DvarSetString,
    &Api_DvarRegBool,
    &Api_DvarRegInt,
    &Api_DvarRegFloat,
    &Api_DvarRegString,
    &Api_DvarReset,
    &Api_RegisterCommand,
};

// =========================================================================
// 7. LmseMemoryApi Implementation
// =========================================================================

int LMSE_CALL Api_VerifyBytes(uintptr_t addr, const uint8_t* expected, size_t len) {
    if (!addr || !expected || len == 0u) return 0;
    return se::VerifyMemoryBytes(reinterpret_cast<const void*>(addr), expected, len) ? 1 : 0;
}
int LMSE_CALL Api_PatchBytes(const char* tag, uintptr_t addr, const uint8_t* expected, const uint8_t* repl, size_t len) {
    if (!tag || !addr || !expected || !repl || len == 0u) return 0;
    return se::GlobalPatchGuard().VerifyAndPatchBytes(tag, addr, expected, len, repl, len) ? 1 : 0;
}
int LMSE_CALL Api_InstallDetour(const char* tag, uintptr_t addr, const uint8_t* expected, size_t expLen, void* detourFn, void** outOrig) {
    if (!tag || !addr || !expected || expLen == 0u || !detourFn || !outOrig) return 0;
    return se::GlobalPatchGuard().VerifyAndDetour(tag, addr, expected, expLen, detourFn, outOrig) ? 1 : 0;
}
uintptr_t LMSE_CALL Api_GetRetailBaseAddress() {
    return se::VerifyCurrentExecutable().image_base;
}
int LMSE_CALL Api_IsVerifiedRetailExe() {
    return se::VerifyCurrentExecutable().is_supported_blackops ? 1 : 0;
}

const LmseMemoryApi g_memoryApi = {
    sizeof(LmseMemoryApi),
    &Api_VerifyBytes,
    &Api_PatchBytes,
    &Api_InstallDetour,
    &Api_GetRetailBaseAddress,
    &Api_IsVerifiedRetailExe,
};

// =========================================================================
// Root LmseHostApi Instance
// =========================================================================

void LMSE_CALL Api_HostLog(int logLevel, const char* subsystem, const char* msg) {
    const char* sub = (subsystem && subsystem[0]) ? subsystem : "plugin";
    const char* txt = msg ? msg : "";
    switch (logLevel) {
    case LMSE_LOG_DEBUG: se::log::Debug(sub, "%s", txt); break;
    case LMSE_LOG_WARN:  se::log::Warn(sub, "%s", txt); break;
    case LMSE_LOG_ERROR: se::log::Error(sub, "%s", txt); break;
    default:             se::log::Info(sub, "%s", txt); break;
    }
}

std::string g_hostGameRootStr;
std::string g_hostModDirStr;
LmseHostApi g_hostApiV1{};
LmseHostApi g_hostApiV2{};
LmseHostApi g_hostApiV3{};
bool g_pluginsLoaded = false;

void PopulateHostApi(LmseHostApi& dst, std::uint32_t negotiatedApiVersion) {
    dst.structSize = sizeof(LmseHostApi);
    dst.apiVersion = negotiatedApiVersion;
    dst.lmseVersionPacked = LMSE_VERSION_PACKED;
    dst.lmseVersionString = LMSE_VERSION_STRING;
    dst.gameRoot = g_hostGameRootStr.c_str();
    dst.activeModDir = g_hostModDirStr.c_str();
    dst.Log = &Api_HostLog;
    dst.script = &g_scriptApi;
    dst.events = &g_eventApi;
    dst.render = &g_renderApi;
    dst.audio = &g_audioApi;
    dst.assets = &g_assetApi;
    dst.dvar = &g_dvarApi;
    dst.memory = &g_memoryApi;
    dst.debug = SE_GetDebugApi();
    dst.ui = SE_GetUiApi();
    dst.net = SE_GetNetApi();
    dst.clientEnts = SE_GetClientEntsApi();
    dst.gamepad = SE_GetGamepadApi();
    dst.snapshot = SE_GetSnapshotApi();
}

} // namespace

// =========================================================================
// Public Bridge Entry Points
// =========================================================================

const LmseHostApi* SE_GetPluginHostApiV1() {
    return g_pluginsLoaded ? &g_hostApiV1 : nullptr;
}

const LmseHostApi* SE_GetPluginHostApiV2() {
    return g_pluginsLoaded ? &g_hostApiV2 : nullptr;
}

const LmseHostApi* SE_GetPluginHostApiV3() {
    return g_pluginsLoaded ? &g_hostApiV3 : nullptr;
}

void SE_LoadPlugins() {
    if (g_pluginsLoaded) return;
    g_pluginsLoaded = true;

    se::script_reg::RegisterFeature("native_plugins");
    se::script_reg::RegisterFeature("native_plugins_v2");
    se::script_reg::RegisterFeature("native_plugins_v3");

    const std::filesystem::path gameRoot = se::GetGameRoot();
    const auto& manifest = se::manifest::GetActiveManifest();
    std::filesystem::path activeModDir;
    if (!manifest.fs_game.empty()) {
        activeModDir = gameRoot / manifest.fs_game;
    }

    g_hostGameRootStr = gameRoot.string();
    g_hostModDirStr = activeModDir.string();

    PopulateHostApi(g_hostApiV1, 1u);
    PopulateHostApi(g_hostApiV2, 2u);
    PopulateHostApi(g_hostApiV3, LMSE_API_VERSION);

    const auto candidates = se::plugins::DiscoverPluginPaths(gameRoot, activeModDir, manifest.plugins);
    if (candidates.empty()) {
        se::log::Info("plugins", "discovery complete candidates=0 loaded=0");
        return;
    }

    std::size_t loadedCount = 0u;
    for (const auto& cand : candidates) {
        const std::string pathStr = cand.path.string();
        const std::string sha = se::Sha256File(cand.path);

        HMODULE mod = LoadLibraryA(pathStr.c_str());
        if (!mod) {
            se::log::Warn("plugins", "LoadLibraryA failed err=%lu path=%s",
                          static_cast<unsigned long>(GetLastError()), pathStr.c_str());
            continue;
        }

        auto queryFn = reinterpret_cast<LmsePluginQueryFn>(GetProcAddress(mod, "LMSE_PluginQuery"));
        auto loadFn = reinterpret_cast<LmsePluginLoadFn>(GetProcAddress(mod, "LMSE_PluginLoad"));
        auto unloadFn = reinterpret_cast<LmsePluginUnloadFn>(GetProcAddress(mod, "LMSE_PluginUnload"));
        if (!queryFn || !loadFn) {
            se::log::Warn("plugins", "missing LMSE_PluginQuery or LMSE_PluginLoad path=%s", pathStr.c_str());
            FreeLibrary(mod);
            continue;
        }

        LmsePluginInfo info{};
        info.structSize = sizeof(LmsePluginInfo);
        int queryRet = 0;
        SehExceptionInfo exc{};
        if (!SehCallQuery(queryFn, &info, &queryRet, &exc)) {
            if (exc.hasFaultAddr) {
                se::log::Error("plugins",
                    "SEH fault context=LMSE_PluginQuery exc=0x%08lX addr=0x%p av_op=%lu av_addr=0x%p path=%s",
                    static_cast<unsigned long>(exc.code), exc.address,
                    static_cast<unsigned long>(exc.accessOp),
                    reinterpret_cast<const void*>(exc.faultAddr), pathStr.c_str());
            } else {
                se::log::Error("plugins",
                    "SEH fault context=LMSE_PluginQuery exc=0x%08lX addr=0x%p path=%s",
                    static_cast<unsigned long>(exc.code), exc.address, pathStr.c_str());
            }
            se::log::Flush();
            FreeLibrary(mod);
            continue;
        }
        if (queryRet == 0) {
            se::log::Info("plugins", "plugin declined load in LMSE_PluginQuery path=%s", pathStr.c_str());
            FreeLibrary(mod);
            continue;
        }

        std::string valErr;
        if (!se::plugins::ValidatePluginInfo(info, valErr)) {
            se::log::Warn("plugins", "rejected plugin (%s) path=%s", valErr.c_str(), pathStr.c_str());
            FreeLibrary(mod);
            continue;
        }

        se::plugins::PluginRecord rec{};
        rec.name = info.name ? info.name : "";
        rec.author = info.author ? info.author : "";
        rec.version = info.version ? info.version : "0.0.0";
        rec.description = info.description ? info.description : "";
        rec.path = pathStr;
        rec.sha256 = sha;
        rec.scope = cand.scope;
        rec.apiVersion = info.apiVersion;
        rec.flags = info.flags;
        rec.moduleHandle = mod;
        rec.unloadFn = unloadFn;

        std::string regErr;
        const std::uint32_t pluginId = se::plugins::RegisterLoadedPlugin(rec, &regErr);
        if (pluginId == 0u) {
            se::log::Warn("plugins", "rejected plugin (%s) path=%s", regErr.c_str(), pathStr.c_str());
            FreeLibrary(mod);
            continue;
        }

        se::plugins::SetCurrentLoadingPluginId(pluginId);
        int loadRet = 0;
        exc = SehExceptionInfo{};
        const LmseHostApi* hostApiForPlugin =
            (info.apiVersion == 1u) ? &g_hostApiV1 :
            (info.apiVersion == 2u) ? &g_hostApiV2 : &g_hostApiV3;
        const bool okSeh = SehCallLoad(loadFn, hostApiForPlugin, &loadRet, &exc);
        se::plugins::SetCurrentLoadingPluginId(0u);

        if (!okSeh) {
            HandlePluginFault(pluginId, "LMSE_PluginLoad", exc, reinterpret_cast<const void*>(loadFn));
            continue;
        }
        if (loadRet == 0) {
            se::log::Warn("plugins", "LMSE_PluginLoad returned 0 for '%s'; disabling callbacks", rec.name.c_str());
            se::plugins::MarkPluginFaulted(pluginId);
            SE_UiRemovePluginCallbacks(pluginId);
            se::debugger::GlobalDebugger().RemoveTapsForPlugin(pluginId);
            continue;
        }

        se::script_reg::RegisterPluginName(rec.name);
        ++loadedCount;
        se::log::Info("plugins", "loaded name=%s version=%s api=%u scope=%s sha256=%s path=%s",
                      rec.name.c_str(), rec.version.c_str(), rec.apiVersion,
                      rec.scope.c_str(), rec.sha256.c_str(), rec.path.c_str());
    }

    se::log::Info("plugins", "discovery complete candidates=%u loaded=%u",
                  static_cast<unsigned int>(candidates.size()),
                  static_cast<unsigned int>(loadedCount));
}

void SE_FlushPluginCommands() {
    std::lock_guard<std::mutex> lock(g_cmdMutex);
    g_cmdsFlushed = true;
    for (std::size_t i = 0; i < g_pluginCmdCount; ++i) {
        auto& slot = g_pluginCmds[i];
        if (!slot.registered && slot.cb && !slot.name.empty()) {
            Cmd_AddCommandInternal(slot.name.c_str(), kCmdThunks[i], &slot.cmdFunc);
            slot.registered = true;
        }
    }
}

void SE_UnloadPlugins(bool processTerminating) {
    se::plugins::ClearAllCallbacks();
    const auto list = se::plugins::ListPlugins();
    for (auto it = list.rbegin(); it != list.rend(); ++it) {
        if (it->id != 0u) {
            SE_UiRemovePluginCallbacks(it->id);
            se::debugger::GlobalDebugger().RemoveTapsForPlugin(it->id);
        }
        if (!it->faulted && it->unloadFn) {
            SehExceptionInfo exc{};
            if (!SehCallUnload(it->unloadFn, &exc)) {
                if (exc.hasFaultAddr) {
                    se::log::Error("plugins",
                        "SEH fault plugin='%s' id=%u context=LMSE_PluginUnload exc=0x%08lX addr=0x%p av_op=%lu av_addr=0x%p",
                        it->name.c_str(), static_cast<unsigned int>(it->id),
                        static_cast<unsigned long>(exc.code), exc.address,
                        static_cast<unsigned long>(exc.accessOp),
                        reinterpret_cast<const void*>(exc.faultAddr));
                } else {
                    se::log::Error("plugins",
                        "SEH fault plugin='%s' id=%u context=LMSE_PluginUnload exc=0x%08lX addr=0x%p",
                        it->name.c_str(), static_cast<unsigned int>(it->id),
                        static_cast<unsigned long>(exc.code), exc.address);
                }
                se::log::Flush();
            }
        }
        if (!processTerminating && it->moduleHandle) {
            FreeLibrary(static_cast<HMODULE>(it->moduleHandle));
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        for (auto& s : g_funcSlots) s = PluginFuncSlot{};
        for (auto& s : g_methodSlots) s = PluginMethodSlot{};
        g_funcSlotCount = 0u;
        g_methodSlotCount = 0u;
    }
    {
        std::lock_guard<std::mutex> lock(g_cmdMutex);
        for (auto& c : g_pluginCmds) {
            c.pluginId = 0u;
            c.cb = nullptr;
            c.userData = nullptr;
            c.name.clear();
            c.registered = false;
        }
        g_pluginCmdCount = 0u;
        g_cmdsFlushed = false;
    }
    se::plugins::ResetHostState();
    g_pluginsLoaded = false;
}

std::uint32_t SE_ResolvePluginIdFromAddress(const void* addr) {
    const std::uint32_t loadingId = se::plugins::GetCurrentLoadingPluginId();
    if (loadingId != 0u) return loadingId;
    if (!addr) return 0u;

    HMODULE mod = nullptr;
    if (GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(addr), &mod) && mod != nullptr) {
        return se::plugins::FindPluginIdByModuleHandle(static_cast<const void*>(mod));
    }
    return 0u;
}

void SE_MarkPluginFaultedWithAddress(std::uint32_t pluginId, const char* context,
                                     unsigned long excCode, const void* excAddr) {
    SehExceptionInfo exc{};
    exc.code = static_cast<DWORD>(excCode);
    exc.address = excAddr;
    HandlePluginFault(pluginId, context, exc, excAddr);
}

void SE_PrintPluginsToConsole() {
    const auto list = se::plugins::ListPlugins();
    Com_Printf(0, "[LinkerMod-SE] Loaded native plugins: %u\n", static_cast<unsigned int>(list.size()));
    se::log::Info("plugins", "se_plugins count=%u", static_cast<unsigned int>(list.size()));
    for (const auto& p : list) {
        Com_Printf(0, "  - %s v%s (api=%u scope=%s faulted=%d sha256=%s)\n",
                   p.name.c_str(), p.version.c_str(), p.apiVersion,
                   p.scope.c_str(), p.faulted ? 1 : 0, p.sha256.c_str());
        se::log::Info("plugins", "plugin name=%s version=%s api=%u scope=%s faulted=%d sha256=%s",
                      p.name.c_str(), p.version.c_str(), p.apiVersion,
                      p.scope.c_str(), p.faulted ? 1 : 0, p.sha256.c_str());
    }
}

// =========================================================================
// Fast-Path Event Dispatchers
// =========================================================================

void SE_PluginDispatchMapLoad(const char* mapName) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::MapLoad)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::MapLoad)) {
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallMapLoad(reinterpret_cast<LmseMapLoadCb>(e.fn), mapName ? mapName : "", e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnMapLoad", exc, e.fn);
        }
    }
}

void SE_PluginDispatchMapShutdown(int scriptInstance, int systemShutdown) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::MapShutdown)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::MapShutdown)) {
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallMapShutdown(reinterpret_cast<LmseMapShutdownCb>(e.fn), scriptInstance, systemShutdown, e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnMapShutdown", exc, e.fn);
        }
    }
}

void SE_PluginDispatchPreMapRestart() {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::PreMapRestart)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::PreMapRestart)) {
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallPreMapRestart(reinterpret_cast<LmsePreMapRestartCb>(e.fn), e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnPreMapRestart", exc, e.fn);
        }
    }
}

void SE_PluginDispatchFrameTick(float dtSec) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::FrameTick)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::FrameTick)) {
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallFrameTick(reinterpret_cast<LmseFrameTickCb>(e.fn), dtSec, e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnFrameTick", exc, e.fn);
        }
    }
}

void SE_PluginDispatchPmovePre(void* pm, void* ps, int clientNum, int isClient) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::PmovePre)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::PmovePre)) {
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallPmove(reinterpret_cast<LmsePmoveCb>(e.fn), pm, ps, clientNum, isClient, e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnPmovePre", exc, e.fn);
        }
    }
}

void SE_PluginDispatchPmovePost(void* pm, void* ps, int clientNum, int isClient) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::PmovePost)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::PmovePost)) {
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallPmove(reinterpret_cast<LmsePmoveCb>(e.fn), pm, ps, clientNum, isClient, e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnPmovePost", exc, e.fn);
        }
    }
}

void SE_PluginDispatchCalcView(int localClientNum, float viewOrg[3], float viewAngles[3], float* fovOverride) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::CalcView)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::CalcView)) {
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallCalcView(reinterpret_cast<LmseCalcViewCb>(e.fn), localClientNum, viewOrg, viewAngles, fovOverride, e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnCalcView", exc, e.fn);
        }
    }
}

void SE_PluginDispatchCalcViewmodel(int localClientNum, float gunOrientation[7], void* ps) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::CalcViewmodel)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::CalcViewmodel)) {
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallCalcViewmodel(reinterpret_cast<LmseCalcViewmodelCb>(e.fn), localClientNum, gunOrientation, ps, e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnCalcViewmodel", exc, e.fn);
        }
    }
}

void SE_PluginDispatchBulletFire(int attackerEntNum, std::uint32_t weaponIndex, float* damageScale, float* spreadScale) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::BulletFire)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::BulletFire)) {
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallBulletFire(reinterpret_cast<LmseBulletFireCb>(e.fn), attackerEntNum, weaponIndex, damageScale, spreadScale, e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnBulletFire", exc, e.fn);
        }
    }
}

void SE_PluginDispatchNetMessage(int fromServer, int clientNum, const char* channel, const char* payload) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::NetMessage)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::NetMessage)) {
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallNetMessage(reinterpret_cast<LmseNetMessageCb>(e.fn), fromServer, clientNum,
                               channel ? channel : "", payload ? payload : "", e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnNetMessage", exc, e.fn);
        }
    }
}

bool SE_PluginHasDrawCallbacks() {
    return se::plugins::HasCallbacks(se::plugins::CallbackKind::D3D9Draw);
}

void SE_PluginDispatchD3D9Draw(void* d3d9Device, std::uint32_t vpWidth, std::uint32_t vpHeight, float timeSec, float dtSec) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::D3D9Draw)) return;
    LmseRenderDrawInfo info{};
    info.structSize = sizeof(LmseRenderDrawInfo);
    info.d3d9Device = d3d9Device;
    info.viewportWidth = vpWidth;
    info.viewportHeight = vpHeight;
    info.timeSec = timeSec;
    info.dtSec = dtSec;
    info.connState = *reinterpret_cast<const std::int32_t*>(0x02910164u);
    info.keyCatchers = *reinterpret_cast<const std::int32_t*>(0x02910160u);
    dvar_s* clPaused = Dvar_FindVar("cl_paused");
    info.isPaused = (clPaused && clPaused->current.integer != 0) ? 1 : 0;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::D3D9Draw)) {
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallRenderDraw(reinterpret_cast<LmseRenderDrawCb>(e.fn), &info, e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnD3D9Draw", exc, e.fn);
        }
    }
}

void SE_PluginDispatchD3D9DeviceLost(void* d3d9Device) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::D3D9DeviceReset)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::D3D9DeviceReset)) {
        if (!e.fn) continue;
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallDeviceEvent(reinterpret_cast<LmseDeviceEventCb>(e.fn), d3d9Device, e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnD3D9Lost", exc, e.fn);
        }
    }
}

void SE_PluginDispatchD3D9DeviceReset(void* d3d9Device) {
    if (!se::plugins::HasCallbacks(se::plugins::CallbackKind::D3D9DeviceReset)) return;
    for (const auto& e : se::plugins::SnapshotCallbacks(se::plugins::CallbackKind::D3D9DeviceReset)) {
        if (!e.fn2) continue;
        if (se::plugins::IsPluginFaulted(e.pluginId)) continue;
        SehExceptionInfo exc{};
        if (!SehCallDeviceEvent(reinterpret_cast<LmseDeviceEventCb>(e.fn2), d3d9Device, e.userData, &exc)) {
            se::plugins::RemoveCallback(e.handle);
            HandlePluginFault(e.pluginId, "OnD3D9Reset", exc, e.fn2);
        }
    }
}

void SE_ClearTagAtomCache() {
    std::lock_guard<std::mutex> lock(g_tagAtomCacheMutex);
    g_tagAtomCache.clear();
}
