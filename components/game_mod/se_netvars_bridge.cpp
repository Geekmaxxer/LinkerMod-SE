#include "stdafx.h"
#include "se_netvars_bridge.hpp"
#include "se_coop_bridge.hpp"
#include "se_script_vm.hpp"

#include "../se_core/se_gameplay_state.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_manifest.hpp"
#include "../se_core/se_net_chunked.hpp"
#include "../se_core/se_netvars.hpp"
#include "../se_core/se_plugin_host.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../se_core/se_version.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr std::uint64_t kDeltaFlushIntervalMs = 50u;
constexpr std::uint64_t kResyncReqCooldownMs = 1000u;
constexpr int kMaxCallbackDepth = 4;

std::atomic<bool> g_hooksInstalled{false};
std::atomic<bool> g_handshakeInitDone{false};
std::atomic<bool> g_clientHelloSent{false};
std::atomic<std::uint64_t> g_lastFlushMs{0u};
std::atomic<std::uint64_t> g_lastResyncReqMs{0u};
std::atomic<int> g_serverCbDepth{0};
std::atomic<int> g_clientCbDepth{0};

std::uint64_t NowMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool IsServerRunning() {
    return (com_sv_running != nullptr && com_sv_running->current.enabled);
}

bool IsClientInGame() {
    return (cl_ingame != nullptr && cl_ingame->current.enabled);
}

se::netvars::HandshakeInfo BuildLocalHandshakeInfo() {
    se::netvars::HandshakeInfo info{};
    info.lmse_version = LMSE_VERSION_STRING;
    info.api_version = LMSE_API_VERSION;

    const auto& manifest = se::manifest::GetActiveManifest();
    if (manifest.present) {
        info.mod_name = !manifest.name.empty() ? manifest.name : manifest.fs_game;
        info.mod_version = !manifest.version.empty() ? manifest.version : "0.0.0";
    } else {
        if (const dvar_s* fsGame = Dvar_FindVar("fs_game")) {
            if (fsGame->type == DVAR_TYPE_STRING && fsGame->current.string && fsGame->current.string[0] != '\0') {
                info.mod_name = fsGame->current.string;
            }
        }
        info.mod_version = "0.0.0";
    }

    const auto plugins = se::plugins::ListPlugins();
    std::vector<std::pair<std::string, std::string>> pairs;
    pairs.reserve(plugins.size());
    for (const auto& p : plugins) {
        if (!p.faulted) {
            pairs.emplace_back(p.name, p.sha256);
        }
    }
    info.plugins_digest = se::netvars::ComputePluginsDigest(pairs);
    return info;
}

void EnsureLocalHandshakeInitialized() {
    bool expected = false;
    if (g_handshakeInitDone.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        se::netvars::SetLocalHandshakeInfo(BuildLocalHandshakeInfo());
    }
}

// =========================================================================
// VM Conversion Helpers
// =========================================================================

const char* ReadStringArgSafe(scriptInstance_t inst, unsigned int idx) {
    if (se::vm::GetNumParam(inst) <= idx) return nullptr;
    const int t = se::vm::GetType(idx, inst);
    if (t != se::vm::kVarString && t != se::vm::kVarIString) return nullptr;
    return se::vm::GetString(idx, inst);
}

// Parses entOrGlobal: undefined, level (struct), or -1 -> global (-1); entity or int [0..1023] -> entNum.
bool ParseScopeArg(scriptInstance_t inst, unsigned int idx, int& outEntNum) {
    if (se::vm::GetNumParam(inst) <= idx) {
        outEntNum = se::netvars::kGlobalEntNum;
        return true;
    }
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarUndefined) {
        outEntNum = se::netvars::kGlobalEntNum;
        return true;
    }
    if (t == se::vm::kVarInteger) {
        const int v = se::vm::GetInt(idx, inst);
        if (!se::netvars::IsValidScope(v)) return false;
        outEntNum = v;
        return true;
    }
    if (t == se::vm::kVarPointer) {
        const unsigned int objId = se::vm::GetObject(idx, inst);
        const unsigned int objType = se::vm::GetObjectType(inst, objId);
        if (objType == se::vm::kObjTypeEntity) {
            const scr_entref_t ref = se::vm::GetEntityRef(idx, inst);
            if (ref.classnum == 0u && ref.entnum <= static_cast<unsigned int>(se::netvars::kMaxEntNum)) {
                outEntNum = static_cast<int>(ref.entnum);
                return true;
            }
            return false;
        }
        if (objType == se::vm::kObjTypeObject || objType == se::vm::kObjTypeStruct) {
            // `level` in BO1 GSC/CSC is VAR_OBJECT (0x11)
            outEntNum = se::netvars::kGlobalEntNum;
            return true;
        }
    }
    return false;
}

bool ReadNetVarValueArg(scriptInstance_t inst, unsigned int idx, se::netvars::NetVarValue& outVal) {
    if (se::vm::GetNumParam(inst) <= idx) return false;
    const int t = se::vm::GetType(idx, inst);
    switch (t) {
    case se::vm::kVarInteger:
        outVal = se::netvars::NetVarValue::MakeInt(static_cast<std::int64_t>(se::vm::GetInt(idx, inst)));
        return true;
    case se::vm::kVarFloat: {
        const float f = se::vm::GetFloat(idx, inst);
        if (!std::isfinite(f)) return false;
        outVal = se::netvars::NetVarValue::MakeFloat(static_cast<double>(f));
        return se::netvars::IsValidValue(outVal);
    }
    case se::vm::kVarString:
    case se::vm::kVarIString: {
        const char* s = se::vm::GetString(idx, inst);
        outVal = se::netvars::NetVarValue::MakeString(s ? s : "");
        return se::netvars::IsValidValue(outVal);
    }
    case se::vm::kVarVector: {
        float v[3]{0.0f, 0.0f, 0.0f};
        se::vm::GetVector(idx, v, inst);
        if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2])) return false;
        outVal = se::netvars::NetVarValue::MakeVec3(v[0], v[1], v[2]);
        return se::netvars::IsValidValue(outVal);
    }
    default:
        return false;
    }
}

void PushNetVarValue(scriptInstance_t inst, const se::netvars::NetVarValue& val) {
    switch (val.type) {
    case se::netvars::ValueType::Bool:
        se::vm::AddBool(val.boolVal, inst);
        break;
    case se::netvars::ValueType::Int:
        se::vm::AddInt(static_cast<int>(val.intVal), inst);
        break;
    case se::netvars::ValueType::Float:
        se::vm::AddFloat(static_cast<float>(val.floatVal), inst);
        break;
    case se::netvars::ValueType::String:
        se::vm::AddString(val.strVal.c_str(), inst);
        break;
    case se::netvars::ValueType::Vec3:
        se::vm::AddVector(val.vec3Val.data(), inst);
        break;
    case se::netvars::ValueType::Undefined:
    default:
        se::vm::AddUndefined(inst);
        break;
    }
}

se::vm::SavedValue NetVarToSavedValue(const se::netvars::NetVarValue& val) {
    switch (val.type) {
    case se::netvars::ValueType::Bool:
        return se::vm::MakeIntValue(val.boolVal ? 1 : 0);
    case se::netvars::ValueType::Int:
        return se::vm::MakeIntValue(static_cast<int>(val.intVal));
    case se::netvars::ValueType::Float:
        return se::vm::MakeFloatValue(static_cast<float>(val.floatVal));
    case se::netvars::ValueType::String:
        return se::vm::MakeStringValue(val.strVal.c_str());
    case se::netvars::ValueType::Vec3:
        return se::vm::MakeVectorValue(val.vec3Val.data());
    case se::netvars::ValueType::Undefined:
    default:
        return se::vm::MakeUndefinedValue();
    }
}

void DispatchChangeEventsToScript(scriptInstance_t inst,
                                  const std::vector<se::netvars::NetVarChangeEvent>& events) {
    const int instIdx = (inst == SCRIPTINSTANCE_CLIENT)
        ? se::netvars::kClientInstance : se::netvars::kServerInstance;
    if (events.empty() || !se::netvars::HasChangeListeners(instIdx) || !se::vm::IsVmActive(inst)) {
        return;
    }

    auto& depthAtomic = (inst == SCRIPTINSTANCE_CLIENT) ? g_clientCbDepth : g_serverCbDepth;
    if (depthAtomic.fetch_add(1, std::memory_order_acq_rel) >= kMaxCallbackDepth) {
        depthAtomic.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }

    for (const auto& ev : events) {
        if (ev.key.empty()) continue;
        const auto listeners = se::netvars::SnapshotChangeListeners(instIdx, ev.key);
        if (listeners.empty()) continue;

        std::vector<se::vm::SavedValue> args;
        args.reserve(3u);
        args.push_back(se::vm::MakeIntValue(ev.entNum));
        args.push_back(se::vm::MakeStringValue(ev.key.c_str()));
        args.push_back(NetVarToSavedValue(ev.newVal));

        for (const auto& l : listeners) {
            se::vm::SavedValue ret{};
            se::vm::ExecCallbackWithReturn(inst, l.funcHandle, args, ret);
            se::vm::ReleaseSavedValue(ret, inst);
        }
        se::vm::ReleaseSavedValues(args, inst);
    }

    depthAtomic.fetch_sub(1, std::memory_order_acq_rel);
}

void DispatchSingleChangeToScript(scriptInstance_t inst, const se::netvars::NetVarChangeEvent& ev) {
    if (ev.key.empty()) return;
    std::vector<se::netvars::NetVarChangeEvent> one;
    one.push_back(ev);
    DispatchChangeEventsToScript(inst, one);
}

// =========================================================================
// Wire Sync Helpers (Over Wave 9 Chunked NetBus)
// =========================================================================

bool SendFullSnapshotToClient(int clientNum) {
    const LmseNetApi* netApi = SE_GetNetApi();
    if (!netApi || !netApi->SendToClientLarge) return false;

    std::vector<std::string> pages;
    std::uint64_t rev = 0u;
    if (!se::netvars::ServerStore().BuildFullSnapshotPages(pages, rev)) {
        return false;
    }

    bool allOk = true;
    for (const auto& page : pages) {
        if (netApi->SendToClientLarge(clientNum, se::netvars::kNetVarChannel, page.c_str()) == 0) {
            allOk = false;
        }
    }
    return allOk;
}

void SyncAbilityStateToClient(int clientNum) {
    const LmseNetApi* netApi = SE_GetNetApi();
    if (!netApi || !netApi->SendToClientLarge) return;

    std::string payload;
    if (!se::netvars::BuildCurrentAbilitySyncPayload(payload)) {
        if (!se::gameplay::HasActiveMoveMods()) return;
        se::netvars::AbilitySyncState st{};
        st.globalConfig = se::netvars::AbilityConfigFromGameplayProfile(
            se::gameplay::GetEffectiveMoveProfile(-1));
        for (int c = 0; c < se::netvars::kMaxCoopClients; ++c) {
            const auto prof = se::gameplay::GetEffectiveMoveProfile(c);
            if (prof.enabled) {
                st.perClientConfigs[c] = se::netvars::AbilityConfigFromGameplayProfile(prof);
            }
        }
        se::netvars::SetActiveAbilitySyncState(st, false);
        if (!se::netvars::BuildCurrentAbilitySyncPayload(payload)) return;
    }

    netApi->SendToClientLarge(clientNum, se::netvars::kAbilityChannel, payload.c_str());
}

bool FlushServerDeltasInternal() {
    if (!IsServerRunning()) return false;
    const LmseNetApi* netApi = SE_GetNetApi();
    if (!netApi || !netApi->BroadcastToClientsLarge) return false;

    bool sentAny = false;
    auto& srv = se::netvars::ServerStore();
    while (srv.HasDirtyDelta()) {
        const std::uint64_t sinceRev = srv.LastFlushedRevision();
        std::string payload;
        std::uint64_t newRev = sinceRev;
        if (!srv.BuildDeltaPayload(sinceRev, payload, newRev)) {
            break;
        }
        if (netApi->BroadcastToClientsLarge(se::netvars::kNetVarChannel, payload.c_str()) == 0) {
            se::log::Warn("netvars", "broadcast delta failed rev=%llu",
                          static_cast<unsigned long long>(newRev));
            break;
        }
        srv.MarkFlushed(newRev);
        sentAny = true;
        if (newRev <= sinceRev) break;
    }

    if (se::netvars::HasDirtyAbilitySync()) {
        std::string abPayload;
        if (se::netvars::ConsumeDirtyAbilitySyncPayload(abPayload)) {
            if (netApi->BroadcastToClientsLarge(se::netvars::kAbilityChannel, abPayload.c_str()) != 0) {
                sentAny = true;
            }
        }
    }

    return sentAny;
}

// =========================================================================
// GSC & CSC Builtin Implementations
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetNetVar() {
    if (Inst != SCRIPTINSTANCE_SERVER) {
        se::log::Warn("netvars", "SE_SetNetVar ignored on client VM (server is authoritative)");
        se::vm::AddBool(false, Inst);
        return;
    }
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddBool(false, Inst);
        return;
    }
    int entNum = se::netvars::kGlobalEntNum;
    if (!ParseScopeArg(Inst, 0, entNum)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* key = ReadStringArgSafe(Inst, 1);
    if (!key || !*key) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::netvars::NetVarValue val{};
    if (!ReadNetVarValueArg(Inst, 2, val)) {
        se::vm::AddBool(false, Inst);
        return;
    }

    se::netvars::NetVarChangeEvent ev{};
    const bool ok = se::netvars::ServerStore().Set(entNum, key, val, &ev);
    if (ok && !ev.key.empty()) {
        DispatchSingleChangeToScript(SCRIPTINSTANCE_SERVER, ev);
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetNetVar() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 2) {
        se::vm::AddUndefined(Inst);
        return;
    }

    int entNum = se::netvars::kGlobalEntNum;
    const char* key = nullptr;
    const bool validScope = ParseScopeArg(Inst, 0, entNum);
    if (validScope) {
        key = ReadStringArgSafe(Inst, 1);
    }

    const auto& store = (Inst == SCRIPTINSTANCE_CLIENT)
        ? se::netvars::ClientStore()
        : se::netvars::ServerStore();

    se::netvars::NetVarValue val{};
    if (validScope && key && *key && store.Get(entNum, key, val)) {
        PushNetVarValue(Inst, val);
        return;
    }

    // Fallback to optional defaultVal argument if provided
    if (argc >= 3) {
        se::vm::SavedValue defVal = se::vm::CaptureStackParam(2, Inst);
        se::vm::PushSavedValue(defVal, Inst);
        se::vm::ReleaseSavedValue(defVal, Inst);
        return;
    }
    se::vm::AddUndefined(Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_HasNetVar() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddBool(false, Inst);
        return;
    }
    int entNum = se::netvars::kGlobalEntNum;
    if (!ParseScopeArg(Inst, 0, entNum)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* key = ReadStringArgSafe(Inst, 1);
    if (!key || !*key) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const auto& store = (Inst == SCRIPTINSTANCE_CLIENT)
        ? se::netvars::ClientStore()
        : se::netvars::ServerStore();
    se::vm::AddBool(store.Has(entNum, key), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_DeleteNetVar() {
    if (Inst != SCRIPTINSTANCE_SERVER) {
        se::log::Warn("netvars", "SE_DeleteNetVar ignored on client VM (server is authoritative)");
        se::vm::AddBool(false, Inst);
        return;
    }
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddBool(false, Inst);
        return;
    }
    int entNum = se::netvars::kGlobalEntNum;
    if (!ParseScopeArg(Inst, 0, entNum)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* key = ReadStringArgSafe(Inst, 1);
    if (!key || !*key) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::netvars::NetVarChangeEvent ev{};
    const bool ok = se::netvars::ServerStore().Delete(entNum, key, &ev);
    if (ok && !ev.key.empty()) {
        DispatchSingleChangeToScript(SCRIPTINSTANCE_SERVER, ev);
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearNetVars() {
    if (Inst != SCRIPTINSTANCE_SERVER) {
        se::log::Warn("netvars", "SE_ClearNetVars ignored on client VM (server is authoritative)");
        se::vm::AddBool(false, Inst);
        return;
    }
    std::vector<se::netvars::NetVarChangeEvent> events;
    std::size_t removed = 0u;
    if (se::vm::GetNumParam(Inst) == 0u) {
        removed = se::netvars::ServerStore().ClearAllScopes(&events);
    } else {
        int entNum = se::netvars::kGlobalEntNum;
        if (!ParseScopeArg(Inst, 0, entNum)) {
            se::vm::AddBool(false, Inst);
            return;
        }
        removed = se::netvars::ServerStore().ClearScope(entNum, &events);
    }
    if (!events.empty()) {
        DispatchChangeEventsToScript(SCRIPTINSTANCE_SERVER, events);
    }
    se::vm::AddBool(removed > 0u, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OnNetVarChanged() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    std::string filter;
    const int filterType = se::vm::GetType(0, Inst);
    if (filterType == se::vm::kVarString || filterType == se::vm::kVarIString) {
        const char* s = se::vm::GetString(0, Inst);
        if (s) filter = s;
    } else if (filterType != se::vm::kVarUndefined) {
        se::vm::AddInt(0, Inst);
        return;
    }

    if (se::vm::GetType(1, Inst) != se::vm::kVarFunction) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const unsigned int funcHandle = se::vm::GetFunc(1, Inst);
    const int instIdx = (Inst == SCRIPTINSTANCE_CLIENT)
        ? se::netvars::kClientInstance : se::netvars::kServerInstance;
    const std::uint32_t handle = se::netvars::AddChangeListener(instIdx, funcHandle, filter);
    se::vm::AddInt(static_cast<int>(handle), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_RemoveNetVarListener() {
    if (se::vm::GetNumParam(Inst) < 1 || se::vm::GetType(0, Inst) != se::vm::kVarInteger) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int id = se::vm::GetInt(0, Inst);
    const bool ok = (id > 0) && se::netvars::RemoveChangeListener(static_cast<std::uint32_t>(id));
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetCoopHandshakeStatus() {
    EnsureLocalHandshakeInitialized();

    int clientNum = 0;
    if (se::vm::GetNumParam(Inst) >= 1) {
        const int t = se::vm::GetType(0, Inst);
        if (t == se::vm::kVarInteger) {
            clientNum = se::vm::GetInt(0, Inst);
        } else if (t == se::vm::kVarPointer && Inst == SCRIPTINSTANCE_SERVER) {
            const unsigned int objId = se::vm::GetObject(0, Inst);
            if (se::vm::GetObjectType(Inst, objId) == se::vm::kObjTypeEntity) {
                const scr_entref_t ref = se::vm::GetEntityRef(0, Inst);
                clientNum = (ref.classnum == 0u) ? static_cast<int>(ref.entnum) : -1;
            } else {
                clientNum = -1;
            }
        }
    }

    se::netvars::HandshakeResult res{};
    se::netvars::GetClientHandshakeStatus(clientNum, res);

    se::vm::MakeArray(Inst);
    se::vm::AddArrayKeyInt("verified", res.verified ? 1 : 0, Inst);
    se::vm::AddArrayKeyInt("compatible", res.compatible ? 1 : 0, Inst);
    se::vm::AddArrayKeyString("reason", res.mismatch_reason.c_str(), Inst);
    se::vm::AddArrayKeyString("mod_name", res.peer_info.mod_name.c_str(), Inst);
    se::vm::AddArrayKeyString("lmse_version", res.peer_info.lmse_version.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SyncNetVarsNow() {
    if (Inst != SCRIPTINSTANCE_SERVER) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::vm::AddBool(SE_NetVarsSyncNow(), Inst);
}

} // namespace

void SE_RegisterNetVarsBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    Register(Domain::ServerFunc, "se_setnetvar",              (void*)&Builtin_SE_SetNetVar<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc, "se_setnetvar",              (void*)&Builtin_SE_SetNetVar<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerFunc, "se_getnetvar",              (void*)&Builtin_SE_GetNetVar<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc, "se_getnetvar",              (void*)&Builtin_SE_GetNetVar<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerFunc, "se_hasnetvar",              (void*)&Builtin_SE_HasNetVar<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc, "se_hasnetvar",              (void*)&Builtin_SE_HasNetVar<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerFunc, "se_deletenetvar",           (void*)&Builtin_SE_DeleteNetVar<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc, "se_deletenetvar",           (void*)&Builtin_SE_DeleteNetVar<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerFunc, "se_clearnetvars",           (void*)&Builtin_SE_ClearNetVars<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc, "se_clearnetvars",           (void*)&Builtin_SE_ClearNetVars<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerFunc, "se_onnetvarchanged",        (void*)&Builtin_SE_OnNetVarChanged<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc, "se_onnetvarchanged",        (void*)&Builtin_SE_OnNetVarChanged<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerFunc, "se_removenetvarlistener",   (void*)&Builtin_SE_RemoveNetVarListener<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc, "se_removenetvarlistener",   (void*)&Builtin_SE_RemoveNetVarListener<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerFunc, "se_getcoophandshakestatus", (void*)&Builtin_SE_GetCoopHandshakeStatus<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc, "se_getcoophandshakestatus", (void*)&Builtin_SE_GetCoopHandshakeStatus<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerFunc, "se_syncnetvarsnow",         (void*)&Builtin_SE_SyncNetVarsNow<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc, "se_syncnetvarsnow",         (void*)&Builtin_SE_SyncNetVarsNow<SCRIPTINSTANCE_CLIENT>);

    se::script_reg::RegisterFeature("coop_netvars");
    se::script_reg::RegisterFeature("coop_join_handshake");
    se::script_reg::RegisterFeature("coop_ability_sync");

    se::log::Info("netvars", "registered Wave 17 replicated NetVars, handshake & ability sync builtins");
}

void SE_InstallNetVarsHooks() {
    if (g_hooksInstalled.exchange(true, std::memory_order_acq_rel)) return;
    // NetVars rides directly on Wave 9's verified chunked NetBus (__lmse_nv, __lmse_hs, __lmse_ab);
    // no extra raw executable detours are required.
    se::log::Info("netvars", "Wave 17 NetVars bridge initialized");
}

void SE_UninstallNetVarsHooks() {
    if (!g_hooksInstalled.exchange(false, std::memory_order_acq_rel)) return;
    se::netvars::ResetAll();
    g_handshakeInitDone.store(false, std::memory_order_release);
    g_clientHelloSent.store(false, std::memory_order_release);
    g_lastFlushMs.store(0u, std::memory_order_release);
    g_lastResyncReqMs.store(0u, std::memory_order_release);
}

void SE_ShutdownNetVars(scriptInstance_t inst) {
    if (inst == SCRIPTINSTANCE_SERVER) {
        se::netvars::ResetInstance(se::netvars::kServerInstance);
        g_handshakeInitDone.store(false, std::memory_order_release);
        g_lastFlushMs.store(0u, std::memory_order_release);
        g_serverCbDepth.store(0, std::memory_order_release);
    } else if (inst == SCRIPTINSTANCE_CLIENT) {
        se::netvars::ResetInstance(se::netvars::kClientInstance);
        g_clientHelloSent.store(false, std::memory_order_release);
        g_lastResyncReqMs.store(0u, std::memory_order_release);
        g_clientCbDepth.store(0, std::memory_order_release);
    }
}

void SE_NetVarsOnClientConnect(int clientNum) {
    if (clientNum <= 0 || clientNum >= se::netvars::kMaxCoopClients) return;
    EnsureLocalHandshakeInitialized();
    se::netvars::ClearClientHandshake(clientNum);
    if (se::netvars::ServerStore().HasActiveState()) {
        SendFullSnapshotToClient(clientNum);
    }
    SyncAbilityStateToClient(clientNum);
}

void SE_NetVarsOnClientDisconnect(int clientNum) {
    if (clientNum <= 0 || clientNum >= se::netvars::kMaxCoopClients) return;
    se::netvars::ClearClientHandshake(clientNum);
}

bool SE_NetVarsHandleServerCmd(int clientNum, const char* channel, const char* payload) {
    if (!channel || channel[0] != '_' || channel[1] != '_') return false;
    const std::string_view svPayload(payload ? payload : "");

    if (_stricmp(channel, se::netvars::kHandshakeChannel) == 0) {
        EnsureLocalHandshakeInitialized();
        se::netvars::HandshakeInfo clientInfo{};
        bool isResp = false;
        bool dummyCompat = false;
        std::string dummyReason;
        if (!se::netvars::ParseHandshakePayload(svPayload, clientInfo, isResp, dummyCompat, dummyReason) || isResp) {
            se::log::Warn("netvars", "rejected malformed client handshake from client=%d", clientNum);
            return true;
        }

        const auto res = se::netvars::RecordClientHandshake(clientNum, clientInfo);
        std::string respPayload;
        if (se::netvars::BuildHandshakePayload(se::netvars::GetLocalHandshakeInfo(),
                                               true, res.compatible, res.mismatch_reason, respPayload)) {
            if (const LmseNetApi* netApi = SE_GetNetApi(); netApi && netApi->SendToClientLarge) {
                netApi->SendToClientLarge(clientNum, se::netvars::kHandshakeChannel, respPayload.c_str());
            }
        }

        if (res.compatible) {
            se::log::Info("netvars", "client=%d handshake verified compatible mod='%s' lmse=%s",
                          clientNum, clientInfo.mod_name.c_str(), clientInfo.lmse_version.c_str());
            if (se::netvars::ServerStore().HasActiveState()) {
                SendFullSnapshotToClient(clientNum);
            }
            SyncAbilityStateToClient(clientNum);
        } else {
            se::log::Warn("netvars", "client=%d handshake mismatch: %s",
                          clientNum, res.mismatch_reason.c_str());
        }
        return true;
    }

    if (_stricmp(channel, se::netvars::kNetVarChannel) == 0) {
        std::uint64_t clientRev = 0u;
        if (se::netvars::ParseResyncRequestPayload(svPayload, clientRev)) {
            se::log::Info("netvars", "client=%d requested full NetVar resync (client_rev=%llu)",
                          clientNum, static_cast<unsigned long long>(clientRev));
            SendFullSnapshotToClient(clientNum);
            SyncAbilityStateToClient(clientNum);
        }
        return true;
    }

    return false;
}

bool SE_NetVarsHandleClientCmd(const char* channel, const char* payload) {
    if (!channel || channel[0] != '_' || channel[1] != '_') return false;
    const std::string_view svPayload(payload ? payload : "");

    if (_stricmp(channel, se::netvars::kNetVarChannel) == 0) {
        std::vector<se::netvars::NetVarChangeEvent> changes;
        const auto status = se::netvars::ClientStore().ApplyIncomingPayloadEx(svPayload, changes);
        if (status == se::netvars::ApplyStatus::Applied) {
            DispatchChangeEventsToScript(SCRIPTINSTANCE_CLIENT, changes);
        } else if (status == se::netvars::ApplyStatus::NeedsFullResync) {
            const std::uint64_t now = NowMs();
            std::uint64_t prev = g_lastResyncReqMs.load(std::memory_order_relaxed);
            if (now >= prev && (now - prev) >= kResyncReqCooldownMs) {
                if (g_lastResyncReqMs.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
                    const std::string req = se::netvars::BuildResyncRequestPayload(
                        se::netvars::ClientStore().CurrentRevision());
                    if (const LmseNetApi* netApi = SE_GetNetApi(); netApi && netApi->SendToServerLarge) {
                        netApi->SendToServerLarge(se::netvars::kNetVarChannel, req.c_str());
                    }
                    se::log::Warn("netvars", "client detected NetVar delta gap; requested full snapshot resync");
                }
            }
        } else if (status == se::netvars::ApplyStatus::Malformed) {
            se::log::Warn("netvars", "client rejected malformed __lmse_nv payload");
        }
        return true;
    }

    if (_stricmp(channel, se::netvars::kHandshakeChannel) == 0) {
        se::netvars::HandshakeInfo hostInfo{};
        bool isResp = false;
        bool compat = false;
        std::string reason;
        if (!se::netvars::ParseHandshakePayload(svPayload, hostInfo, isResp, compat, reason) || !isResp) {
            se::log::Warn("netvars", "client rejected malformed __lmse_hs response");
            return true;
        }
        se::netvars::HandshakeResult res{};
        res.verified = true;
        res.compatible = compat;
        res.mismatch_reason = reason;
        res.peer_info = hostInfo;
        se::netvars::SetClientHandshakeResult(0, res);
        if (!compat) {
            se::log::Warn("netvars", "co-op handshake rejected by host: %s", reason.c_str());
        } else {
            se::log::Info("netvars", "co-op handshake accepted by host mod='%s' lmse=%s",
                          hostInfo.mod_name.c_str(), hostInfo.lmse_version.c_str());
        }
        return true;
    }

    if (_stricmp(channel, se::netvars::kAbilityChannel) == 0) {
        se::netvars::AbilitySyncState incoming{};
        if (se::netvars::ApplyAbilitySyncPayload(svPayload, incoming)) {
            se::netvars::SetActiveAbilitySyncState(incoming, false);
            se::netvars::ApplyAbilityConfigToGameplay(incoming.globalConfig, -1);
            for (const auto& kv : incoming.perClientConfigs) {
                se::netvars::ApplyAbilityConfigToGameplay(kv.second, kv.first);
            }
        } else {
            se::log::Warn("netvars", "client rejected malformed __lmse_ab payload");
        }
        return true;
    }

    return false;
}

void SE_NetVarsTick() {
    // Remote client one-shot join handshake announcement
    if (!IsServerRunning() && IsClientInGame() && !g_clientHelloSent.load(std::memory_order_acquire)) {
        bool expected = false;
        if (g_clientHelloSent.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            EnsureLocalHandshakeInitialized();
            std::string helloPayload;
            if (se::netvars::BuildHandshakePayload(se::netvars::GetLocalHandshakeInfo(),
                                                   false, false, "", helloPayload)) {
                if (const LmseNetApi* netApi = SE_GetNetApi(); netApi && netApi->SendToServerLarge) {
                    netApi->SendToServerLarge(se::netvars::kHandshakeChannel, helloPayload.c_str());
                }
            }
        }
    }

    // Lock-free atomic fast-path: zero work when no dirty NetVars or ability sync pending
    if (!se::netvars::ServerStore().HasDirtyDelta() && !se::netvars::HasDirtyAbilitySync()) {
        return;
    }

    if (!IsServerRunning()) return;

    const std::uint64_t now = NowMs();
    std::uint64_t prev = g_lastFlushMs.load(std::memory_order_relaxed);
    if (now >= prev && (now - prev) >= kDeltaFlushIntervalMs) {
        if (g_lastFlushMs.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
            FlushServerDeltasInternal();
        }
    }
}

bool SE_NetVarsSyncNow() {
    return FlushServerDeltasInternal();
}

void SE_NetVarsNotifyAbilityChanged() {
    if (!IsServerRunning()) return;
    se::netvars::AbilitySyncState st = se::netvars::GetActiveAbilitySyncState();
    st.globalConfig = se::netvars::AbilityConfigFromGameplayProfile(
        se::gameplay::GetEffectiveMoveProfile(-1));
    st.perClientConfigs.clear();
    for (int c = 0; c < se::netvars::kMaxCoopClients; ++c) {
        const auto prof = se::gameplay::GetEffectiveMoveProfile(c);
        if (prof.enabled) {
            st.perClientConfigs[c] = se::netvars::AbilityConfigFromGameplayProfile(prof);
        }
    }
    se::netvars::SetActiveAbilitySyncState(st, true);
}
