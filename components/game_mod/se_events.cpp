#include "stdafx.h"
#include "se_events.hpp"
#include "se_assets_v3_bridge.hpp"
#include "se_plugin_bridge.hpp"
#include "se_audio_bridge.hpp"
#include "se_audio_v3_bridge.hpp"
#include "se_autoload.hpp"
#include "se_client_ent_bridge.hpp"
#include "se_coop_bridge.hpp"
#include "se_debug_bridge.hpp"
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
#include "se_telemetry.hpp"
#include "se_ui_bridge.hpp"
#include "se_vm_utils_bridge.hpp"
#include "se_world_bridge.hpp"

#include "../se_core/se_event_registry.hpp"
#include "../se_core/se_gameplay_state.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_script_detours.hpp"

#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using Scr_ShutdownSystem_t = void(__cdecl*)(scriptInstance_t inst, unsigned int sys, int bComplete);
using SV_MapRestart_t = void(__cdecl*)();
using G_Damage_t = void(__cdecl*)(gentity_s* targ, gentity_s* inflictor, gentity_s* attacker,
    const float* dir, const float* point, int damage, int dFlags, int mod, int weapon,
    int hitLoc, unsigned int modelIndex, unsigned int partName, int timeOffset);
using SpawnActor_t = gentity_s*(__cdecl*)(gentity_s* spawner, unsigned int targetname, int forceSpawn, int getEnemyInfo);
using CL_KeyEvent_t = void(__cdecl*)(int localClientNum, int key, int down, unsigned int time);
using G_Say_t = void(__cdecl*)(gentity_s* ent, gentity_s* target, int mode, const char* chatText);
using ClientCommand_t = void(__cdecl*)(int clientNum);
using Dvar_SetFromStringByNameFromSource_t = dvar_s*(__cdecl*)(const char* dvarName, const char* string, DvarSetSource source, unsigned int flags);

Scr_ShutdownSystem_t Scr_ShutdownSystem_o = nullptr;
SV_MapRestart_t SV_MapRestart_o = nullptr;
G_Damage_t G_Damage_o = nullptr;
SpawnActor_t SpawnActor_o = nullptr;
CL_KeyEvent_t CL_KeyEvent_o = nullptr;
G_Say_t G_Say_o = nullptr;
ClientCommand_t ClientCommand_o = nullptr;
Dvar_SetFromStringByNameFromSource_t Dvar_SetFromStringByNameFromSource_o = nullptr;

bool g_eventsInstalled = false;

constexpr std::size_t kEventCount = static_cast<std::size_t>(se::events::EventType::Count);
constexpr int kMaxRecursionDepth = 4;
std::array<int, kEventCount> g_recursionDepth{};

struct ScopedDepth {
    std::size_t idx;
    bool entered = false;

    explicit ScopedDepth(se::events::EventType t) : idx(static_cast<std::size_t>(t)) {
        if (idx < kEventCount && g_recursionDepth[idx] < kMaxRecursionDepth) {
            ++g_recursionDepth[idx];
            entered = true;
        }
    }
    ~ScopedDepth() {
        if (entered && idx < kEventCount) {
            --g_recursionDepth[idx];
        }
    }
};

bool IsCancelReturn(const se::vm::SavedValue& ret) {
    return ret.valid && ret.type == se::vm::kVarInteger && ret.u.intValue == 0;
}

int SafeFloatToInt(float v, int fallback = 0, int minVal = INT_MIN, int maxVal = INT_MAX) {
    if (!std::isfinite(v)) return fallback;
    const double d = static_cast<double>(v);
    if (d <= static_cast<double>(minVal)) return minVal;
    if (d >= static_cast<double>(maxVal)) return maxVal;
    return static_cast<int>(d);
}

std::string FormatDvarCurrentValue(const dvar_s* d) {
    if (!d) return {};
    char buf[128]{};
    switch (d->type) {
    case DVAR_TYPE_BOOL:
        return d->current.enabled ? "1" : "0";
    case DVAR_TYPE_INT:
        std::snprintf(buf, sizeof(buf), "%d", d->current.integer);
        return buf;
    case DVAR_TYPE_FLOAT:
        std::snprintf(buf, sizeof(buf), "%g", d->current.value);
        return buf;
    case DVAR_TYPE_ENUM:
        if (d->domain.enumeration.strings &&
            d->current.integer >= 0 &&
            d->current.integer < d->domain.enumeration.stringCount &&
            d->domain.enumeration.strings[d->current.integer]) {
            return d->domain.enumeration.strings[d->current.integer];
        }
        std::snprintf(buf, sizeof(buf), "%d", d->current.integer);
        return buf;
    case DVAR_TYPE_STRING:
        return d->current.string ? d->current.string : "";
    default:
        return {};
    }
}

dvar_s* __cdecl hk_Dvar_SetFromStringByNameFromSource(const char* dvarName, const char* string,
                                                      DvarSetSource source, unsigned int flags) {
    const bool notify = (dvarName && *dvarName && string &&
                         se::events::HasListeners(se::events::EventType::DvarChanged));
    std::string oldValue;
    if (notify) {
        oldValue = FormatDvarCurrentValue(Dvar_FindVar(dvarName));
    }

    dvar_s* res = Dvar_SetFromStringByNameFromSource_o(dvarName, string, source, flags);

    if (notify) {
        SE_NotifyDvarChanged(dvarName, oldValue.c_str(), string);
    }
    return res;
}

void __cdecl hk_Scr_ShutdownSystem(scriptInstance_t inst, unsigned int sys, int bComplete) {
    if (inst == SCRIPTINSTANCE_SERVER && se::vm::IsVmActive(SCRIPTINSTANCE_SERVER) &&
        se::events::HasListeners(se::events::EventType::MapShutdown)) {
        ScopedDepth guard(se::events::EventType::MapShutdown);
        if (guard.entered) {
            const auto listeners = se::events::SnapshotListeners(se::events::EventType::MapShutdown);
            std::vector<se::vm::SavedValue> args;
            args.push_back(se::vm::MakeIntValue(bComplete));
            for (const auto& l : listeners) {
                if (l.inst != SCRIPTINSTANCE_SERVER) continue;
                se::vm::SavedValue ret{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.func_handle, args, ret);
                se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
            }
            se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
        }
    }

    if (inst == SCRIPTINSTANCE_SERVER) {
        SE_OnActiveMarkServerShutdown();
        SE_ShutdownStdlib(inst);
        SE_ShutdownRender(inst);
        SE_ShutdownInput(inst);
        SE_ShutdownGamepad();
        SE_ShutdownGameplay(inst);
        SE_ShutdownWorld(inst);
        SE_ShutdownAssetsV3(inst);
    }

    if (inst == SCRIPTINSTANCE_SERVER || inst == SCRIPTINSTANCE_CLIENT) {
        SE_ShutdownCoop(inst);
        SE_ShutdownAudio(inst);
        SE_ShutdownAudioV3();
        SE_ShutdownClientEnts(inst);
        SE_ShutdownVmUtils(inst);
        SE_ShutdownRenderV3(inst);
        SE_ShutdownHotWatch(inst);
        SE_ShutdownGeom3d(inst);
        SE_ShutdownGameplayV3(inst);
        SE_ShutdownNavMesh(inst);
        SE_ShutdownProjectileV2(inst);
        SE_ShutdownNetVars(inst);
        SE_ShutdownProfiler(inst);
        SE_ShutdownSnapshot(inst);
        SE_ShutdownDebug(inst);
        SE_ShutdownUi(inst);
        SE_PluginDispatchMapShutdown(static_cast<int>(inst), static_cast<int>(sys));
        const auto detoursBefore = se::detours::ActiveDetourCount(static_cast<int>(inst));
        const auto listenersBefore = se::events::TotalListenerCount(static_cast<int>(inst));
        se::detours::ResetInstance(static_cast<int>(inst));
        se::events::ClearInstance(static_cast<int>(inst));
        SE_ClearAutoloadState(static_cast<int>(inst));
        se::log::Info("events", "shutdown_cleanup inst=%d sys=%u complete=%d cleared_detours=%u cleared_listeners=%u",
            static_cast<int>(inst), sys, bComplete,
            static_cast<unsigned int>(detoursBefore),
            static_cast<unsigned int>(listenersBefore));
        se::log::Flush();
    }

    Scr_ShutdownSystem_o(inst, sys, bComplete);
}

std::chrono::steady_clock::time_point g_lastServerTickTime{};
bool g_hasServerTickTime = false;

void __cdecl hk_SV_MapRestart() {
    const auto now = std::chrono::steady_clock::now();
    float dtSec = 0.05f;
    if (g_hasServerTickTime) {
        const float elapsed = std::chrono::duration<float>(now - g_lastServerTickTime).count();
        dtSec = (elapsed < 0.0005f) ? 0.0005f : ((elapsed > 0.1f) ? 0.1f : elapsed);
    }
    g_lastServerTickTime = now;
    g_hasServerTickTime = true;

    SE_TickOnActiveQueue();
    SE_ClientEntsTickServer(dtSec);
    SE_VmUtilsTickServer();
    SE_ProjectileV2TickServer(dtSec);
    SE_NetVarsTick();
    SE_AudioV3UpdateOnGameFrame(dtSec);
    const int restartPending = *reinterpret_cast<const int*>(0x027F7064u);
    const bool svRunning = (com_sv_running != nullptr && com_sv_running->current.enabled);
    if (restartPending != 0 && svRunning) {
        SE_PluginDispatchPreMapRestart();
    }
    if (restartPending != 0 && svRunning &&
        se::vm::IsVmActive(SCRIPTINSTANCE_SERVER) &&
        se::events::HasListeners(se::events::EventType::PreMapRestart)) {
        ScopedDepth guard(se::events::EventType::PreMapRestart);
        if (guard.entered) {
            const auto listeners = se::events::SnapshotListeners(se::events::EventType::PreMapRestart);
            const std::vector<se::vm::SavedValue> noArgs;
            for (const auto& l : listeners) {
                if (l.inst != SCRIPTINSTANCE_SERVER) continue;
                se::vm::SavedValue ret{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.func_handle, noArgs, ret);
                se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
            }
        }
    }
    SV_MapRestart_o();
}

void __cdecl hk_G_Damage(gentity_s* targ, gentity_s* inflictor, gentity_s* attacker,
                         const float* dir, const float* point, int damage, int dFlags, int mod,
                         int weapon, int hitLoc, unsigned int modelIndex, unsigned int partName,
                         int timeOffset) {
    if (!targ) {
        G_Damage_o(targ, inflictor, attacker, dir, point, damage, dFlags, mod, weapon, hitLoc, modelIndex, partName, timeOffset);
        return;
    }

    // Custom perk explosive resistance (MOD_GRENADE=4, SPLASH=5, PROJ=6, PROJ_SPLASH=7, EXPLOSIVE=14)
    if (targ->client && se::gameplay::HasAnyActiveCustomPerks() &&
        (mod == 4 || mod == 5 || mod == 6 || mod == 7 || mod == 14)) {
        const auto mods = se::gameplay::GetCombinedCustomPerkModifiers(static_cast<unsigned char>(targ->client->ps.clientNum));
        if (mods.explosiveDamageScale != 1.0f) {
            damage = SafeFloatToInt(static_cast<float>(damage) * mods.explosiveDamageScale, damage, 0, INT_MAX);
            if (damage <= 0) {
                return;
            }
        }
    }

    // Per-entity / per-hitloc damage multipliers (O(1) atomic fast-path when inactive)
    damage = SE_WorldApplyHitlocDamageScale(*reinterpret_cast<const int*>(targ), hitLoc, damage);
    if (damage <= 0) {
        return;
    }

    if (!se::events::HasListeners(se::events::EventType::PlayerDamagePre) &&
        !se::events::HasListeners(se::events::EventType::ActorDamagePre)) {
        G_Damage_o(targ, inflictor, attacker, dir, point, damage, dFlags, mod, weapon, hitLoc, modelIndex, partName, timeOffset);
        return;
    }

    const auto* targBytes = reinterpret_cast<const std::uint8_t*>(targ);
    const bool isPlayer = (*reinterpret_cast<void* const*>(targBytes + 0x13Cu) != nullptr);
    const bool isActor = (*reinterpret_cast<void* const*>(targBytes + 0x140u) != nullptr);

    const se::events::EventType evType = isPlayer
        ? se::events::EventType::PlayerDamagePre
        : (isActor ? se::events::EventType::ActorDamagePre : se::events::EventType::Count);

    if (evType != se::events::EventType::Count &&
        se::events::HasListeners(evType) &&
        se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        ScopedDepth guard(evType);
        if (guard.entered) {
            const auto listeners = se::events::SnapshotListeners(evType);
            const WeaponVariantDef* wvd = (weapon > 0) ? BG_GetWeaponVariantDef(static_cast<unsigned int>(weapon)) : nullptr;
            const char* weapName = (wvd && wvd->szInternalName) ? wvd->szInternalName : "";

            for (const auto& l : listeners) {
                if (l.inst != SCRIPTINSTANCE_SERVER) continue;
                std::vector<se::vm::SavedValue> args;
                args.reserve(7);
                args.push_back(se::vm::MakeEntityValue(targ, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeEntityValue(attacker, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeEntityValue(inflictor, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeIntValue(damage));
                args.push_back(se::vm::MakeIntValue(mod));
                args.push_back(se::vm::MakeStringValue(weapName));
                args.push_back(se::vm::MakeIntValue(dFlags));

                se::vm::SavedValue ret{};
                const bool ok = se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.func_handle, args, ret);
                se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);

                if (ok && ret.valid) {
                    if (ret.type == se::vm::kVarInteger) {
                        damage = ret.u.intValue;
                        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
                        if (damage <= 0) {
                            return; // Cancelled by callback
                        }
                    } else if (ret.type == se::vm::kVarFloat) {
                        damage = SafeFloatToInt(ret.u.floatValue, damage, 0, INT_MAX);
                        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
                        if (damage <= 0) {
                            return; // Cancelled by callback
                        }
                    } else {
                        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
                    }
                }
            }
        }
    }

    G_Damage_o(targ, inflictor, attacker, dir, point, damage, dFlags, mod, weapon, hitLoc, modelIndex, partName, timeOffset);
}

gentity_s* __cdecl hk_SpawnActor(gentity_s* spawner, unsigned int targetname, int forceSpawn, int getEnemyInfo) {
    gentity_s* actor = SpawnActor_o(spawner, targetname, forceSpawn, getEnemyInfo);
    if (actor && se::events::HasListeners(se::events::EventType::ActorSpawn) &&
        se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        ScopedDepth guard(se::events::EventType::ActorSpawn);
        if (guard.entered) {
            const auto listeners = se::events::SnapshotListeners(se::events::EventType::ActorSpawn);
            std::vector<se::vm::SavedValue> args;
            args.push_back(se::vm::MakeEntityValue(actor, SCRIPTINSTANCE_SERVER));
            args.push_back(se::vm::MakeEntityValue(spawner, SCRIPTINSTANCE_SERVER));
            for (const auto& l : listeners) {
                if (l.inst != SCRIPTINSTANCE_SERVER) continue;
                se::vm::SavedValue ret{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.func_handle, args, ret);
                se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
            }
            se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
        }
    }
    return actor;
}

void __cdecl hk_CL_KeyEvent(int localClientNum, int key, int down, unsigned int time) {
    SE_OnInputKeyEvent(key, down != 0);
    // Never allow scripts to consume console toggle keys ('`' / '~').
    if (key != 0x60 && key != 0x7E &&
        se::events::HasListeners(se::events::EventType::KeyEvent) &&
        se::vm::IsVmActive(SCRIPTINSTANCE_CLIENT)) {
        ScopedDepth guard(se::events::EventType::KeyEvent);
        if (guard.entered) {
            const auto listeners = se::events::SnapshotListeners(se::events::EventType::KeyEvent);
            std::vector<se::vm::SavedValue> args;
            args.push_back(se::vm::MakeIntValue(key));
            args.push_back(se::vm::MakeIntValue(down));
            args.push_back(se::vm::MakeIntValue(localClientNum));
            bool cancelled = false;
            for (const auto& l : listeners) {
                if (l.inst != SCRIPTINSTANCE_CLIENT) continue;
                se::vm::SavedValue ret{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_CLIENT, l.func_handle, args, ret);
                if (IsCancelReturn(ret)) {
                    cancelled = true;
                }
                se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_CLIENT);
            }
            se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_CLIENT);
            if (cancelled) {
                return;
            }
        }
    }
    CL_KeyEvent_o(localClientNum, key, down, time);
}

void __cdecl hk_G_Say(gentity_s* ent, gentity_s* target, int mode, const char* chatText) {
    if (ent && se::events::HasListeners(se::events::EventType::Chat) &&
        se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        ScopedDepth guard(se::events::EventType::Chat);
        if (guard.entered) {
            const auto listeners = se::events::SnapshotListeners(se::events::EventType::Chat);
            std::vector<se::vm::SavedValue> args;
            args.push_back(se::vm::MakeEntityValue(ent, SCRIPTINSTANCE_SERVER));
            args.push_back(se::vm::MakeStringValue(chatText ? chatText : ""));
            args.push_back(se::vm::MakeIntValue(mode));
            bool cancelled = false;
            for (const auto& l : listeners) {
                if (l.inst != SCRIPTINSTANCE_SERVER) continue;
                se::vm::SavedValue ret{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.func_handle, args, ret);
                if (IsCancelReturn(ret)) {
                    cancelled = true;
                }
                se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
            }
            se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
            if (cancelled) {
                return;
            }
        }
    }
    G_Say_o(ent, target, mode, chatText);
}

void __cdecl hk_ClientCommand(int clientNum) {
    if (clientNum >= 0 && clientNum < MAX_GENTITIES) {
        char cmd0[128]{};
        se::vm::SV_Cmd_ArgvBuffer(0, cmd0, static_cast<int>(sizeof(cmd0)));

        // Intercept Co-op Client -> Server reliable bus ("_lmse") before stock handler
        if (_stricmp(cmd0, "_lmse") == 0) {
            char chanBuf[128]{};
            char payloadBuf[896]{};
            se::vm::SV_Cmd_ArgvBuffer(1, chanBuf, static_cast<int>(sizeof(chanBuf)));
            se::vm::SV_Cmd_ArgvBuffer(2, payloadBuf, static_cast<int>(sizeof(payloadBuf)));
            const std::string unescaped = se::events::UnescapeNetPayload(payloadBuf);

            if (SE_CoopHandleServerCmd(clientNum, chanBuf, unescaped.c_str())) {
                return;
            }

            if (se::events::ValidateChannelName(chanBuf)) {
                SE_PluginDispatchNetMessage(0, clientNum, chanBuf, unescaped.c_str());
            }

            if (se::events::ValidateChannelName(chanBuf) &&
                se::events::HasListeners(se::events::EventType::ClientMessage) &&
                se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
                ScopedDepth guard(se::events::EventType::ClientMessage);
                if (guard.entered) {
                    gentity_s* playerEnt = &g_entities[clientNum];
                    const auto listeners = se::events::SnapshotListeners(se::events::EventType::ClientMessage, chanBuf);
                    std::vector<se::vm::SavedValue> args;
                    args.push_back(se::vm::MakeEntityValue(playerEnt, SCRIPTINSTANCE_SERVER));
                    args.push_back(se::vm::MakeStringValue(chanBuf));
                    args.push_back(se::vm::MakeStringValue(unescaped.c_str()));
                    for (const auto& l : listeners) {
                        if (l.inst != SCRIPTINSTANCE_SERVER) continue;
                        se::vm::SavedValue ret{};
                        se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.func_handle, args, ret);
                        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
                    }
                    se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
                }
            }
            return;
        }

        if (cmd0[0] != '\0' &&
            se::events::HasListeners(se::events::EventType::ClientCommand) &&
            se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
            ScopedDepth guard(se::events::EventType::ClientCommand);
            if (guard.entered) {
                gentity_s* playerEnt = &g_entities[clientNum];
                const char* restArgs = se::vm::SV_Cmd_ConcatArgs(1);
                const auto listeners = se::events::SnapshotListeners(se::events::EventType::ClientCommand, cmd0);
                std::vector<se::vm::SavedValue> args;
                args.push_back(se::vm::MakeEntityValue(playerEnt, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeStringValue(cmd0));
                args.push_back(se::vm::MakeStringValue(restArgs ? restArgs : ""));
                bool cancelled = false;
                for (const auto& l : listeners) {
                    if (l.inst != SCRIPTINSTANCE_SERVER) continue;
                    se::vm::SavedValue ret{};
                    se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.func_handle, args, ret);
                    if (IsCancelReturn(ret)) {
                        cancelled = true;
                    }
                    se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
                }
                se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
                if (cancelled) {
                    return;
                }
            }
        }
    }

    ClientCommand_o(clientNum);
}

} // namespace

void SE_NotifyDvarChanged(const char* dvarName, const char* oldValue, const char* newValue) {
    if (!dvarName || !*dvarName || !se::events::HasListeners(se::events::EventType::DvarChanged)) {
        return;
    }
    ScopedDepth guard(se::events::EventType::DvarChanged);
    if (!guard.entered) return;

    const auto listeners = se::events::SnapshotListeners(se::events::EventType::DvarChanged, dvarName);
    for (const auto& l : listeners) {
        const auto inst = static_cast<scriptInstance_t>(l.inst);
        if (!se::vm::IsVmActive(inst)) continue;
        std::vector<se::vm::SavedValue> args;
        args.push_back(se::vm::MakeStringValue(dvarName));
        args.push_back(se::vm::MakeStringValue(newValue ? newValue : ""));
        args.push_back(se::vm::MakeStringValue(oldValue ? oldValue : ""));
        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(inst, l.func_handle, args, ret);
        se::vm::ReleaseSavedValue(ret, inst);
        se::vm::ReleaseSavedValues(args, inst);
    }
}

void SE_NotifyPerkChange(gentity_s* player, const char* perkName, bool granted) {
    if (!player || !perkName || !se::events::HasListeners(se::events::EventType::PerkChange) ||
        !se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        return;
    }
    ScopedDepth guard(se::events::EventType::PerkChange);
    if (!guard.entered) return;

    const auto listeners = se::events::SnapshotListeners(se::events::EventType::PerkChange, perkName);
    std::vector<se::vm::SavedValue> args;
    args.push_back(se::vm::MakeEntityValue(player, SCRIPTINSTANCE_SERVER));
    args.push_back(se::vm::MakeStringValue(perkName));
    args.push_back(se::vm::MakeIntValue(granted ? 1 : 0));
    for (const auto& l : listeners) {
        if (l.inst != SCRIPTINSTANCE_SERVER) continue;
        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.func_handle, args, ret);
        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
    }
    se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
}

void SE_NotifyWeaponFire(gentity_s* attacker, const weaponParms* wp) {
    if (!attacker || !wp || !se::events::HasListeners(se::events::EventType::WeaponFire) ||
        !se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        return;
    }
    ScopedDepth guard(se::events::EventType::WeaponFire);
    if (!guard.entered) return;

    const char* weapName = (wp->weapVariantDef && wp->weapVariantDef->szInternalName)
        ? wp->weapVariantDef->szInternalName : "";
    const auto listeners = se::events::SnapshotListeners(se::events::EventType::WeaponFire, weapName);
    std::vector<se::vm::SavedValue> args;
    args.push_back(se::vm::MakeEntityValue(attacker, SCRIPTINSTANCE_SERVER));
    args.push_back(se::vm::MakeStringValue(weapName));
    args.push_back(se::vm::MakeVectorValue(wp->muzzleTrace));
    args.push_back(se::vm::MakeVectorValue(wp->gunForward));
    for (const auto& l : listeners) {
        if (l.inst != SCRIPTINSTANCE_SERVER) continue;
        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.func_handle, args, ret);
        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
    }
    se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
}

void SE_NotifyMantleEvent(gentity_s* player, bool started, const float* startPos, const float* endPos) {
    const auto evType = started ? se::events::EventType::MantleStart : se::events::EventType::MantleEnd;
    if (!player || !se::events::HasListeners(evType) || !se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        return;
    }
    ScopedDepth guard(evType);
    if (!guard.entered) return;

    const auto listeners = se::events::SnapshotListeners(evType);
    std::vector<se::vm::SavedValue> args;
    args.reserve(3);
    args.push_back(se::vm::MakeEntityValue(player, SCRIPTINSTANCE_SERVER));
    const float zero[3] = {0.0f, 0.0f, 0.0f};
    args.push_back(se::vm::MakeVectorValue(startPos ? startPos : zero));
    args.push_back(se::vm::MakeVectorValue(endPos ? endPos : zero));
    for (const auto& l : listeners) {
        if (l.inst != SCRIPTINSTANCE_SERVER) continue;
        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.func_handle, args, ret);
        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
    }
    se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
}

bool SE_SendNetMessageToClient(int clientNum, const char* channel, const char* payload) {
    if (!channel || !se::events::ValidateChannelName(channel)) return false;
    if (clientNum != -1) {
        int maxClients = 4;
        if (com_maxclients != nullptr && com_maxclients->current.integer >= 1) {
            maxClients = com_maxclients->current.integer;
            if (maxClients > 4) maxClients = 4;
        }
        if (clientNum < 0 || clientNum >= maxClients) {
            return false;
        }
    }
    std::string escaped;
    if (!se::events::EscapeNetPayload(payload ? payload : "", escaped, 440u)) {
        return false;
    }
    char cmdBuf[512]{};
    const int n = std::snprintf(cmdBuf, sizeof(cmdBuf), "_lmse \"%s\" \"%s\"", channel, escaped.c_str());
    if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(cmdBuf)) {
        return false;
    }
    se::vm::SV_GameSendServerCommand(clientNum, 1 /* SV_CMD_RELIABLE */, cmdBuf);
    return true;
}

bool SE_SendNetMessageToServer(const char* channel, const char* payload) {
    if (!channel || !se::events::ValidateChannelName(channel)) return false;
    std::string escaped;
    if (!se::events::EscapeNetPayload(payload ? payload : "", escaped, 440u)) {
        return false;
    }
    char cmdBuf[512]{};
    const int n = std::snprintf(cmdBuf, sizeof(cmdBuf), "_lmse \"%s\" \"%s\"", channel, escaped.c_str());
    if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(cmdBuf)) {
        return false;
    }
    se::vm::CL_AddReliableCommand(0, cmdBuf);
    return true;
}

bool SE_HandleServerCommand(int cmd) {
    if (cmd != '_') return false;
    void* rawArgs = se::vm::Sys_GetValue(4);
    if (!rawArgs) return false;

    const auto* base = reinterpret_cast<const std::uint8_t*>(rawArgs);
    const int nesting = *reinterpret_cast<const int*>(base);
    if (nesting < 0 || nesting >= 8) return false;
    const int argc = *reinterpret_cast<const int*>(base + static_cast<std::size_t>(nesting) * 4u + 0x84u);
    const char* const* argv = *reinterpret_cast<const char* const* const*>(
        base + static_cast<std::size_t>(nesting) * 4u + 0xA4u);
    if (argc < 2 || !argv || !argv[0] || _stricmp(argv[0], "_lmse") != 0) {
        return false;
    }

    const char* channel = argv[1] ? argv[1] : "";
    const std::string payload = (argc >= 3 && argv[2]) ? se::events::UnescapeNetPayload(argv[2]) : std::string{};

    if (SE_CoopHandleClientCmd(channel, payload.c_str())) {
        return true;
    }

    if (se::events::ValidateChannelName(channel)) {
        SE_PluginDispatchNetMessage(1, 0, channel, payload.c_str());
    }

    if (se::events::ValidateChannelName(channel) &&
        se::events::HasListeners(se::events::EventType::ServerMessage) &&
        se::vm::IsVmActive(SCRIPTINSTANCE_CLIENT)) {
        ScopedDepth guard(se::events::EventType::ServerMessage);
        if (guard.entered) {
            const auto listeners = se::events::SnapshotListeners(se::events::EventType::ServerMessage, channel);
            std::vector<se::vm::SavedValue> args;
            args.push_back(se::vm::MakeStringValue(channel));
            args.push_back(se::vm::MakeStringValue(payload.c_str()));
            for (const auto& l : listeners) {
                if (l.inst != SCRIPTINSTANCE_CLIENT) continue;
                se::vm::SavedValue ret{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_CLIENT, l.func_handle, args, ret);
                se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_CLIENT);
            }
            se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_CLIENT);
        }
    }
    return true;
}

void SE_InstallEventHooks() {
    if (g_eventsInstalled) return;
    g_eventsInstalled = true;

    auto& guard = se::GlobalPatchGuard();

    static constexpr std::uint8_t kExpShutdown[8] = {0x51, 0x53, 0x56, 0x8B, 0x74, 0x24, 0x10, 0x56};
    static constexpr std::uint8_t kExpMapRestart[13] = {0x81, 0xEC, 0x80, 0x01, 0x00, 0x00, 0x83, 0x3D, 0x64, 0x70, 0x7F, 0x02, 0x00};
    static constexpr std::uint8_t kExpGDamage[8] = {0x83, 0xEC, 0x10, 0x57, 0x8B, 0x7C, 0x24, 0x18};
    static constexpr std::uint8_t kExpSpawnActor[8] = {0xA1, 0xF8, 0xCF, 0xBF, 0x01, 0x83, 0xEC, 0x10};
    static constexpr std::uint8_t kExpKeyEvent[13] = {0x81, 0xEC, 0x0C, 0x04, 0x00, 0x00, 0x8B, 0x8C, 0x24, 0x10, 0x04, 0x00, 0x00};
    static constexpr std::uint8_t kExpGSay[14] = {0x81, 0xEC, 0xDC, 0x00, 0x00, 0x00, 0x53, 0x8B, 0x9C, 0x24, 0xE4, 0x00, 0x00, 0x00};
    static constexpr std::uint8_t kExpClientCmd[8] = {0x81, 0xEC, 0x44, 0x04, 0x00, 0x00, 0x56, 0x57};
    static constexpr std::uint8_t kExpDvarSet[10] = {0x56, 0x57, 0x8B, 0x7C, 0x24, 0x0C, 0x85, 0xFF, 0x74, 0x1D};

    const bool ok1 = guard.VerifyAndDetour("Scr_ShutdownSystem", 0x00596D40u, kExpShutdown, sizeof(kExpShutdown),
        reinterpret_cast<void*>(&hk_Scr_ShutdownSystem), reinterpret_cast<void**>(&Scr_ShutdownSystem_o));
    const bool ok2 = guard.VerifyAndDetour("SV_MapRestart", 0x00479C00u, kExpMapRestart, sizeof(kExpMapRestart),
        reinterpret_cast<void*>(&hk_SV_MapRestart), reinterpret_cast<void**>(&SV_MapRestart_o));
    const bool ok3 = guard.VerifyAndDetour("G_Damage", 0x005405C0u, kExpGDamage, sizeof(kExpGDamage),
        reinterpret_cast<void*>(&hk_G_Damage), reinterpret_cast<void**>(&G_Damage_o));
    const bool ok4 = guard.VerifyAndDetour("SpawnActor", 0x00526E50u, kExpSpawnActor, sizeof(kExpSpawnActor),
        reinterpret_cast<void*>(&hk_SpawnActor), reinterpret_cast<void**>(&SpawnActor_o));
    const bool ok5 = guard.VerifyAndDetour("CL_KeyEvent", 0x00587500u, kExpKeyEvent, sizeof(kExpKeyEvent),
        reinterpret_cast<void*>(&hk_CL_KeyEvent), reinterpret_cast<void**>(&CL_KeyEvent_o));
    const bool ok6 = guard.VerifyAndDetour("G_Say", 0x0049A790u, kExpGSay, sizeof(kExpGSay),
        reinterpret_cast<void*>(&hk_G_Say), reinterpret_cast<void**>(&G_Say_o));
    const bool ok7 = guard.VerifyAndDetour("ClientCommand", 0x004AF770u, kExpClientCmd, sizeof(kExpClientCmd),
        reinterpret_cast<void*>(&hk_ClientCommand), reinterpret_cast<void**>(&ClientCommand_o));
    const bool ok8 = guard.VerifyAndDetour("Dvar_SetFromStringByNameFromSource", 0x00426820u, kExpDvarSet, sizeof(kExpDvarSet),
        reinterpret_cast<void*>(&hk_Dvar_SetFromStringByNameFromSource), reinterpret_cast<void**>(&Dvar_SetFromStringByNameFromSource_o));

    se::log::Info("events", "hooks installed shutdown=%d restart=%d damage=%d spawn_actor=%d key=%d say=%d client_cmd=%d dvar_set=%d",
        ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0, ok5 ? 1 : 0, ok6 ? 1 : 0, ok7 ? 1 : 0, ok8 ? 1 : 0);
}
