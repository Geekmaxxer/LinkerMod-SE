#include "stdafx.h"
#include "se_gameplay_v3_bridge.hpp"
#include "se_netvars_bridge.hpp"
#include "se_script_vm.hpp"

#include "../se_core/se_gameplay_state.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_pmove_v2.hpp"
#include "../se_core/se_script_registry.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace {

// Verified retail BlackOps.exe (0x00400000) addresses (docs/binary_proofs/wave16_physics_ai.json)
using PM_playerTrace_t = int(__cdecl*)(void* pm, void* results, const float* start,
                                       const float* mins, const float* maxs, const float* end,
                                       int passEntityNum, int contentMask);

const auto kPM_playerTrace = reinterpret_cast<PM_playerTrace_t>(0x00445210u);
constexpr std::uintptr_t kBgGravityDvarPtrAddr = 0x00BCAEFCu;
constexpr std::uint32_t kCmdBtnJump = 0x00200000u;

std::atomic<bool> g_wallrunOwnsCameraRoll{false};
std::atomic<int> g_wallrunNotifyDepth{0};

struct TraceContext {
    void* pm = nullptr;
    int passEntityNum = 0;
    int contentMask = 0;
};

se::pmove_v2::WallTraceResult PmoveWallTraceCallback(void* userData,
                                                     const float start[3],
                                                     const float end[3]) {
    se::pmove_v2::WallTraceResult out{};
    const auto* ctx = static_cast<const TraceContext*>(userData);
    if (!ctx || !ctx->pm || !start || !end) {
        return out;
    }

    const float mins[3] = {-12.0f, -12.0f, -12.0f};
    const float maxs[3] = {12.0f, 12.0f, 12.0f};
    std::uint8_t traceBuf[64]{};
    kPM_playerTrace(ctx->pm, traceBuf, start, mins, maxs, end,
                    ctx->passEntityNum, ctx->contentMask);

    const float frac = *reinterpret_cast<const float*>(traceBuf + 0x10u);
    const bool allSolid = (traceBuf[0x2Au] != 0u);
    const bool startSolid = (traceBuf[0x2Bu] != 0u);
    if (allSolid || startSolid || frac >= 1.0f) {
        return out;
    }

    out.hit = true;
    out.fraction = frac;
    out.normal[0] = *reinterpret_cast<const float*>(traceBuf + 0x00u);
    out.normal[1] = *reinterpret_cast<const float*>(traceBuf + 0x04u);
    out.normal[2] = *reinterpret_cast<const float*>(traceBuf + 0x08u);
    return out;
}

bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

int SafeFloatToInt(float v, int fallback) noexcept {
    if (!std::isfinite(v)) return fallback;
    const double d = static_cast<double>(v);
    if (d >= static_cast<double>((std::numeric_limits<int>::max)())) {
        return (std::numeric_limits<int>::max)();
    }
    if (d <= static_cast<double>((std::numeric_limits<int>::min)())) {
        return (std::numeric_limits<int>::min)();
    }
    return static_cast<int>(d);
}

const char* ReadParamStringSafe(unsigned int idx, scriptInstance_t inst) {
    if (se::vm::GetNumParam(inst) <= idx) return nullptr;
    const int t = se::vm::GetType(idx, inst);
    if (t != se::vm::kVarString && t != se::vm::kVarIString) return nullptr;
    return se::vm::GetString(idx, inst);
}

bool TryReadFiniteFloat(unsigned int idx, scriptInstance_t inst, float& outVal) {
    if (se::vm::GetNumParam(inst) <= idx) return false;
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

int ReadParamInt(unsigned int idx, scriptInstance_t inst, int fallback = 0) {
    if (se::vm::GetNumParam(inst) <= idx) return fallback;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return SafeFloatToInt(se::vm::GetFloat(idx, inst), fallback);
    return fallback;
}

gentity_s* ResolveEntityRef(scr_entref_t entref) {
    if (entref.classnum != 0 || entref.entnum >= MAX_GENTITIES) return nullptr;
    gentity_s* ent = &g_entities[entref.entnum];
    if (reinterpret_cast<const std::uint8_t*>(ent)[0xDDu] == 0u) return nullptr;
    return ent;
}

int ResolveClientNumFromEntref(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client) return -1;
    const int cid = static_cast<int>(static_cast<unsigned char>(ent->client->ps.clientNum));
    if (cid < 0 || cid >= static_cast<int>(se::pmove_v2::kMaxClients)) return -1;
    return cid;
}

template <scriptInstance_t Inst>
int ResolveClientNumFromParam(unsigned int idx) {
    if (se::vm::GetNumParam(Inst) <= idx) return -1;
    const int t = se::vm::GetType(idx, Inst);
    if (t == se::vm::kVarInteger || t == se::vm::kVarFloat) {
        const int cid = ReadParamInt(idx, Inst, -1);
        if (cid >= 0 && cid < static_cast<int>(se::pmove_v2::kMaxClients)) {
            return cid;
        }
        return -1;
    }
    if constexpr (Inst == SCRIPTINSTANCE_SERVER) {
        if (t == se::vm::kVarPointer) {
            const unsigned int objId = se::vm::GetObject(idx, Inst);
            if (se::vm::GetObjectType(Inst, objId) != se::vm::kObjTypeEntity) {
                return -1;
            }
            return ResolveClientNumFromEntref(se::vm::GetEntityRef(idx, Inst));
        }
    }
    return -1;
}

void DispatchWallrunEvent(bool isStart, bool isClient, int clientNum,
                          int wallSide, const float wallNormal[3]) {
    if (!se::pmove_v2::HasWallrunListeners(isStart)) {
        return;
    }
    const scriptInstance_t inst = isClient ? SCRIPTINSTANCE_CLIENT : SCRIPTINSTANCE_SERVER;
    if (!se::vm::IsVmActive(inst)) {
        return;
    }
    if (g_wallrunNotifyDepth.fetch_add(1, std::memory_order_acq_rel) >= 4) {
        g_wallrunNotifyDepth.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }

    const auto listeners = se::pmove_v2::SnapshotWallrunListeners(isStart);
    for (const auto& l : listeners) {
        if (l.inst != static_cast<int>(inst)) continue;

        std::vector<se::vm::SavedValue> args;
        args.reserve(3u);
        if (inst == SCRIPTINSTANCE_SERVER && clientNum >= 0 && clientNum < MAX_GENTITIES) {
            args.push_back(se::vm::MakeEntityValue(&g_entities[clientNum], inst));
        } else {
            args.push_back(se::vm::MakeIntValue(clientNum));
        }
        args.push_back(se::vm::MakeIntValue(wallSide));
        args.push_back(se::vm::MakeVectorValue(wallNormal));

        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(inst, l.funcHandle, args, ret);
        se::vm::ReleaseSavedValue(ret, inst);
        se::vm::ReleaseSavedValues(args, inst);
    }

    g_wallrunNotifyDepth.fetch_sub(1, std::memory_order_acq_rel);
}

// =========================================================================
// GSC & CSC Builtins: Config & Lifecycle
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetMoveV2Config() {
    if (se::vm::GetNumParam(Inst) < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* prop = ReadParamStringSafe(0, Inst);
    float val = 0.0f;
    if (!prop || !prop[0] || !TryReadFiniteFloat(1, Inst, val)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const bool ok = se::pmove_v2::SetConfigProp(prop, val);
    if (ok && Inst == SCRIPTINSTANCE_SERVER) {
        SE_NetVarsNotifyAbilityChanged();
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetMoveV2Config() {
    if (se::vm::GetNumParam(Inst) < 1u) {
        se::vm::AddUndefined(Inst);
        return;
    }
    const char* prop = ReadParamStringSafe(0, Inst);
    if (!prop || !prop[0]) {
        se::vm::AddUndefined(Inst);
        return;
    }
    bool valid = false;
    const float val = se::pmove_v2::GetConfigProp(prop, &valid);
    if (!valid) {
        se::vm::AddUndefined(Inst);
        return;
    }
    se::vm::AddFloat(val, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ResetMoveV2() {
    se::pmove_v2::ResetAll();
    if (Inst == SCRIPTINSTANCE_SERVER) {
        SE_NetVarsNotifyAbilityChanged();
    }
    if (g_wallrunOwnsCameraRoll.exchange(false, std::memory_order_acq_rel)) {
        se::gameplay::SetCameraRoll(0.0f);
    }
    se::vm::AddBool(true, Inst);
}

// =========================================================================
// GSC & CSC Builtins: Grapple, Dash, Impulse (Method + Function forms)
// =========================================================================

template <scriptInstance_t Inst>
bool ExecStartGrappleParams(int clientNum, unsigned int firstParamIdx) {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (clientNum < 0 || argc < firstParamIdx + 2u) return false;
    if (se::vm::GetType(firstParamIdx, Inst) != se::vm::kVarVector) return false;

    float target[3]{};
    se::vm::GetVector(firstParamIdx, target, Inst);
    float speed = 600.0f;
    if (!IsFiniteVec3(target) || !TryReadFiniteFloat(firstParamIdx + 1u, Inst, speed)) {
        return false;
    }
    const int maxTimeMs = (argc >= firstParamIdx + 3u)
        ? ReadParamInt(firstParamIdx + 2u, Inst, 3000)
        : 3000;
    return se::pmove_v2::StartGrapple(clientNum, target, speed, maxTimeMs);
}

template <scriptInstance_t Inst>
bool ExecApplyDashParams(int clientNum, unsigned int firstParamIdx) {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (clientNum < 0 || argc < firstParamIdx + 2u) return false;
    if (se::vm::GetType(firstParamIdx, Inst) != se::vm::kVarVector) return false;

    float dir[3]{};
    se::vm::GetVector(firstParamIdx, dir, Inst);
    float speed = 600.0f;
    if (!IsFiniteVec3(dir) || !TryReadFiniteFloat(firstParamIdx + 1u, Inst, speed)) {
        return false;
    }
    const int durationMs = (argc >= firstParamIdx + 3u)
        ? ReadParamInt(firstParamIdx + 2u, Inst, 200)
        : 200;
    return se::pmove_v2::ApplyDash(clientNum, dir, speed, durationMs);
}

template <scriptInstance_t Inst>
bool ExecApplyImpulseParams(int clientNum, unsigned int firstParamIdx) {
    if (clientNum < 0 || se::vm::GetNumParam(Inst) <= firstParamIdx) return false;
    if (se::vm::GetType(firstParamIdx, Inst) != se::vm::kVarVector) return false;

    float vec[3]{};
    se::vm::GetVector(firstParamIdx, vec, Inst);
    if (!IsFiniteVec3(vec)) return false;
    return se::pmove_v2::ApplyImpulse(clientNum, vec);
}

void __cdecl PlayerCmd_SE_StartGrapple(scr_entref_t entref) {
    const int cid = ResolveClientNumFromEntref(entref);
    se::vm::AddBool(ExecStartGrappleParams<SCRIPTINSTANCE_SERVER>(cid, 0u), SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SE_StopGrapple(scr_entref_t entref) {
    const int cid = ResolveClientNumFromEntref(entref);
    se::vm::AddBool(se::pmove_v2::StopGrapple(cid), SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SE_ApplyDash(scr_entref_t entref) {
    const int cid = ResolveClientNumFromEntref(entref);
    se::vm::AddBool(ExecApplyDashParams<SCRIPTINSTANCE_SERVER>(cid, 0u), SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SE_ApplyImpulse(scr_entref_t entref) {
    const int cid = ResolveClientNumFromEntref(entref);
    se::vm::AddBool(ExecApplyImpulseParams<SCRIPTINSTANCE_SERVER>(cid, 0u), SCRIPTINSTANCE_SERVER);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_StartGrapple() {
    const int cid = ResolveClientNumFromParam<Inst>(0u);
    se::vm::AddBool(ExecStartGrappleParams<Inst>(cid, 1u), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_StopGrapple() {
    const int cid = ResolveClientNumFromParam<Inst>(0u);
    se::vm::AddBool(se::pmove_v2::StopGrapple(cid), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ApplyDash() {
    const int cid = ResolveClientNumFromParam<Inst>(0u);
    se::vm::AddBool(ExecApplyDashParams<Inst>(cid, 1u), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ApplyImpulse() {
    const int cid = ResolveClientNumFromParam<Inst>(0u);
    se::vm::AddBool(ExecApplyImpulseParams<Inst>(cid, 1u), Inst);
}

// =========================================================================
// GSC & CSC Builtins: Physics Zones
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AddPhysicsZone() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 6u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    if (se::vm::GetType(1u, Inst) != se::vm::kVarVector ||
        se::vm::GetType(2u, Inst) != se::vm::kVarVector) {
        se::vm::AddBool(false, Inst);
        return;
    }

    const int id = ReadParamInt(0u, Inst, 0);
    float mins[3]{};
    float maxs[3]{};
    se::vm::GetVector(1u, mins, Inst);
    se::vm::GetVector(2u, maxs, Inst);
    float gravityScale = 1.0f;
    float frictionScale = 1.0f;
    float speedScale = 1.0f;
    if (!IsFiniteVec3(mins) || !IsFiniteVec3(maxs) ||
        !TryReadFiniteFloat(3u, Inst, gravityScale) ||
        !TryReadFiniteFloat(4u, Inst, frictionScale) ||
        !TryReadFiniteFloat(5u, Inst, speedScale)) {
        se::vm::AddBool(false, Inst);
        return;
    }

    float launchVec[3]{0.0f, 0.0f, 0.0f};
    const float* launchPtr = nullptr;
    if (argc >= 7u && se::vm::GetType(6u, Inst) == se::vm::kVarVector) {
        se::vm::GetVector(6u, launchVec, Inst);
        if (!IsFiniteVec3(launchVec)) {
            se::vm::AddBool(false, Inst);
            return;
        }
        launchPtr = launchVec;
    }

    const bool ok = se::pmove_v2::AddPhysicsZone(id, mins, maxs,
                                                 gravityScale, frictionScale, speedScale,
                                                 launchPtr, false);
    if (ok && Inst == SCRIPTINSTANCE_SERVER) {
        SE_NetVarsNotifyAbilityChanged();
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_RemovePhysicsZone() {
    if (se::vm::GetNumParam(Inst) < 1u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int id = ReadParamInt(0u, Inst, 0);
    const bool ok = se::pmove_v2::RemovePhysicsZone(id);
    if (ok && Inst == SCRIPTINSTANCE_SERVER) {
        SE_NetVarsNotifyAbilityChanged();
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearPhysicsZones() {
    se::pmove_v2::ClearPhysicsZones();
    if (Inst == SCRIPTINSTANCE_SERVER) {
        SE_NetVarsNotifyAbilityChanged();
    }
    se::vm::AddBool(true, Inst);
}

// =========================================================================
// GSC & CSC Builtins: Wallrun Listeners & Telemetry
// =========================================================================

template <scriptInstance_t Inst, bool IsStart>
void __cdecl Builtin_SE_OnWallrunEvent() {
    if (se::vm::GetNumParam(Inst) < 1u ||
        se::vm::GetType(0u, Inst) != se::vm::kVarFunction) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const unsigned int fn = se::vm::GetFunc(0u, Inst);
    if (fn == 0u) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::uint32_t handle = se::pmove_v2::AddWallrunListener(IsStart, static_cast<int>(Inst), fn);
    se::vm::AddInt(static_cast<int>(handle), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetPmoveV2Stats() {
    const auto stats = se::pmove_v2::GetStats();
    se::vm::MakeArray(Inst);
    se::vm::AddArrayKeyInt("wallruns", static_cast<int>(stats.wallrun_starts), Inst);
    se::vm::AddArrayKeyInt("grapples", static_cast<int>(stats.grapple_ticks), Inst);
    se::vm::AddArrayKeyInt("dashes", static_cast<int>(stats.dash_ticks), Inst);
    se::vm::AddArrayKeyInt("impulses", static_cast<int>(stats.impulse_applied), Inst);
    se::vm::AddArrayKeyInt("jetpack_ticks", static_cast<int>(stats.jetpack_ticks), Inst);
    se::vm::AddArrayKeyInt("zone_ticks", static_cast<int>(stats.zone_ticks), Inst);
}

} // namespace

// =========================================================================
// Public Bridge Entry Points
// =========================================================================

void SE_PmoveV2OnPmoveSingle(void* pmPtr) {
    // Lock-free atomic fast-path (zero overhead when inactive)
    if (!pmPtr || !se::pmove_v2::IsAnyFeatureActive()) {
        return;
    }

    auto* pmBytes = reinterpret_cast<std::uint8_t*>(pmPtr);
    playerState_s* ps = *reinterpret_cast<playerState_s**>(pmBytes + 0x00u);
    if (!ps || ps->pm_type != 0) {
        return;
    }

    auto* psBytes = reinterpret_cast<std::uint8_t*>(ps);
    const int clientNum = static_cast<int>(static_cast<unsigned char>(ps->clientNum));
    if (clientNum < 0 || clientNum >= static_cast<int>(se::pmove_v2::kMaxClients)) {
        return;
    }

    // Verified IDA proof (wave16_physics_ai.json): pm->handler at pm+0x24C:
    // 0 = CLIENT (CG_TraceCapsule), 1 = SERVER (G_TraceCapsule).
    const bool isClient = (pmBytes[0x24Cu] == 0u);

    const int cmdServerTime = *reinterpret_cast<const int*>(pmBytes + 0x04u);
    const int oldCmdServerTime = *reinterpret_cast<const int*>(pmBytes + 0x38u);
    const int msec = se::pmove_v2::ComputeStepMsec(isClient, clientNum, cmdServerTime, oldCmdServerTime);

    const std::uint32_t cmdButtons0 = *reinterpret_cast<const std::uint32_t*>(pmBytes + 0x08u);
    const std::int8_t fwdMove = *reinterpret_cast<const std::int8_t*>(pmBytes + 0x1Fu);
    const std::int8_t rightMove = *reinterpret_cast<const std::int8_t*>(pmBytes + 0x20u);
    const int tracemask = *reinterpret_cast<const int*>(pmBytes + 0x6Cu);

    float* origin = reinterpret_cast<float*>(psBytes + 0x24u);
    float* vel = reinterpret_cast<float*>(psBytes + 0x30u);
    const float* viewangles = reinterpret_cast<const float*>(psBytes + 0x180u);
    const int rawGravity = *reinterpret_cast<const int*>(psBytes + 0x78u);
    const int rawSpeed = *reinterpret_cast<const int*>(psBytes + 0x80u);
    const int groundEntityNum = *reinterpret_cast<const int*>(psBytes + 0x90u);
    const std::uint32_t pmFlags = *reinterpret_cast<const std::uint32_t*>(psBytes + 0x0Cu);

    float gravity = 800.0f;
    if (rawGravity >= 50 && rawGravity <= 5000) {
        gravity = static_cast<float>(rawGravity);
    } else {
        const dvar_s* gravDvar = *reinterpret_cast<dvar_s* const*>(kBgGravityDvarPtrAddr);
        if (gravDvar && gravDvar->current.value > 0.0f) {
            gravity = gravDvar->current.value;
        }
    }
    const float baseSpeed = (rawSpeed >= 50 && rawSpeed <= 2000) ? static_cast<float>(rawSpeed) : 190.0f;

    TraceContext traceCtx{};
    traceCtx.pm = pmPtr;
    traceCtx.passEntityNum = clientNum;
    traceCtx.contentMask = tracemask;

    se::pmove_v2::PmoveV2Input io{};
    io.origin[0] = origin[0];
    io.origin[1] = origin[1];
    io.origin[2] = origin[2];
    io.velocity[0] = vel[0];
    io.velocity[1] = vel[1];
    io.velocity[2] = vel[2];
    io.viewangles[0] = viewangles[0];
    io.viewangles[1] = viewangles[1];
    io.viewangles[2] = viewangles[2];
    io.msec = msec;
    io.frametime = static_cast<float>(msec) * 0.001f;
    io.serverTimeMs = cmdServerTime;
    io.gravity = gravity;
    io.speed = baseSpeed;
    io.onGround = (groundEntityNum != 1023);
    io.jumpHeld = ((cmdButtons0 & kCmdBtnJump) != 0u);
    io.forwardMove = fwdMove;
    io.rightMove = rightMove;
    io.forwardHeld = (fwdMove > 16);
    io.pmFlags = pmFlags;
    io.traceFn = &PmoveWallTraceCallback;
    io.traceUserData = &traceCtx;

    se::pmove_v2::PmoveV2Events ev{};
    se::pmove_v2::StepPmoveV2(isClient, clientNum, io, ev);

    // Write modified velocity back to playerState_s
    vel[0] = io.velocity[0];
    vel[1] = io.velocity[1];
    vel[2] = io.velocity[2];

    // Drive client camera roll tilt during wallrun cleanly
    if (isClient) {
        if (ev.wallrunning || std::fabs(ev.desiredRollDeg) > 0.001f) {
            se::gameplay::SetCameraRoll(ev.desiredRollDeg);
            g_wallrunOwnsCameraRoll.store(true, std::memory_order_release);
        } else if (g_wallrunOwnsCameraRoll.exchange(false, std::memory_order_acq_rel)) {
            se::gameplay::SetCameraRoll(0.0f);
        }
    }

    // Dispatch script wallrun start/end callbacks
    if (ev.wallrunStarted) {
        DispatchWallrunEvent(true, isClient, clientNum, ev.wallSide, ev.wallNormal);
    }
    if (ev.wallrunEnded) {
        DispatchWallrunEvent(false, isClient, clientNum, ev.wallSide, ev.wallNormal);
    }
}

void SE_RegisterGameplayV3Builtins() {
    using namespace se::script_reg;

    RegisterFeature("pmove_v2");

    auto regBothFunc = [](const char* name, void* srv, void* cli) {
        Register(Domain::ServerFunc, name, srv);
        Register(Domain::ClientFunc, name, cli);
    };

    // Config & reset
    regBothFunc("se_setmovev2config",
                (void*)&Builtin_SE_SetMoveV2Config<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_SetMoveV2Config<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_getmovev2config",
                (void*)&Builtin_SE_GetMoveV2Config<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_GetMoveV2Config<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_resetmovev2",
                (void*)&Builtin_SE_ResetMoveV2<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_ResetMoveV2<SCRIPTINSTANCE_CLIENT>);

    // Grapple, dash, impulse (both entity method and function forms)
    Register(Domain::ServerMethod, "se_startgrapple", (void*)&PlayerCmd_SE_StartGrapple);
    Register(Domain::ServerMethod, "se_stopgrapple",  (void*)&PlayerCmd_SE_StopGrapple);
    Register(Domain::ServerMethod, "se_applydash",    (void*)&PlayerCmd_SE_ApplyDash);
    Register(Domain::ServerMethod, "se_applyimpulse", (void*)&PlayerCmd_SE_ApplyImpulse);

    regBothFunc("se_startgrapple",
                (void*)&Builtin_SE_StartGrapple<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_StartGrapple<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_stopgrapple",
                (void*)&Builtin_SE_StopGrapple<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_StopGrapple<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_applydash",
                (void*)&Builtin_SE_ApplyDash<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_ApplyDash<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_applyimpulse",
                (void*)&Builtin_SE_ApplyImpulse<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_ApplyImpulse<SCRIPTINSTANCE_CLIENT>);

    // Physics volumes
    regBothFunc("se_addphysicszone",
                (void*)&Builtin_SE_AddPhysicsZone<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_AddPhysicsZone<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_removephysicszone",
                (void*)&Builtin_SE_RemovePhysicsZone<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_RemovePhysicsZone<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_clearphysicszones",
                (void*)&Builtin_SE_ClearPhysicsZones<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_ClearPhysicsZones<SCRIPTINSTANCE_CLIENT>);

    // Wallrun listeners & telemetry
    regBothFunc("se_onwallrunstart",
                (void*)&Builtin_SE_OnWallrunEvent<SCRIPTINSTANCE_SERVER, true>,
                (void*)&Builtin_SE_OnWallrunEvent<SCRIPTINSTANCE_CLIENT, true>);
    regBothFunc("se_onwallrunend",
                (void*)&Builtin_SE_OnWallrunEvent<SCRIPTINSTANCE_SERVER, false>,
                (void*)&Builtin_SE_OnWallrunEvent<SCRIPTINSTANCE_CLIENT, false>);
    regBothFunc("se_getpmovev2stats",
                (void*)&Builtin_SE_GetPmoveV2Stats<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_GetPmoveV2Stats<SCRIPTINSTANCE_CLIENT>);
}

void SE_ShutdownGameplayV3(scriptInstance_t inst) {
    se::pmove_v2::ClearWallrunListenersForInstance(static_cast<int>(inst));
    if (g_wallrunOwnsCameraRoll.exchange(false, std::memory_order_acq_rel)) {
        se::gameplay::SetCameraRoll(0.0f);
    }
    if (inst == SCRIPTINSTANCE_SERVER) {
        se::pmove_v2::ResetAll();
        se::log::Info("pmove_v2", "shutdown_cleanup reset_all=1");
    }
}
