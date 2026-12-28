#include "stdafx.h"
#include "se_script_bridge.hpp"
#include "se_assets_v3_bridge.hpp"
#include "se_audio_bridge.hpp"
#include "se_audio_v3_bridge.hpp"
#include "se_client_ent_bridge.hpp"
#include "se_coop_bridge.hpp"
#include "se_debug_bridge.hpp"
#include "se_events.hpp"
#include "se_gameplay_bridge.hpp"
#include "se_gameplay_v3_bridge.hpp"
#include "se_gamepad_bridge.hpp"
#include "se_geom3d_bridge.hpp"
#include "se_hotwatch_bridge.hpp"
#include "se_input_bridge.hpp"
#include "se_navmesh_bridge.hpp"
#include "se_netvars_bridge.hpp"
#include "se_prof_snap_bridge.hpp"
#include "se_projectile_v2_bridge.hpp"
#include "se_render_bridge.hpp"
#include "se_render_v3_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_snapshot_bridge.hpp"
#include "se_stdlib_bridge.hpp"
#include "se_ui_bridge.hpp"
#include "se_vm_provenance.hpp"
#include "se_vm_utils_bridge.hpp"
#include "se_world_bridge.hpp"

#include "../se_core/se_event_registry.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_script_detours.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../se_core/se_version.hpp"

#include <cstring>
#include <string>
#include <vector>

namespace {

using GetBuiltin_t = void*(__cdecl*)(const char** pName, int* type);
using VM_Execute_t = unsigned int(__cdecl*)(scriptInstance_t inst, unsigned int localId, const char* pos, unsigned int paramcount);

GetBuiltin_t Scr_GetFunction_o = nullptr;
GetBuiltin_t CScr_GetFunction_o = nullptr;
GetBuiltin_t GScr_GetMethod_o = nullptr;
GetBuiltin_t CScr_GetMethod_o = nullptr;
VM_Execute_t VM_Execute_o = nullptr;

bool g_scriptExtenderInstalled = false;

void* __cdecl hk_Scr_GetFunction(const char** pName, int* type) {
    void* stock = Scr_GetFunction_o ? Scr_GetFunction_o(pName, type) : nullptr;
    if (stock) return stock;
    if (!pName || !*pName) return nullptr;
    if (const auto* entry = se::script_reg::Find(se::script_reg::Domain::ServerFunc, *pName)) {
        if (type) *type = entry->developer_only ? 1 : 0;
        return entry->fn;
    }
    return nullptr;
}

void* __cdecl hk_CScr_GetFunction(const char** pName, int* type) {
    void* stock = CScr_GetFunction_o ? CScr_GetFunction_o(pName, type) : nullptr;
    if (stock) return stock;
    if (!pName || !*pName) return nullptr;
    if (const auto* entry = se::script_reg::Find(se::script_reg::Domain::ClientFunc, *pName)) {
        if (type) *type = entry->developer_only ? 1 : 0;
        return entry->fn;
    }
    return nullptr;
}

void* __cdecl hk_GScr_GetMethod(const char** pName, int* type) {
    void* stock = GScr_GetMethod_o ? GScr_GetMethod_o(pName, type) : nullptr;
    if (stock) return stock;
    if (!pName || !*pName) return nullptr;
    if (const auto* entry = se::script_reg::Find(se::script_reg::Domain::ServerMethod, *pName)) {
        if (type) *type = entry->developer_only ? 1 : 0;
        return entry->fn;
    }
    return nullptr;
}

void* __cdecl hk_CScr_GetMethod(const char** pName, int* type) {
    void* stock = CScr_GetMethod_o ? CScr_GetMethod_o(pName, type) : nullptr;
    if (stock) return stock;
    if (!pName || !*pName) return nullptr;
    if (const auto* entry = se::script_reg::Find(se::script_reg::Domain::ClientMethod, *pName)) {
        if (type) *type = entry->developer_only ? 1 : 0;
        return entry->fn;
    }
    return nullptr;
}

extern "C" std::uintptr_t __cdecl SE_ResolveVmCallTarget_C(int inst, std::uintptr_t codepos) {
    return se::detours::ResolveVmCallTarget(inst, codepos);
}

static const std::uintptr_t kVmCallSiteReturn = 0x008AAEABu;

void __declspec(naked) mfh_VM_Execute_0_CallSite() {
    __asm {
        cmp byte ptr [se::detours::g_se_has_detours_flag + esi], 0
        jz fast_path
        push eax
        push ecx
        push edx
        push ebx
        push esi
        call SE_ResolveVmCallTarget_C
        add esp, 8
        mov ebx, eax
        pop edx
        pop ecx
        pop eax
    fast_path:
        mov ecx, [eax]
        mov edx, [ebp + 0x64]
        mov [ecx + 8], edx
        jmp kVmCallSiteReturn
    }
}

unsigned int __cdecl hk_VM_Execute(scriptInstance_t inst, unsigned int localId, const char* pos, unsigned int paramcount) {
    if ((inst == SCRIPTINSTANCE_SERVER || inst == SCRIPTINSTANCE_CLIENT) &&
        se::detours::g_se_has_detours_flag[static_cast<int>(inst)] != 0u && pos != nullptr) {
        const auto resolved = se::detours::ResolveVmCallTarget(
            static_cast<int>(inst), reinterpret_cast<std::uintptr_t>(pos));
        pos = reinterpret_cast<const char*>(resolved);
    }
    return VM_Execute_o(inst, localId, pos, paramcount);
}

// =========================================================================
// Shared GSC / CSC Introspection Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetVersion() {
    constexpr int packed = (LMSE_VERSION_MAJOR << 16) | (LMSE_VERSION_MINOR << 8) | LMSE_VERSION_PATCH;
    se::vm::AddInt(packed, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetVersionString() {
    se::vm::AddString(LMSE_VERSION_STRING, Inst);
}

bool IsStringType(int t) {
    return t == se::vm::kVarString || t == se::vm::kVarIString;
}

bool TryGetStringParam(unsigned int idx, scriptInstance_t inst, const char*& outStr) {
    outStr = nullptr;
    if (idx >= se::vm::GetNumParam(inst)) return false;
    if (!IsStringType(se::vm::GetType(idx, inst))) return false;
    outStr = se::vm::GetString(idx, inst);
    return outStr != nullptr;
}

bool IsEntityInUse(int entnum) {
    if (entnum < 0 || entnum >= MAX_GENTITIES) return false;
    return reinterpret_cast<const std::uint8_t*>(&g_entities[entnum])[0xDDu] != 0u;
}

bool TryGetEntityRefParam(unsigned int idx, scriptInstance_t inst, scr_entref_t& outRef) {
    if (idx >= se::vm::GetNumParam(inst)) return false;
    if (se::vm::GetType(idx, inst) != se::vm::kVarPointer) return false;
    const unsigned int objId = se::vm::GetObject(idx, inst);
    if (objId == 0u || se::vm::GetObjectType(inst, objId) != se::vm::kObjTypeEntity) {
        return false;
    }
    outRef = se::vm::GetEntityRef(idx, inst);
    return true;
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_HasFeature() {
    const char* name = nullptr;
    if (!TryGetStringParam(0, Inst, name)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::vm::AddBool(se::script_reg::HasFeature(name), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_HasPlugin() {
    const char* name = nullptr;
    if (!TryGetStringParam(0, Inst, name)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::vm::AddBool(se::script_reg::HasPlugin(name), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_BuiltinFunctionExists() {
    const char* raw = nullptr;
    if (!TryGetStringParam(0, Inst, raw) || !*raw) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const std::string lower = se::script_reg::NormalizeName(raw);
    const char* pName = lower.c_str();
    int dummyType = 0;
    bool exists = false;
    if constexpr (Inst == SCRIPTINSTANCE_SERVER) {
        exists = (Scr_GetFunction_o && Scr_GetFunction_o(&pName, &dummyType) != nullptr) ||
                 se::script_reg::Exists(se::script_reg::Domain::ServerFunc, lower);
    } else {
        exists = (CScr_GetFunction_o && CScr_GetFunction_o(&pName, &dummyType) != nullptr) ||
                 se::script_reg::Exists(se::script_reg::Domain::ClientFunc, lower);
    }
    se::vm::AddBool(exists, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_BuiltinMethodExists() {
    const char* raw = nullptr;
    if (!TryGetStringParam(0, Inst, raw) || !*raw) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const std::string lower = se::script_reg::NormalizeName(raw);
    const char* pName = lower.c_str();
    int dummyType = 0;
    bool exists = false;
    if constexpr (Inst == SCRIPTINSTANCE_SERVER) {
        exists = (GScr_GetMethod_o && GScr_GetMethod_o(&pName, &dummyType) != nullptr) ||
                 se::script_reg::Exists(se::script_reg::Domain::ServerMethod, lower);
    } else {
        exists = (CScr_GetMethod_o && CScr_GetMethod_o(&pName, &dummyType) != nullptr) ||
                 se::script_reg::Exists(se::script_reg::Domain::ClientMethod, lower);
    }
    se::vm::AddBool(exists, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ListBuiltins() {
    std::string filter = "all";
    const char* s = nullptr;
    if (TryGetStringParam(0, Inst, s) && *s) {
        filter = se::script_reg::NormalizeName(s);
    }

    constexpr auto funcDomain = (Inst == SCRIPTINSTANCE_SERVER)
        ? se::script_reg::Domain::ServerFunc
        : se::script_reg::Domain::ClientFunc;
    constexpr auto methodDomain = (Inst == SCRIPTINSTANCE_SERVER)
        ? se::script_reg::Domain::ServerMethod
        : se::script_reg::Domain::ClientMethod;

    se::vm::MakeArray(Inst);
    if (filter == "all" || filter == "func" || filter == "function" || filter == "functions") {
        for (const auto& name : se::script_reg::ListNames(funcDomain)) {
            se::vm::AddString(name.c_str(), Inst);
            se::vm::AddArray(Inst);
        }
    }
    if (filter == "all" || filter == "method" || filter == "methods") {
        for (const auto& name : se::script_reg::ListNames(methodDomain)) {
            se::vm::AddString(name.c_str(), Inst);
            se::vm::AddArray(Inst);
        }
    }
}

template <scriptInstance_t Inst>
void __cdecl Method_SE_GetEntNum(scr_entref_t entref) {
    se::vm::AddInt(static_cast<int>(entref.entnum), Inst);
}

// =========================================================================
// ReplaceFunc / HookFunc / UnhookFunc / CallOriginal / SE_BypassNextDetour
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_ReplaceFunc() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddBool(false, Inst);
        return;
    }
    if (se::vm::GetType(0, Inst) != se::vm::kVarFunction || se::vm::GetType(1, Inst) != se::vm::kVarFunction) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* origPos = se::vm::CodePosFromHandle(Inst, se::vm::GetFunc(0, Inst));
    const char* newPos = se::vm::CodePosFromHandle(Inst, se::vm::GetFunc(1, Inst));
    if (!origPos || !newPos) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const bool ok = se::detours::ReplaceFunc(
        static_cast<int>(Inst),
        reinterpret_cast<std::uintptr_t>(origPos),
        reinterpret_cast<std::uintptr_t>(newPos));
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_HookFunc() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    if (se::vm::GetType(0, Inst) != se::vm::kVarFunction || se::vm::GetType(1, Inst) != se::vm::kVarFunction) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* origPos = se::vm::CodePosFromHandle(Inst, se::vm::GetFunc(0, Inst));
    const char* hookPos = se::vm::CodePosFromHandle(Inst, se::vm::GetFunc(1, Inst));
    if (!origPos || !hookPos) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::uint32_t handle = se::detours::HookFunc(
        static_cast<int>(Inst),
        reinterpret_cast<std::uintptr_t>(origPos),
        reinterpret_cast<std::uintptr_t>(hookPos));
    se::vm::AddInt(static_cast<int>(handle), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_UnhookFunc() {
    if (se::vm::GetNumParam(Inst) < 1 || se::vm::GetType(0, Inst) != se::vm::kVarInteger) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int handle = se::vm::GetInt(0, Inst);
    const bool ok = (handle > 0) && se::detours::UnhookFunc(static_cast<int>(Inst), static_cast<std::uint32_t>(handle));
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_BypassNextDetour() {
    if (se::vm::GetNumParam(Inst) < 1 || se::vm::GetType(0, Inst) != se::vm::kVarFunction) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* origPos = se::vm::CodePosFromHandle(Inst, se::vm::GetFunc(0, Inst));
    if (!origPos) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::detours::SetBypassNext(static_cast<int>(Inst), reinterpret_cast<std::uintptr_t>(origPos));
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void ExecuteCallOriginalCommon(bool hasEntRef, scr_entref_t entref) {
    const unsigned int numParams = se::vm::GetNumParam(Inst);
    if (numParams < 1) {
        se::vm::AddUndefined(Inst);
        return;
    }

    se::detours::NextTarget next{};
    const int arg0Type = se::vm::GetType(0, Inst);
    if (arg0Type == se::vm::kVarInteger) {
        const int h = se::vm::GetInt(0, Inst);
        if (h > 0) {
            next = se::detours::ResolveNextForHandle(static_cast<int>(Inst), static_cast<std::uint32_t>(h));
        }
    } else if (arg0Type == se::vm::kVarFunction) {
        const char* origPos = se::vm::CodePosFromHandle(Inst, se::vm::GetFunc(0, Inst));
        if (origPos) {
            next = se::detours::ResolveRawOriginal(static_cast<int>(Inst), reinterpret_cast<std::uintptr_t>(origPos));
        }
    }

    if (!next.valid || !next.target_pos) {
        se::vm::AddUndefined(Inst);
        return;
    }

    const unsigned int targetHandle = se::vm::HandleFromCodePos(Inst, reinterpret_cast<const char*>(next.target_pos));
    if (!targetHandle) {
        se::vm::AddUndefined(Inst);
        return;
    }

    std::vector<se::vm::SavedValue> forwardArgs;
    if (numParams > 1) {
        forwardArgs.reserve(numParams - 1u);
        for (unsigned int i = 1; i < numParams; ++i) {
            forwardArgs.push_back(se::vm::CaptureStackParam(i, Inst));
        }
    }

    if (next.bypass_orig_pos != 0) {
        se::detours::SetBypassNext(static_cast<int>(Inst), next.bypass_orig_pos);
    }

    se::vm::SavedValue retVal{};
    const bool ok = hasEntRef
        ? se::vm::ExecEntCallbackWithReturn(Inst, entref, targetHandle, forwardArgs, retVal)
        : se::vm::ExecCallbackWithReturn(Inst, targetHandle, forwardArgs, retVal);

    if (next.bypass_orig_pos != 0) {
        se::detours::ClearBypassNext(static_cast<int>(Inst));
    }

    se::vm::ReleaseSavedValues(forwardArgs, Inst);
    if (ok) {
        se::vm::PushSavedValue(retVal, Inst);
    } else {
        se::vm::AddUndefined(Inst);
    }
    se::vm::ReleaseSavedValue(retVal, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_CallOriginal() {
    scr_entref_t unused{};
    ExecuteCallOriginalCommon<Inst>(false, unused);
}

template <scriptInstance_t Inst>
void __cdecl Method_CallOriginal(scr_entref_t entref) {
    ExecuteCallOriginalCommon<Inst>(true, entref);
}

// =========================================================================
// Event Bus & Net Bus Registration Builtins
// =========================================================================

template <scriptInstance_t Inst, se::events::EventType EvType>
void __cdecl Builtin_RegisterEventListener() {
    if (se::vm::GetNumParam(Inst) < 1 || se::vm::GetType(0, Inst) != se::vm::kVarFunction) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const unsigned int funcHandle = se::vm::GetFunc(0, Inst);
    std::string filter;
    const char* f = nullptr;
    if (TryGetStringParam(1, Inst, f)) {
        filter = f;
    }
    const std::uint32_t id = se::events::AddListener(EvType, static_cast<int>(Inst), funcHandle, filter);
    se::vm::AddInt(static_cast<int>(id), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_RemoveListener() {
    if (se::vm::GetNumParam(Inst) < 1 || se::vm::GetType(0, Inst) != se::vm::kVarInteger) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int id = se::vm::GetInt(0, Inst);
    const bool ok = (id > 0) && se::events::RemoveListener(static_cast<std::uint32_t>(id));
    se::vm::AddBool(ok, Inst);
}

void __cdecl GScr_SE_SendToClient() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 3) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    int clientNum = -1;
    const int t0 = se::vm::GetType(0, SCRIPTINSTANCE_SERVER);
    if (t0 == se::vm::kVarInteger) {
        clientNum = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    } else if (t0 == se::vm::kVarPointer) {
        scr_entref_t ref{};
        if (!TryGetEntityRefParam(0, SCRIPTINSTANCE_SERVER, ref) ||
            ref.classnum != 0 || ref.entnum >= MAX_GENTITIES ||
            !IsEntityInUse(static_cast<int>(ref.entnum)) ||
            g_entities[ref.entnum].client == nullptr) {
            se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
            return;
        }
        clientNum = static_cast<int>(ref.entnum);
    } else {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const char* channel = nullptr;
    const char* payload = nullptr;
    if (!TryGetStringParam(1, SCRIPTINSTANCE_SERVER, channel) ||
        !TryGetStringParam(2, SCRIPTINSTANCE_SERVER, payload)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const bool ok = SE_SendNetMessageToClient(clientNum, channel, payload);
    se::vm::AddBool(ok, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_BroadcastToClients() {
    const char* channel = nullptr;
    const char* payload = nullptr;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, channel) ||
        !TryGetStringParam(1, SCRIPTINSTANCE_SERVER, payload)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const bool ok = SE_SendNetMessageToClient(-1, channel, payload);
    se::vm::AddBool(ok, SCRIPTINSTANCE_SERVER);
}

void __cdecl CScr_SE_SendToServer() {
    const char* channel = nullptr;
    const char* payload = nullptr;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_CLIENT, channel) ||
        !TryGetStringParam(1, SCRIPTINSTANCE_CLIENT, payload)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_CLIENT);
        return;
    }
    const bool ok = SE_SendNetMessageToServer(channel, payload);
    se::vm::AddBool(ok, SCRIPTINSTANCE_CLIENT);
}

// =========================================================================
// VM Provenance Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_DumpActiveThreads() {
    unsigned int maxCount = 64;
    if (se::vm::GetNumParam(Inst) >= 1 && se::vm::GetType(0, Inst) == se::vm::kVarInteger) {
        const int v = se::vm::GetInt(0, Inst);
        if (v > 0) maxCount = static_cast<unsigned int>(v);
    }
    SE_Builtin_DumpActiveThreads(Inst, maxCount);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_PrintStackTrace() {
    SE_Builtin_PrintStackTrace(Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetVMStats() {
    SE_Builtin_GetVMStats(Inst);
}

void RegisterCoreBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    // Shared Server + Client functions
    auto regBothFunc = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };
    auto regBothMethod = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerMethod, name, srvFn);
        Register(Domain::ClientMethod, name, cliFn);
    };

    regBothFunc("se_getversion",        (void*)&Builtin_SE_GetVersion<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_GetVersion<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_getversionstring",  (void*)&Builtin_SE_GetVersionString<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_GetVersionString<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_hasfeature",        (void*)&Builtin_SE_HasFeature<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_HasFeature<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_hasplugin",         (void*)&Builtin_SE_HasPlugin<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_HasPlugin<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("builtinfunctionexists",(void*)&Builtin_BuiltinFunctionExists<SCRIPTINSTANCE_SERVER>,(void*)&Builtin_BuiltinFunctionExists<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("builtinmethodexists",  (void*)&Builtin_BuiltinMethodExists<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_BuiltinMethodExists<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_listbuiltins",      (void*)&Builtin_SE_ListBuiltins<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_ListBuiltins<SCRIPTINSTANCE_CLIENT>);

    regBothFunc("replacefunc",          (void*)&Builtin_ReplaceFunc<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_ReplaceFunc<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("hookfunc",             (void*)&Builtin_HookFunc<SCRIPTINSTANCE_SERVER>,             (void*)&Builtin_HookFunc<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("unhookfunc",           (void*)&Builtin_UnhookFunc<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_UnhookFunc<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("calloriginal",         (void*)&Builtin_CallOriginal<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_CallOriginal<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_bypassnextdetour",  (void*)&Builtin_SE_BypassNextDetour<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_BypassNextDetour<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_removelistener",    (void*)&Builtin_SE_RemoveListener<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_RemoveListener<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_dumpactivethreads", (void*)&Builtin_SE_DumpActiveThreads<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_DumpActiveThreads<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_printstacktrace",   (void*)&Builtin_SE_PrintStackTrace<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_PrintStackTrace<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_getvmstats",        (void*)&Builtin_SE_GetVMStats<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_GetVMStats<SCRIPTINSTANCE_CLIENT>);

    regBothMethod("calloriginal",       (void*)&Method_CallOriginal<SCRIPTINSTANCE_SERVER>,          (void*)&Method_CallOriginal<SCRIPTINSTANCE_CLIENT>);
    regBothMethod("se_getentnum",       (void*)&Method_SE_GetEntNum<SCRIPTINSTANCE_SERVER>,          (void*)&Method_SE_GetEntNum<SCRIPTINSTANCE_CLIENT>);

    // Server-only Event Bus + Net Bus
    Register(Domain::ServerFunc, "se_onclientcommand",    (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_SERVER, se::events::EventType::ClientCommand>);
    Register(Domain::ServerFunc, "se_onchat",             (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_SERVER, se::events::EventType::Chat>);
    Register(Domain::ServerFunc, "se_ondvarchanged",      (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_SERVER, se::events::EventType::DvarChanged>);
    Register(Domain::ServerFunc, "se_onmapshutdown",      (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_SERVER, se::events::EventType::MapShutdown>);
    Register(Domain::ServerFunc, "se_onpremaprestart",    (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_SERVER, se::events::EventType::PreMapRestart>);
    Register(Domain::ServerFunc, "se_onperkchange",       (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_SERVER, se::events::EventType::PerkChange>);
    Register(Domain::ServerFunc, "se_onactorspawn",       (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_SERVER, se::events::EventType::ActorSpawn>);
    Register(Domain::ServerFunc, "se_onactordamagepre",   (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_SERVER, se::events::EventType::ActorDamagePre>);
    Register(Domain::ServerFunc, "se_onplayerdamagepre",  (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_SERVER, se::events::EventType::PlayerDamagePre>);
    Register(Domain::ServerFunc, "se_onweaponfire",       (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_SERVER, se::events::EventType::WeaponFire>);
    Register(Domain::ServerFunc, "se_onclientmessage",    (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_SERVER, se::events::EventType::ClientMessage>);
    Register(Domain::ServerFunc, "se_sendtoclient",       (void*)&GScr_SE_SendToClient);
    Register(Domain::ServerFunc, "se_broadcasttoclients", (void*)&GScr_SE_BroadcastToClients);

    // Client-only Event Bus + Net Bus
    Register(Domain::ClientFunc, "se_onkeyevent",         (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_CLIENT, se::events::EventType::KeyEvent>);
    Register(Domain::ClientFunc, "se_ondvarchanged",      (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_CLIENT, se::events::EventType::DvarChanged>);
    Register(Domain::ClientFunc, "se_onservermessage",    (void*)&Builtin_RegisterEventListener<SCRIPTINSTANCE_CLIENT, se::events::EventType::ServerMessage>);
    Register(Domain::ClientFunc, "se_sendtoserver",       (void*)&CScr_SE_SendToServer);
}

} // namespace

void SE_InstallScriptExtenderHooks() {
    if (g_scriptExtenderInstalled) return;
    g_scriptExtenderInstalled = true;

    RegisterCoreBuiltins();
    SE_RegisterStdlibBuiltins();
    SE_RegisterRenderBuiltins();
    SE_RegisterInputBuiltins();
    SE_RegisterAudioBuiltins();
    SE_RegisterGameplayBuiltins();
    SE_RegisterDebugBuiltins();
    SE_RegisterUiBuiltins();
    SE_RegisterCoopBuiltins();
    SE_RegisterWorldBuiltins();
    SE_RegisterAssetsV3Builtins();
    SE_RegisterClientEntBuiltins();
    SE_RegisterVmUtilsBuiltins();
    SE_RegisterRenderV3Builtins();
    SE_RegisterHotWatchBuiltins();
    SE_RegisterGeom3dBuiltins();
    SE_RegisterGameplayV3Builtins();
    SE_RegisterNavMeshBuiltins();
    SE_RegisterProjectileV2Builtins();
    SE_RegisterNetVarsBuiltins();
    SE_RegisterAudioV3Builtins();
    SE_RegisterGamepadBuiltins();
    SE_RegisterProfilerBuiltins();
    SE_RegisterSnapshotBuiltins();

    auto& guard = se::GlobalPatchGuard();

    static constexpr std::uint8_t kExpScrGetFunc[10] = {0x56, 0x8B, 0x74, 0x24, 0x0C, 0x57, 0x8B, 0x7C, 0x24, 0x0C};
    static constexpr std::uint8_t kExpCScrGetFunc[10] = {0x53, 0x55, 0x8B, 0x6C, 0x24, 0x0C, 0x8B, 0x5D, 0x00, 0x56};
    static constexpr std::uint8_t kExpGScrGetMeth[10] = {0x56, 0x8B, 0x74, 0x24, 0x08, 0x57, 0x8B, 0x7C, 0x24, 0x10};
    static constexpr std::uint8_t kExpCScrGetMeth[10] = {0x53, 0x55, 0x8B, 0x6C, 0x24, 0x0C, 0x8B, 0x5D, 0x00, 0x56};
    static constexpr std::uint8_t kExpVmCallSite[8] = {0x8B, 0x08, 0x8B, 0x55, 0x64, 0x89, 0x51, 0x08};
    static constexpr std::uint8_t kExpVmExecute[9] = {0x83, 0xEC, 0x2C, 0x53, 0x55, 0x8B, 0x6C, 0x24, 0x38};

    const bool ok1 = guard.VerifyAndDetour("Scr_GetFunction", 0x0052BF80u, kExpScrGetFunc, sizeof(kExpScrGetFunc),
        reinterpret_cast<void*>(&hk_Scr_GetFunction), reinterpret_cast<void**>(&Scr_GetFunction_o));
    const bool ok2 = guard.VerifyAndDetour("CScr_GetFunction", 0x005A50E0u, kExpCScrGetFunc, sizeof(kExpCScrGetFunc),
        reinterpret_cast<void*>(&hk_CScr_GetFunction), reinterpret_cast<void**>(&CScr_GetFunction_o));
    const bool ok3 = guard.VerifyAndDetour("GScr_GetMethod", 0x0068A640u, kExpGScrGetMeth, sizeof(kExpGScrGetMeth),
        reinterpret_cast<void*>(&hk_GScr_GetMethod), reinterpret_cast<void**>(&GScr_GetMethod_o));
    const bool ok4 = guard.VerifyAndDetour("CScr_GetMethod", 0x004B91E0u, kExpCScrGetMeth, sizeof(kExpCScrGetMeth),
        reinterpret_cast<void*>(&hk_CScr_GetMethod), reinterpret_cast<void**>(&CScr_GetMethod_o));

    // Mid-function 8-byte jump patch at VM_Execute_0 universal call/method/thread convergence (0x008AAEA3)
    const std::uintptr_t targetAddr = reinterpret_cast<std::uintptr_t>(&mfh_VM_Execute_0_CallSite);
    const std::uint32_t rel = static_cast<std::uint32_t>(targetAddr - (0x008AAEA3u + 5u));
    std::uint8_t jmpPatch[8] = {0xE9u, 0, 0, 0, 0, 0x90u, 0x90u, 0x90u};
    std::memcpy(jmpPatch + 1, &rel, sizeof(rel));
    const bool ok5 = guard.VerifyAndPatchBytes("VM_Execute_0_CallSite", 0x008AAEA3u,
        kExpVmCallSite, sizeof(kExpVmCallSite), jmpPatch, sizeof(jmpPatch));

    const bool ok6 = guard.VerifyAndDetour("VM_Execute", 0x008ACE60u, kExpVmExecute, sizeof(kExpVmExecute),
        reinterpret_cast<void*>(&hk_VM_Execute), reinterpret_cast<void**>(&VM_Execute_o));

    se::log::Info("script_extender",
        "hooks installed scr_fn=%d cscr_fn=%d gscr_m=%d cscr_m=%d vm_call=%d vm_exec=%d srv_funcs=%u srv_methods=%u cli_funcs=%u cli_methods=%u",
        ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0, ok5 ? 1 : 0, ok6 ? 1 : 0,
        static_cast<unsigned int>(se::script_reg::Count(se::script_reg::Domain::ServerFunc)),
        static_cast<unsigned int>(se::script_reg::Count(se::script_reg::Domain::ServerMethod)),
        static_cast<unsigned int>(se::script_reg::Count(se::script_reg::Domain::ClientFunc)),
        static_cast<unsigned int>(se::script_reg::Count(se::script_reg::Domain::ClientMethod)));
}
