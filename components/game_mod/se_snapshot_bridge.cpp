#include "stdafx.h"
#include "se_snapshot_bridge.hpp"
#include "se_script_vm.hpp"

#include "../se_core/se_gameplay_state.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../se_core/se_snapshot.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

// =========================================================================
// Verified Retail BlackOps.exe (0x00400000) Addresses & Signatures
// Source: docs/binary_proofs/wave19_prof_snap.json
// =========================================================================

using SV_CheckPaused_t     = int(__cdecl*)();
using SV_WaitServer_t      = void(__cdecl*)();
using SV_FrameInternal_t   = int(__cdecl*)(int msec);
using SetClientOrigin_t    = void(__cdecl*)(gentity_s* ent, const float* origin);
using SetClientViewAngle_t = void(__cdecl*)(gentity_s* ent, const float* angle);
using G_GetRand_t          = std::uint32_t(__cdecl*)();
using G_srand_t            = std::uint32_t(__cdecl*)(std::uint32_t seed);

constexpr std::uintptr_t kSvCheckPausedAddr       = 0x005BFF70u;
constexpr std::uintptr_t kSvWaitServerAddr        = 0x00640C50u;
constexpr std::uintptr_t kSvFrameInternalAddr     = 0x0087E1A0u;
constexpr std::uintptr_t kSetClientOriginAddr     = 0x00646210u;
constexpr std::uintptr_t kSetClientViewAngleAddr  = 0x00606320u;
constexpr std::uintptr_t kGGetRandAddr            = 0x00401280u;
constexpr std::uintptr_t kGSrandAddr              = 0x005F5130u;

constexpr std::uintptr_t kGClientsBaseAddr        = 0x01C08B40u;
constexpr std::uintptr_t kLevelMaxClientsAddr     = 0x01C04188u;
constexpr std::uintptr_t kGEntitiesBaseAddr       = 0x01A796F8u;

constexpr std::uintptr_t kLevelFramenumAddr       = 0x01C0488Cu;
constexpr std::uintptr_t kLevelTimeAddr           = 0x01C04890u;
constexpr std::uintptr_t kLevelPreviousTimeAddr   = 0x01C04894u;
constexpr std::uintptr_t kLevelFrameTimeAddr      = 0x01C04898u;
constexpr std::uintptr_t kServerBgTimeCurAddr     = 0x01BF140Cu;
constexpr std::uintptr_t kServerBgTimeDupAddr     = 0x01BF1410u;
constexpr std::uintptr_t kServerBgFrameTimeAddr   = 0x01BF1414u;
constexpr std::uintptr_t kSvsTimeAddr             = 0x0286D014u;
constexpr std::uintptr_t kSvTimeResidualAddr      = 0x027F768Cu;
constexpr std::uintptr_t kSvStateAddr             = 0x027F7688u;
constexpr std::uintptr_t kSvMapRestartPendingAddr = 0x027F7064u;
constexpr std::uintptr_t kComErrorEnteredAddr     = 0x024817B0u;
constexpr std::uintptr_t kSvFpsDvarPtrAddr        = 0x02899D88u;
constexpr std::uintptr_t kGHoldrandAddr           = 0x00B775D4u;
constexpr std::uintptr_t kSrvVmFunctionCountAddr  = 0x032C8740u;

const auto kSV_WaitServer      = reinterpret_cast<SV_WaitServer_t>(kSvWaitServerAddr);
const auto kSV_FrameInternal   = reinterpret_cast<SV_FrameInternal_t>(kSvFrameInternalAddr);
const auto kSetClientOrigin    = reinterpret_cast<SetClientOrigin_t>(kSetClientOriginAddr);
const auto kSetClientViewAngle = reinterpret_cast<SetClientViewAngle_t>(kSetClientViewAngleAddr);
const auto kG_GetRand          = reinterpret_cast<G_GetRand_t>(kGGetRandAddr);
const auto kG_srand            = reinterpret_cast<G_srand_t>(kGSrandAddr);

se::PatchGuard g_snapshotPatchGuard;
SV_CheckPaused_t SV_CheckPaused_o = nullptr;

bool g_snapshotHooksInstalled  = false;
bool g_svFrameDetourInstalled  = false;
bool g_waitServerVerified      = false;
bool g_frameInternalVerified   = false;
bool g_poseHelpersVerified     = false;
bool g_rngHelpersVerified      = false;

int GetActiveMaxClients() {
    const int raw = *reinterpret_cast<const int*>(kLevelMaxClientsAddr);
    if (raw >= 1 && raw <= static_cast<int>(LMSE_SNAPSHOT_MAX_CLIENTS)) {
        return raw;
    }
    return static_cast<int>(LMSE_SNAPSHOT_MAX_CLIENTS);
}

int ComputeServerFrameMsec() {
    const dvar_s* svFps = *reinterpret_cast<dvar_s* const*>(kSvFpsDvarPtrAddr);
    if (svFps && svFps->current.integer > 0 && svFps->current.integer <= 1000) {
        const int fm = 1000 / svFps->current.integer;
        return (fm > 0) ? fm : 50;
    }
    return 50;
}

bool IsServerVmIdle() {
    return (*reinterpret_cast<const int*>(kSrvVmFunctionCountAddr)) == 0;
}

void ExecuteSingleServerTickLocked() {
    if (!g_waitServerVerified || !g_frameInternalVerified) {
        return;
    }
    kSV_WaitServer();
    const int frameMsec = ComputeServerFrameMsec();
    *reinterpret_cast<std::int32_t*>(kSvTimeResidualAddr) = 0;
    kSV_FrameInternal(frameMsec);
    kSV_WaitServer();
}

se::snapshot::ClockMemoryPointers GetRetailClockPointers() {
    se::snapshot::ClockMemoryPointers ptrs{};
    ptrs.levelTime         = reinterpret_cast<std::int32_t*>(kLevelTimeAddr);
    ptrs.levelPreviousTime = reinterpret_cast<std::int32_t*>(kLevelPreviousTimeAddr);
    ptrs.levelFrameTime    = reinterpret_cast<std::int32_t*>(kLevelFrameTimeAddr);
    ptrs.levelFramenum     = reinterpret_cast<std::int32_t*>(kLevelFramenumAddr);
    ptrs.bgTimeCur         = reinterpret_cast<std::int32_t*>(kServerBgTimeCurAddr);
    ptrs.bgTimeDup         = reinterpret_cast<std::int32_t*>(kServerBgTimeDupAddr);
    ptrs.bgFrameTime       = reinterpret_cast<std::int32_t*>(kServerBgFrameTimeAddr);
    ptrs.svsTime           = reinterpret_cast<std::int32_t*>(kSvsTimeAddr);
    ptrs.rngSeed           = reinterpret_cast<std::uint32_t*>(kGHoldrandAddr);
    return ptrs;
}

// =========================================================================
// Zero-Overhead SV_CheckPaused Detour (0x005BFF70, called exclusively by SV_Frame)
// =========================================================================

int __cdecl hk_SV_CheckPaused() {
    // Lock-free atomic fast-path skip when inactive (zero overhead on vanilla/legacy mods).
    if (!se::snapshot::IsServerPaused()) {
        return SV_CheckPaused_o ? SV_CheckPaused_o() : 0;
    }

    // Never wedge map_restart, server shutdown, or Com_Error recovery while paused.
    const int restartPending = *reinterpret_cast<const int*>(kSvMapRestartPendingAddr);
    const int svState = *reinterpret_cast<const int*>(kSvStateAddr);
    const int comErrorEntered = *reinterpret_cast<const int*>(kComErrorEnteredAddr);
    if (restartPending != 0 || svState != 2 || comErrorEntered != 0) {
        se::snapshot::SetServerPaused(false);
        se::log::Warn("snapshot",
            "auto-cleared server pause to prevent wedge (restart=%d sv_state=%d com_error=%d)",
            restartPending, svState, comErrorEntered);
        return SV_CheckPaused_o ? SV_CheckPaused_o() : 0;
    }

    if (g_waitServerVerified) {
        kSV_WaitServer();
    }

    if (se::snapshot::ConsumeSingleStep()) {
        ExecuteSingleServerTickLocked();
    }

    return 1;
}

// =========================================================================
// LmseSnapshotApi Implementation (9 C ABI Functions)
// =========================================================================

int LMSE_CALL Api_PauseServerFrame(int paused) {
    if (!g_svFrameDetourInstalled && paused != 0) {
        return 0;
    }
    const bool wantPause = (paused != 0);
    se::snapshot::SetServerPaused(wantPause);
    if (wantPause && g_waitServerVerified && IsServerVmIdle()) {
        kSV_WaitServer();
    }
    return 1;
}

int LMSE_CALL Api_IsServerFramePaused(void) {
    return se::snapshot::IsServerPaused() ? 1 : 0;
}

int LMSE_CALL Api_StepServerFrame(void) {
    if (!se::snapshot::IsServerPaused()) {
        return 0;
    }
    if (!g_waitServerVerified || !g_frameInternalVerified) {
        return 0;
    }

    // If server VM is idle (main thread / plugin hook), step immediately and deterministically.
    if (IsServerVmIdle()) {
        ExecuteSingleServerTickLocked();
        se::snapshot::RecordStepExecuted();
        return 1;
    }

    // If invoked from inside a running GSC script, defer step to the next SV_Frame boundary.
    return se::snapshot::RequestSingleStep() ? 1 : 0;
}

int LMSE_CALL Api_CapturePlayerSnapshot(int clientNum, LmsePlayerSnapshot* out) {
    const int maxClients = GetActiveMaxClients();
    if (!out || clientNum < 0 || clientNum >= maxClients) {
        return 0;
    }

    const auto* entPtr = reinterpret_cast<const std::uint8_t*>(
        kGEntitiesBaseAddr + static_cast<std::size_t>(clientNum) * se::snapshot::offsets::kEntStride);
    if (entPtr[se::snapshot::offsets::kEntInUse] == 0u) {
        return 0;
    }

    const auto* clientFromEnt = *reinterpret_cast<const std::uint8_t* const*>(
        entPtr + se::snapshot::offsets::kEntClientPtr);
    const auto* clientPtr = clientFromEnt
        ? clientFromEnt
        : reinterpret_cast<const std::uint8_t*>(
              kGClientsBaseAddr + static_cast<std::size_t>(clientNum) * se::snapshot::offsets::kClientStride);

    if (!se::snapshot::CapturePlayerFromMemory(
            clientNum,
            clientPtr, se::snapshot::offsets::kClientStride,
            entPtr, se::snapshot::offsets::kEntStride,
            out)) {
        return 0;
    }

    se::snapshot::RecordPlayerCapture();
    return 1;
}

int LMSE_CALL Api_RestorePlayerSnapshot(int clientNum, const LmsePlayerSnapshot* in) {
    const int maxClients = GetActiveMaxClients();
    if (clientNum < 0 || clientNum >= maxClients) {
        return 0;
    }
    if (!se::snapshot::ValidatePlayerSnapshot(in, maxClients)) {
        return 0;
    }

    auto* entPtr = reinterpret_cast<std::uint8_t*>(
        kGEntitiesBaseAddr + static_cast<std::size_t>(clientNum) * se::snapshot::offsets::kEntStride);
    if (entPtr[se::snapshot::offsets::kEntInUse] == 0u) {
        return 0;
    }

    auto* clientFromEnt = *reinterpret_cast<std::uint8_t* const*>(
        entPtr + se::snapshot::offsets::kEntClientPtr);
    auto* clientPtr = clientFromEnt
        ? clientFromEnt
        : reinterpret_cast<std::uint8_t*>(
              kGClientsBaseAddr + static_cast<std::size_t>(clientNum) * se::snapshot::offsets::kClientStride);

    if (!se::snapshot::RestorePlayerToMemory(
            in,
            clientPtr, se::snapshot::offsets::kClientStride,
            entPtr, se::snapshot::offsets::kEntStride,
            !g_poseHelpersVerified)) {
        return 0;
    }

    if (g_poseHelpersVerified) {
        auto* ent = reinterpret_cast<gentity_s*>(entPtr);
        kSetClientOrigin(ent, in->origin);
        kSetClientViewAngle(ent, in->viewangles);
        // SetClientOrigin toggles EF_TELEPORT_BIT; guarantee bit 0x2 is set after pose restore.
        auto* eFlagsPtr = reinterpret_cast<std::int32_t*>(clientPtr + se::snapshot::offsets::kPsEFlags);
        *eFlagsPtr |= se::snapshot::offsets::kEfTeleportBit;
    }

    se::snapshot::RecordPlayerRestore();
    return 1;
}

int LMSE_CALL Api_CaptureActorSnapshot(int entNum, LmseActorSnapshot* out) {
    if (!out || entNum < 0 || entNum >= static_cast<int>(LMSE_SNAPSHOT_MAX_GENTITIES)) {
        return 0;
    }

    const auto* entPtr = reinterpret_cast<const std::uint8_t*>(
        kGEntitiesBaseAddr + static_cast<std::size_t>(entNum) * se::snapshot::offsets::kEntStride);
    if (entPtr[se::snapshot::offsets::kEntInUse] == 0u) {
        return 0;
    }

    const auto* actorPtr = *reinterpret_cast<const std::uint8_t* const*>(
        entPtr + se::snapshot::offsets::kEntActorPtr);
    const auto* sentientPtr = *reinterpret_cast<const std::uint8_t* const*>(
        entPtr + se::snapshot::offsets::kEntSentientPtr);
    if (!sentientPtr && actorPtr) {
        sentientPtr = *reinterpret_cast<const std::uint8_t* const*>(
            actorPtr + se::snapshot::offsets::kActorSentientPtr);
    }

    const bool isFrozen = se::gameplay::IsActorFrozen(entNum);
    if (!se::snapshot::CaptureActorFromMemory(
            entNum,
            entPtr, se::snapshot::offsets::kEntStride,
            actorPtr, actorPtr ? se::snapshot::offsets::kActorMinBufferSize : 0u,
            sentientPtr, sentientPtr ? se::snapshot::offsets::kSentientMinBufferSize : 0u,
            isFrozen,
            out)) {
        return 0;
    }

    se::snapshot::RecordActorCapture();
    return 1;
}

int LMSE_CALL Api_RestoreActorSnapshot(int entNum, const LmseActorSnapshot* in) {
    if (entNum < 0 || entNum >= static_cast<int>(LMSE_SNAPSHOT_MAX_GENTITIES)) {
        return 0;
    }
    if (!se::snapshot::ValidateActorSnapshot(in)) {
        return 0;
    }

    auto* entPtr = reinterpret_cast<std::uint8_t*>(
        kGEntitiesBaseAddr + static_cast<std::size_t>(entNum) * se::snapshot::offsets::kEntStride);
    if (entPtr[se::snapshot::offsets::kEntInUse] == 0u) {
        return 0;
    }

    auto* actorPtr = *reinterpret_cast<std::uint8_t* const*>(
        entPtr + se::snapshot::offsets::kEntActorPtr);

    if (!se::snapshot::RestoreActorToMemory(
            in,
            entPtr, se::snapshot::offsets::kEntStride,
            actorPtr, actorPtr ? se::snapshot::offsets::kActorMinBufferSize : 0u)) {
        return 0;
    }

    se::gameplay::SetActorFrozen(entNum, in->frozen != 0);
    se::snapshot::RecordActorRestore();
    return 1;
}

int LMSE_CALL Api_CaptureClockSnapshot(LmseClockSnapshot* out) {
    if (!out) {
        return 0;
    }
    const auto ptrs = GetRetailClockPointers();
    if (!se::snapshot::CaptureClockFromPointers(ptrs, out)) {
        return 0;
    }
    if (g_rngHelpersVerified) {
        out->rngSeed = kG_GetRand();
    }
    se::snapshot::RecordClockCapture();
    return 1;
}

int LMSE_CALL Api_RestoreClockSnapshot(const LmseClockSnapshot* in) {
    if (!se::snapshot::ValidateClockSnapshot(in)) {
        return 0;
    }
    const auto ptrs = GetRetailClockPointers();
    if (!se::snapshot::RestoreClockToPointers(in, ptrs)) {
        return 0;
    }
    if (g_rngHelpersVerified) {
        kG_srand(in->rngSeed);
    }
    se::snapshot::RecordClockRestore();
    return 1;
}

const LmseSnapshotApi g_snapshotApi = {
    static_cast<uint32_t>(sizeof(LmseSnapshotApi)),
    &Api_PauseServerFrame,
    &Api_IsServerFramePaused,
    &Api_StepServerFrame,
    &Api_CapturePlayerSnapshot,
    &Api_RestorePlayerSnapshot,
    &Api_CaptureActorSnapshot,
    &Api_RestoreActorSnapshot,
    &Api_CaptureClockSnapshot,
    &Api_RestoreClockSnapshot
};

// =========================================================================
// GSC Script Helpers (Live Probe Verification & Mod Integration)
// =========================================================================

void AddArrayKeyVec3(const char* key, const float v[3], scriptInstance_t inst) {
    const unsigned int sl = se::vm::SL_GetString(key, 0u, inst);
    se::vm::AddVector(v, inst);
    se::vm::AddArrayStringIndexed(sl, inst);
    se::vm::SL_RemoveRefToString(inst, sl);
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

bool TryReadIntParam(unsigned int paramIdx, int& outVal) {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) <= paramIdx) {
        return false;
    }
    const int t = se::vm::GetType(paramIdx, SCRIPTINSTANCE_SERVER);
    if (t == se::vm::kVarInteger) {
        outVal = se::vm::GetInt(paramIdx, SCRIPTINSTANCE_SERVER);
        return true;
    }
    if (t == se::vm::kVarFloat) {
        const float f = se::vm::GetFloat(paramIdx, SCRIPTINSTANCE_SERVER);
        if (!std::isfinite(f)) return false;
        outVal = SafeFloatToInt(f, 0);
        return true;
    }
    return false;
}

bool TryReadOptionalIntParam(unsigned int paramIdx, int defaultVal, int& outVal) {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) <= paramIdx ||
        se::vm::GetType(paramIdx, SCRIPTINSTANCE_SERVER) == se::vm::kVarUndefined) {
        outVal = defaultVal;
        return true;
    }
    return TryReadIntParam(paramIdx, outVal);
}

std::string ReadOptionalSlotParam(unsigned int paramIdx) {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) > paramIdx) {
        const int t = se::vm::GetType(paramIdx, SCRIPTINSTANCE_SERVER);
        if (t == se::vm::kVarString || t == se::vm::kVarIString) {
            const char* s = se::vm::GetString(paramIdx, SCRIPTINSTANCE_SERVER);
            if (s && s[0] != '\0') {
                return std::string(s);
            }
        }
    }
    return std::string("default");
}

void __cdecl GScr_SE_PauseServerFrame() {
    int paused = 0;
    if (!TryReadIntParam(0u, paused)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(Api_PauseServerFrame(paused) != 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_IsServerFramePaused() {
    se::vm::AddBool(Api_IsServerFramePaused() != 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_StepServerFrame() {
    se::vm::AddBool(Api_StepServerFrame() != 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_CapturePlayerSnapshot() {
    int clientNum = 0;
    if (!TryReadOptionalIntParam(0u, 0, clientNum)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    const std::string slot = ReadOptionalSlotParam(1u);

    LmsePlayerSnapshot snap{};
    if (!Api_CapturePlayerSnapshot(clientNum, &snap)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::snapshot::StorePlayerSlot(slot, snap);

    const std::string json = se::snapshot::SerializePlayerSnapshotJson(snap);
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("client_num", snap.clientNum, SCRIPTINSTANCE_SERVER);
    AddArrayKeyVec3("origin", snap.origin, SCRIPTINSTANCE_SERVER);
    AddArrayKeyVec3("viewangles", snap.viewangles, SCRIPTINSTANCE_SERVER);
    AddArrayKeyVec3("velocity", snap.velocity, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("pm_flags", snap.pmFlags, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("health", snap.health, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("max_health", snap.maxHealth, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("score", snap.score, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("kills", snap.kills, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("downs", snap.downs, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("revives", snap.revives, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("headshots", snap.headshots, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("perks_mask0", static_cast<int>(snap.perksMask0), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("active_weapon", static_cast<int>(snap.activeWeapon), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("held_weapon_count", static_cast<int>(snap.heldWeaponCount), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyString("json", json.c_str(), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_RestorePlayerSnapshot() {
    int clientNum = 0;
    if (!TryReadOptionalIntParam(0u, 0, clientNum)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const std::string slot = ReadOptionalSlotParam(1u);

    LmsePlayerSnapshot snap{};
    if (!se::snapshot::LoadPlayerSlot(slot, snap)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(Api_RestorePlayerSnapshot(clientNum, &snap) != 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_CaptureActorSnapshot() {
    int entNum = -1;
    if (!TryReadIntParam(0u, entNum)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    const std::string slot = ReadOptionalSlotParam(1u);

    LmseActorSnapshot snap{};
    if (!Api_CaptureActorSnapshot(entNum, &snap)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::snapshot::StoreActorSlot(slot, snap);

    const std::string json = se::snapshot::SerializeActorSnapshotJson(snap);
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("ent_num", snap.entNum, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("inuse", snap.inuse, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("etype", snap.eType, SCRIPTINSTANCE_SERVER);
    AddArrayKeyVec3("origin", snap.origin, SCRIPTINSTANCE_SERVER);
    AddArrayKeyVec3("angles", snap.angles, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("health", snap.health, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("max_health", snap.maxHealth, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("move_mode", snap.moveMode, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("anim_mode", snap.animMode, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("active_state", snap.activeState, SCRIPTINSTANCE_SERVER);
    AddArrayKeyVec3("goal_pos", snap.goalPos, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("has_claimed_node", snap.hasClaimedNode, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("frozen", snap.frozen, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyString("json", json.c_str(), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_RestoreActorSnapshot() {
    int entNum = -1;
    if (!TryReadIntParam(0u, entNum)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const std::string slot = ReadOptionalSlotParam(1u);

    LmseActorSnapshot snap{};
    if (!se::snapshot::LoadActorSlot(slot, snap)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(Api_RestoreActorSnapshot(entNum, &snap) != 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_CaptureClockSnapshot() {
    const std::string slot = ReadOptionalSlotParam(0u);
    LmseClockSnapshot snap{};
    if (!Api_CaptureClockSnapshot(&snap)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::snapshot::StoreClockSlot(slot, snap);

    const std::string json = se::snapshot::SerializeClockSnapshotJson(snap);
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("level_time", snap.levelTime, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("level_previous_time", snap.levelPreviousTime, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("level_framenum", snap.levelFramenum, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("svs_time", snap.svsTime, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("rng_seed", static_cast<int>(snap.rngSeed), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyString("json", json.c_str(), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_RestoreClockSnapshot() {
    const std::string slot = ReadOptionalSlotParam(0u);
    LmseClockSnapshot snap{};
    if (!se::snapshot::LoadClockSlot(slot, snap)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(Api_RestoreClockSnapshot(&snap) != 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_SnapshotTestRoundTrip() {
    int clientNum = 0;
    const bool validClientArg = TryReadOptionalIntParam(0u, 0, clientNum);

    LmsePlayerSnapshot origPlayer{};
    LmseClockSnapshot origClock{};
    const bool capOk = validClientArg &&
                       (Api_CapturePlayerSnapshot(clientNum, &origPlayer) != 0) &&
                       (Api_CaptureClockSnapshot(&origClock) != 0);

    bool bytesParity = false;
    bool playerParity = false;
    bool clockParity = false;
    int jsonLen = 0;

    if (capOk) {
        std::vector<std::uint8_t> playerBytes;
        LmsePlayerSnapshot decodedPlayer{};
        if (se::snapshot::SerializePlayerSnapshotBytes(origPlayer, playerBytes) &&
            se::snapshot::DeserializePlayerSnapshotBytes(playerBytes.data(), playerBytes.size(), &decodedPlayer)) {
            bytesParity = (std::memcmp(&origPlayer, &decodedPlayer, sizeof(LmsePlayerSnapshot)) == 0);
        }

        const std::string pJson = se::snapshot::SerializePlayerSnapshotJson(origPlayer);
        jsonLen = static_cast<int>(pJson.size());

        // Apply temporary mutations to verify restore actually writes back live state.
        LmsePlayerSnapshot mutatedPlayer = origPlayer;
        mutatedPlayer.score += 1337;
        mutatedPlayer.kills += 7;
        mutatedPlayer.perksMask0 ^= 0x3u;
        Api_RestorePlayerSnapshot(clientNum, &mutatedPlayer);

        LmseClockSnapshot mutatedClock = origClock;
        mutatedClock.rngSeed ^= 0xA5A55A5Au;
        Api_RestoreClockSnapshot(&mutatedClock);

        // Restore original snapshots and read back.
        const bool resOk = (Api_RestorePlayerSnapshot(clientNum, &origPlayer) != 0) &&
                           (Api_RestoreClockSnapshot(&origClock) != 0);

        LmsePlayerSnapshot readbackPlayer{};
        LmseClockSnapshot readbackClock{};
        if (resOk &&
            Api_CapturePlayerSnapshot(clientNum, &readbackPlayer) != 0 &&
            Api_CaptureClockSnapshot(&readbackClock) != 0) {
            playerParity = (readbackPlayer.score == origPlayer.score) &&
                           (readbackPlayer.kills == origPlayer.kills) &&
                           (readbackPlayer.perksMask0 == origPlayer.perksMask0) &&
                           (readbackPlayer.health == origPlayer.health) &&
                           (std::fabs(readbackPlayer.origin[0] - origPlayer.origin[0]) < 0.01f) &&
                           (std::fabs(readbackPlayer.origin[1] - origPlayer.origin[1]) < 0.01f) &&
                           (std::fabs(readbackPlayer.origin[2] - origPlayer.origin[2]) < 0.01f);
            clockParity = (readbackClock.levelTime == origClock.levelTime) &&
                          (readbackClock.levelPreviousTime == origClock.levelPreviousTime) &&
                          (readbackClock.levelFramenum == origClock.levelFramenum) &&
                          (readbackClock.svsTime == origClock.svsTime) &&
                          (readbackClock.rngSeed == origClock.rngSeed);
        }
    }

    const bool allOk = capOk && bytesParity && playerParity && clockParity && (jsonLen > 0);
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("ok", allOk ? 1 : 0, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("capture_ok", capOk ? 1 : 0, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("bytes_parity", bytesParity ? 1 : 0, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("player_parity", playerParity ? 1 : 0, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("clock_parity", clockParity ? 1 : 0, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("json_len", jsonLen, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_GetSnapshotStats() {
    const auto t = se::snapshot::GetTelemetry();
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("paused", t.paused ? 1 : 0, SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("pause_transitions", static_cast<int>(t.pauseTransitions), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("unpause_transitions", static_cast<int>(t.unpauseTransitions), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("steps_requested", static_cast<int>(t.stepsRequested), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("steps_executed", static_cast<int>(t.stepsExecuted), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("player_captures", static_cast<int>(t.playerCaptures), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("player_restores", static_cast<int>(t.playerRestores), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("actor_captures", static_cast<int>(t.actorCaptures), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("actor_restores", static_cast<int>(t.actorRestores), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("clock_captures", static_cast<int>(t.clockCaptures), SCRIPTINSTANCE_SERVER);
    se::vm::AddArrayKeyInt("clock_restores", static_cast<int>(t.clockRestores), SCRIPTINSTANCE_SERVER);
}

} // namespace

// =========================================================================
// Public Bridge Entry Points
// =========================================================================

void SE_InstallSnapshotHooks() {
    if (g_snapshotHooksInstalled) return;
    g_snapshotHooksInstalled = true;

    static constexpr std::uint8_t kExpSvCheckPaused[16] = {
        0xA1u, 0x0Cu, 0xFDu, 0x43u, 0x02u, 0x83u, 0x78u, 0x18u,
        0x00u, 0x74u, 0x51u, 0x8Bu, 0x15u, 0x20u, 0x17u, 0x48u
    };
    static constexpr std::uint8_t kExpSvWaitServer[16] = {
        0x83u, 0x3Du, 0x4Cu, 0x9Du, 0x89u, 0x02u, 0x00u, 0x74u,
        0x78u, 0xC7u, 0x05u, 0x4Cu, 0x9Du, 0x89u, 0x02u, 0x00u
    };
    static constexpr std::uint8_t kExpSvFrameInternal[16] = {
        0x8Bu, 0x0Du, 0x88u, 0x9Du, 0x89u, 0x02u, 0xB8u, 0xE8u,
        0x03u, 0x00u, 0x00u, 0x99u, 0xF7u, 0x79u, 0x18u, 0x80u
    };
    static constexpr std::uint8_t kExpSetClientOrigin[16] = {
        0x8Bu, 0x4Cu, 0x24u, 0x08u, 0xD9u, 0x01u, 0x56u, 0x8Bu,
        0x74u, 0x24u, 0x08u, 0x8Bu, 0x86u, 0x3Cu, 0x01u, 0x00u
    };
    static constexpr std::uint8_t kExpSetClientViewAngle[16] = {
        0x83u, 0xECu, 0x0Cu, 0x8Bu, 0x44u, 0x24u, 0x14u, 0xF3u,
        0x0Fu, 0x10u, 0x00u, 0xF3u, 0x0Fu, 0x11u, 0x04u, 0x24u
    };
    static constexpr std::uint8_t kExpGGetRand[6] = {
        0xA1u, 0xD4u, 0x75u, 0xB7u, 0x00u, 0xC3u
    };
    static constexpr std::uint8_t kExpGSrand[10] = {
        0x8Bu, 0x44u, 0x24u, 0x04u, 0xA3u, 0xD4u, 0x75u, 0xB7u, 0x00u, 0xC3u
    };

    g_svFrameDetourInstalled = g_snapshotPatchGuard.VerifyAndDetour(
        "SV_CheckPaused", kSvCheckPausedAddr, kExpSvCheckPaused, sizeof(kExpSvCheckPaused),
        reinterpret_cast<void*>(&hk_SV_CheckPaused), reinterpret_cast<void**>(&SV_CheckPaused_o));

    g_waitServerVerified = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kSvWaitServerAddr), kExpSvWaitServer, sizeof(kExpSvWaitServer));

    g_frameInternalVerified = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kSvFrameInternalAddr), kExpSvFrameInternal, sizeof(kExpSvFrameInternal));

    const bool okOrigin = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kSetClientOriginAddr), kExpSetClientOrigin, sizeof(kExpSetClientOrigin));
    const bool okAngles = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kSetClientViewAngleAddr), kExpSetClientViewAngle, sizeof(kExpSetClientViewAngle));
    g_poseHelpersVerified = okOrigin && okAngles;

    const bool okGetRand = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kGGetRandAddr), kExpGGetRand, sizeof(kExpGGetRand));
    const bool okSrand = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kGSrandAddr), kExpGSrand, sizeof(kExpGSrand));
    g_rngHelpersVerified = okGetRand && okSrand;

    se::log::Info("snapshot",
        "hooks installed sv_frame=%d wait_server=%d frame_internal=%d pose=%d rng=%d",
        g_svFrameDetourInstalled ? 1 : 0,
        g_waitServerVerified ? 1 : 0,
        g_frameInternalVerified ? 1 : 0,
        g_poseHelpersVerified ? 1 : 0,
        g_rngHelpersVerified ? 1 : 0);
}

void SE_UninstallSnapshotHooks() {
    se::snapshot::ResetAll();
    if (!g_snapshotHooksInstalled) return;
    g_snapshotPatchGuard.RevertAll();
    SV_CheckPaused_o = nullptr;
    g_svFrameDetourInstalled = false;
    g_snapshotHooksInstalled = false;
    se::log::Info("snapshot", "hooks uninstalled and snapshot state reset");
}

void SE_RegisterSnapshotBuiltins() {
    using namespace se::script_reg;

    RegisterFeature("world_snapshot");
    RegisterFeature("sv_frame_fence");

    Register(Domain::ServerFunc, "se_pauseserverframe",       (void*)&GScr_SE_PauseServerFrame);
    Register(Domain::ServerFunc, "se_isserverframepaused",    (void*)&GScr_SE_IsServerFramePaused);
    Register(Domain::ServerFunc, "se_stepserverframe",        (void*)&GScr_SE_StepServerFrame);
    Register(Domain::ServerFunc, "se_captureplayersnapshot",  (void*)&GScr_SE_CapturePlayerSnapshot);
    Register(Domain::ServerFunc, "se_restoreplayersnapshot",  (void*)&GScr_SE_RestorePlayerSnapshot);
    Register(Domain::ServerFunc, "se_captureactorsnapshot",   (void*)&GScr_SE_CaptureActorSnapshot);
    Register(Domain::ServerFunc, "se_restoreactorsnapshot",   (void*)&GScr_SE_RestoreActorSnapshot);
    Register(Domain::ServerFunc, "se_captureclocksnapshot",   (void*)&GScr_SE_CaptureClockSnapshot);
    Register(Domain::ServerFunc, "se_restoreclocksnapshot",   (void*)&GScr_SE_RestoreClockSnapshot);
    Register(Domain::ServerFunc, "se_snapshottestroundtrip",  (void*)&GScr_SE_SnapshotTestRoundTrip);
    Register(Domain::ServerFunc, "se_getsnapshotstats",       (void*)&GScr_SE_GetSnapshotStats);
}

void SE_ShutdownSnapshot(scriptInstance_t inst) {
    if (inst == SCRIPTINSTANCE_SERVER) {
        se::snapshot::ResetAll();
        se::log::Info("snapshot", "shutdown_cleanup paused=0 reset_all=1");
    }
}

const LmseSnapshotApi* SE_GetSnapshotApi() {
    return &g_snapshotApi;
}
