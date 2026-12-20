#include "se_gameplay_state.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace se::gameplay {
namespace {

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

float ClampF(float v, float lo, float hi) {
    if (!std::isfinite(v)) return lo;
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

float LerpF(float a, float b, float t) {
    return a + (b - a) * t;
}

bool ApplyMovePropToProfile(MovePhysicsProfile& p, std::string_view prop, float value) {
    if (!std::isfinite(value)) return false;
    const std::string k = ToLowerAscii(prop);
    if (k == "enabled") { p.enabled = (value != 0.0f); return true; }
    if (k == "airaccel" || k == "air_accel") { p.airAccel = ClampF(value, 0.0f, 1000.0f); p.enabled = true; return true; }
    if (k == "airspeedcap" || k == "air_speed_cap") { p.airSpeedCap = ClampF(value, 5.0f, 500.0f); p.enabled = true; return true; }
    if (k == "groundfrictionscale" || k == "friction_scale" || k == "frictionscale") { p.groundFrictionScale = ClampF(value, 0.0f, 10.0f); p.enabled = true; return true; }
    if (k == "stopspeed" || k == "stop_speed") { p.stopSpeed = (value < 0.0f) ? -1.0f : ClampF(value, 0.0f, 1000.0f); p.enabled = true; return true; }
    if (k == "jumpslowdowndisable" || k == "jump_slowdown_disable" || k == "nojumpslowdown") { p.jumpSlowdownDisable = (value != 0.0f); p.enabled = true; return true; }
    if (k == "autobhop" || k == "auto_bhop") { p.autoBhop = (value != 0.0f); p.enabled = true; return true; }
    if (k == "surf" || k == "surfenabled" || k == "surf_enabled") { p.surfEnabled = (value != 0.0f); p.enabled = true; return true; }
    if (k == "crouchslide" || k == "crouchslideenabled" || k == "crouch_slide") { p.crouchSlideEnabled = (value != 0.0f); p.enabled = true; return true; }
    if (k == "slideboostspeed" || k == "slide_boost_speed") { p.slideBoostSpeed = ClampF(value, 50.0f, 1200.0f); p.enabled = true; return true; }
    if (k == "slidefrictionscale" || k == "slide_friction_scale") { p.slideFrictionScale = ClampF(value, 0.0f, 2.0f); p.enabled = true; return true; }
    if (k == "slideminspeed" || k == "slide_min_speed") { p.slideMinSpeed = ClampF(value, 10.0f, 600.0f); p.enabled = true; return true; }
    if (k == "slidedurationms" || k == "slide_duration_ms") { p.slideDurationMs = static_cast<int>(ClampF(value, 100.0f, 5000.0f)); p.enabled = true; return true; }
    if (k == "doublejump" || k == "doublejumpmax" || k == "double_jump" || k == "airjumps") { p.doubleJumpMax = static_cast<int>(ClampF(value, 0.0f, 8.0f)); p.enabled = true; return true; }
    if (k == "doublejumpvelocity" || k == "double_jump_velocity") { p.doubleJumpVelocity = ClampF(value, 50.0f, 1200.0f); p.enabled = true; return true; }
    if (k == "gravityscale" || k == "gravity_scale") { p.gravityScale = ClampF(value, 0.05f, 5.0f); p.enabled = true; return true; }
    if (k == "movespeedscale" || k == "move_speed_scale") { p.moveSpeedScale = ClampF(value, 0.1f, 5.0f); p.enabled = true; return true; }
    if (k == "dynamicmantle" || k == "dynamic_mantle") { p.dynamicMantle = (value != 0.0f); p.enabled = true; return true; }
    if (k == "mantlemaxheight" || k == "mantle_max_height") { p.mantleMaxHeight = ClampF(value, 16.0f, 160.0f); p.enabled = true; return true; }
    if (k == "mantleminheight" || k == "mantle_min_height") { p.mantleMinHeight = ClampF(value, 4.0f, 64.0f); p.enabled = true; return true; }
    if (k == "mantlerange" || k == "mantle_range") { p.mantleRange = ClampF(value, 16.0f, 120.0f); p.enabled = true; return true; }
    if (k == "mantlespeed" || k == "mantle_speed") { p.mantleSpeed = ClampF(value, 60.0f, 1000.0f); p.enabled = true; return true; }
    return false;
}

float ReadMovePropFromProfile(const MovePhysicsProfile& p, std::string_view prop, bool* outValid) {
    const std::string k = ToLowerAscii(prop);
    if (outValid) *outValid = true;
    if (k == "enabled") return p.enabled ? 1.0f : 0.0f;
    if (k == "airaccel" || k == "air_accel") return p.airAccel;
    if (k == "airspeedcap" || k == "air_speed_cap") return p.airSpeedCap;
    if (k == "groundfrictionscale" || k == "friction_scale" || k == "frictionscale") return p.groundFrictionScale;
    if (k == "stopspeed" || k == "stop_speed") return p.stopSpeed;
    if (k == "jumpslowdowndisable" || k == "jump_slowdown_disable" || k == "nojumpslowdown") return p.jumpSlowdownDisable ? 1.0f : 0.0f;
    if (k == "autobhop" || k == "auto_bhop") return p.autoBhop ? 1.0f : 0.0f;
    if (k == "surf" || k == "surfenabled" || k == "surf_enabled") return p.surfEnabled ? 1.0f : 0.0f;
    if (k == "crouchslide" || k == "crouchslideenabled" || k == "crouch_slide") return p.crouchSlideEnabled ? 1.0f : 0.0f;
    if (k == "slideboostspeed" || k == "slide_boost_speed") return p.slideBoostSpeed;
    if (k == "slidefrictionscale" || k == "slide_friction_scale") return p.slideFrictionScale;
    if (k == "slideminspeed" || k == "slide_min_speed") return p.slideMinSpeed;
    if (k == "slidedurationms" || k == "slide_duration_ms") return static_cast<float>(p.slideDurationMs);
    if (k == "doublejump" || k == "doublejumpmax" || k == "double_jump" || k == "airjumps") return static_cast<float>(p.doubleJumpMax);
    if (k == "doublejumpvelocity" || k == "double_jump_velocity") return p.doubleJumpVelocity;
    if (k == "gravityscale" || k == "gravity_scale") return p.gravityScale;
    if (k == "movespeedscale" || k == "move_speed_scale") return p.moveSpeedScale;
    if (k == "dynamicmantle" || k == "dynamic_mantle") return p.dynamicMantle ? 1.0f : 0.0f;
    if (k == "mantlemaxheight" || k == "mantle_max_height") return p.mantleMaxHeight;
    if (k == "mantleminheight" || k == "mantle_min_height") return p.mantleMinHeight;
    if (k == "mantlerange" || k == "mantle_range") return p.mantleRange;
    if (k == "mantlespeed" || k == "mantle_speed") return p.mantleSpeed;
    if (outValid) *outValid = false;
    return 0.0f;
}

std::uint64_t MakeClientWeaponKey(int clientNum, std::uint32_t weaponIndex) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(clientNum)) << 32) |
           static_cast<std::uint64_t>(weaponIndex);
}

struct SprayTracker {
    float shotIndex = 0.0f;
    std::uint64_t lastShotMs = 0u;
};

struct CameraLerpState {
    bool active = false;
    std::array<float, 3> startOffset{0.0f, 0.0f, 0.0f};
    std::array<float, 3> targetOffset{0.0f, 0.0f, 0.0f};
    std::array<float, 3> startAngles{0.0f, 0.0f, 0.0f};
    std::array<float, 3> targetAngles{0.0f, 0.0f, 0.0f};
    float startFov = 0.0f;
    float targetFov = 0.0f;
    std::uint64_t startMs = 0u;
    std::uint32_t durationMs = 0u;
    EasingMode easing = EasingMode::Linear;
};

struct ViewmodelLerpState {
    bool active = false;
    std::array<float, 3> startOffset{0.0f, 0.0f, 0.0f};
    std::array<float, 3> targetOffset{0.0f, 0.0f, 0.0f};
    std::array<float, 3> startAngles{0.0f, 0.0f, 0.0f};
    std::array<float, 3> targetAngles{0.0f, 0.0f, 0.0f};
    float startFov = 0.0f;
    float targetFov = 0.0f;
    std::uint64_t startMs = 0u;
    std::uint32_t durationMs = 0u;
    EasingMode easing = EasingMode::Linear;
};

struct GameplayState {
    // Fast-path atomics (zero mutex contention when inactive!)
    std::atomic<bool> moveActive{false};
    std::atomic<bool> sprayActive{false};
    std::atomic<bool> ballisticsActive{false};
    std::atomic<bool> playerWeapModsActive{false};
    std::atomic<bool> weaponCamosActive{false};
    std::atomic<bool> cameraActive{false};
    std::atomic<bool> viewmodelActive{false};
    std::atomic<bool> customPerksActive{false};
    std::atomic<std::uint32_t> frozenActorCount{0u};
    std::array<std::atomic<bool>, kMaxActors> frozenActors{};

    std::mutex mutex;

    // 1. Movement
    MovePhysicsProfile globalMove{};
    std::array<bool, kMaxClients> hasPlayerMove{};
    std::array<MovePhysicsProfile, kMaxClients> playerMove{};
    std::array<PlayerMoveRuntime, kMaxClients> serverRuntime{};
    std::array<PlayerMoveRuntime, kMaxClients> clientRuntime{};

    // 2. Spray & Ballistics
    std::unordered_map<std::uint32_t, SprayPattern> sprayPatterns;
    std::unordered_map<std::uint64_t, SprayTracker> sprayTrackers;
    std::unordered_map<std::uint32_t, WeaponBallisticsMod> ballistics;

    // 3. Per-Player Weapon Mods & Camos
    std::unordered_map<std::uint64_t, PerPlayerWeaponMod> playerWeapMods;

    // 4. Camera & Viewmodel Rig
    CameraSample camera{};
    CameraLerpState cameraLerp{};
    ViewmodelSample viewmodel{};
    ViewmodelLerpState viewmodelLerp{};

    // 5. Custom Perks
    std::unordered_map<std::string, PerkModifiers> customPerks;
    std::array<std::unordered_set<std::string>, kMaxClients> playerCustomPerks;

    // 6. Live Engine Telemetry
    std::atomic<std::uint32_t> pmoveActiveTicks{0u};
    std::atomic<std::uint32_t> doubleJumpTriggers{0u};
    std::atomic<std::uint32_t> crouchSlideTriggers{0u};
    std::atomic<std::uint32_t> airAccelTicks{0u};
    std::atomic<std::uint32_t> mantleStarts{0u};
    std::atomic<std::uint32_t> mantleEnds{0u};
    std::atomic<std::uint32_t> recoilSprayShots{0u};
    std::atomic<std::uint32_t> recoilScaledShots{0u};
    std::atomic<float> lastRecoilPitch{0.0f};
    std::atomic<float> lastRecoilYaw{0.0f};
    std::atomic<std::uint32_t> spreadScaledCalls{0u};
    std::atomic<float> lastSpreadMin{0.0f};
    std::atomic<float> lastSpreadMax{0.0f};
    std::atomic<std::uint32_t> bulletScaledShots{0u};
    std::atomic<float> lastBulletDamageScale{1.0f};
    std::atomic<std::uint32_t> calcViewOverrideFrames{0u};

    void RefreshMoveFlagLocked() {
        bool any = globalMove.enabled;
        for (std::size_t i = 0; i < kMaxClients && !any; ++i) {
            if (hasPlayerMove[i] && playerMove[i].enabled) any = true;
        }
        moveActive.store(any, std::memory_order_release);
    }

    void RefreshPlayerWeapFlagsLocked() {
        bool anyMod = false;
        bool anyCamo = false;
        for (const auto& kv : playerWeapMods) {
            if (kv.second.active) anyMod = true;
            if (!kv.second.camoRelPath.empty()) anyCamo = true;
        }
        playerWeapModsActive.store(anyMod, std::memory_order_release);
        weaponCamosActive.store(anyCamo, std::memory_order_release);
    }

    void RefreshCameraFlagLocked() {
        const bool nonZero =
            cameraLerp.active ||
            camera.offset[0] != 0.0f || camera.offset[1] != 0.0f || camera.offset[2] != 0.0f ||
            camera.anglesOffset[0] != 0.0f || camera.anglesOffset[1] != 0.0f || camera.anglesOffset[2] != 0.0f ||
            camera.fov > 0.0f;
        camera.active = nonZero;
        cameraActive.store(nonZero, std::memory_order_release);
    }

    void RefreshViewmodelFlagLocked() {
        const bool nonZero =
            viewmodelLerp.active ||
            viewmodel.offset[0] != 0.0f || viewmodel.offset[1] != 0.0f || viewmodel.offset[2] != 0.0f ||
            viewmodel.angles[0] != 0.0f || viewmodel.angles[1] != 0.0f || viewmodel.angles[2] != 0.0f ||
            viewmodel.fov > 0.0f ||
            viewmodel.bobScale != 1.0f ||
            !viewmodel.hiddenParts.empty() ||
            !viewmodel.attachments.empty();
        viewmodel.active = nonZero;
        viewmodelActive.store(nonZero, std::memory_order_release);
    }

    void RefreshCustomPerksFlagLocked() {
        bool any = false;
        for (const auto& s : playerCustomPerks) {
            if (!s.empty()) { any = true; break; }
        }
        customPerksActive.store(any, std::memory_order_release);
    }
};

GameplayState& State() {
    static GameplayState s;
    return s;
}

} // namespace

// =========================================================================
// 1. Movement Physics & Dynamic Ledge-Mantling
// =========================================================================

bool SetGlobalMoveProp(std::string_view prop, float value) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (!ApplyMovePropToProfile(st.globalMove, prop, value)) return false;
    st.RefreshMoveFlagLocked();
    return true;
}

bool SetGlobalMoveGravityVec(float x, float y, float z) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.globalMove.hasGravityVec = true;
    st.globalMove.gravityVec = {ClampF(x, -4000.0f, 4000.0f),
                                ClampF(y, -4000.0f, 4000.0f),
                                ClampF(z, -4000.0f, 4000.0f)};
    st.globalMove.enabled = true;
    st.RefreshMoveFlagLocked();
    return true;
}

float GetGlobalMoveProp(std::string_view prop, bool* outValid) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    return ReadMovePropFromProfile(st.globalMove, prop, outValid);
}

bool SetPlayerMoveProp(int clientNum, std::string_view prop, float value) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const std::size_t idx = static_cast<std::size_t>(clientNum);
    if (!st.hasPlayerMove[idx]) {
        st.playerMove[idx] = st.globalMove;
        st.hasPlayerMove[idx] = true;
    }
    if (!ApplyMovePropToProfile(st.playerMove[idx], prop, value)) return false;
    st.RefreshMoveFlagLocked();
    return true;
}

bool SetPlayerMoveGravityVec(int clientNum, float x, float y, float z) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return false;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const std::size_t idx = static_cast<std::size_t>(clientNum);
    if (!st.hasPlayerMove[idx]) {
        st.playerMove[idx] = st.globalMove;
        st.hasPlayerMove[idx] = true;
    }
    st.playerMove[idx].hasGravityVec = true;
    st.playerMove[idx].gravityVec = {ClampF(x, -4000.0f, 4000.0f),
                                     ClampF(y, -4000.0f, 4000.0f),
                                     ClampF(z, -4000.0f, 4000.0f)};
    st.playerMove[idx].enabled = true;
    st.RefreshMoveFlagLocked();
    return true;
}

void ClearPlayerMoveProps(int clientNum) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const std::size_t idx = static_cast<std::size_t>(clientNum);
    st.hasPlayerMove[idx] = false;
    st.playerMove[idx] = MovePhysicsProfile{};
    st.serverRuntime[idx] = PlayerMoveRuntime{};
    st.clientRuntime[idx] = PlayerMoveRuntime{};
    st.RefreshMoveFlagLocked();
}

void ResetMovePhysics() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.globalMove = MovePhysicsProfile{};
    st.hasPlayerMove.fill(false);
    st.playerMove.fill(MovePhysicsProfile{});
    st.serverRuntime.fill(PlayerMoveRuntime{});
    st.clientRuntime.fill(PlayerMoveRuntime{});
    st.moveActive.store(false, std::memory_order_release);
}

bool HasActiveMoveMods() {
    return State().moveActive.load(std::memory_order_acquire);
}

MovePhysicsProfile GetEffectiveMoveProfile(int clientNum) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (clientNum >= 0 && static_cast<std::size_t>(clientNum) < kMaxClients) {
        const std::size_t idx = static_cast<std::size_t>(clientNum);
        if (st.hasPlayerMove[idx]) return st.playerMove[idx];
    }
    return st.globalMove;
}

PlayerMoveRuntime GetPlayerMoveRuntime(int clientNum, bool isClientPrediction) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return {};
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const std::size_t idx = static_cast<std::size_t>(clientNum);
    return isClientPrediction ? st.clientRuntime[idx] : st.serverRuntime[idx];
}

void SetPlayerMoveRuntime(int clientNum, bool isClientPrediction, const PlayerMoveRuntime& rt) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const std::size_t idx = static_cast<std::size_t>(clientNum);
    if (isClientPrediction) {
        st.clientRuntime[idx] = rt;
    } else {
        st.serverRuntime[idx] = rt;
    }
}

void ApplySourceAirAccelerate(float velocity[3], const float wishDir[3], float wishSpeed,
                              float airSpeedCap, float airAccel, float frametime) {
    if (!velocity || !wishDir || airAccel <= 0.0f || frametime <= 0.0f) return;
    const float wishspd = (wishSpeed > airSpeedCap) ? airSpeedCap : wishSpeed;
    if (wishspd <= 0.0f) return;
    const float currentSpeed = velocity[0] * wishDir[0] + velocity[1] * wishDir[1] + velocity[2] * wishDir[2];
    const float addSpeed = wishspd - currentSpeed;
    if (addSpeed <= 0.0f) return;
    float accelSpeed = airAccel * wishSpeed * frametime;
    if (accelSpeed > addSpeed) accelSpeed = addSpeed;
    velocity[0] += accelSpeed * wishDir[0];
    velocity[1] += accelSpeed * wishDir[1];
    velocity[2] += accelSpeed * wishDir[2];
}

bool TryTriggerDoubleJump(PlayerMoveRuntime& rt, const MovePhysicsProfile& prof,
                          bool onGround, bool jumpHeld, float velocity[3]) {
    if (onGround) {
        rt.airJumpsUsed = 0;
        rt.prevJumpHeld = jumpHeld;
        return false;
    }
    const bool freshPress = jumpHeld && !rt.prevJumpHeld;
    rt.prevJumpHeld = jumpHeld;
    if (!freshPress || prof.doubleJumpMax <= 0 || rt.airJumpsUsed >= prof.doubleJumpMax) {
        return false;
    }
    ++rt.airJumpsUsed;
    if (velocity) {
        velocity[2] = prof.doubleJumpVelocity;
    }
    return true;
}

bool UpdateCrouchSlide(PlayerMoveRuntime& rt, const MovePhysicsProfile& prof,
                       int serverTimeMs, bool onGround, bool crouchHeld,
                       const float forwardXY[2], float velocity[3]) {
    if (!prof.crouchSlideEnabled || !velocity) {
        rt.sliding = false;
        rt.prevCrouchHeld = crouchHeld;
        return false;
    }
    const bool freshCrouch = crouchHeld && !rt.prevCrouchHeld;
    rt.prevCrouchHeld = crouchHeld;

    const float horizSpeed = std::sqrt(velocity[0] * velocity[0] + velocity[1] * velocity[1]);
    if (rt.sliding) {
        if (!onGround || !crouchHeld || serverTimeMs >= rt.slideEndTimeMs || horizSpeed < prof.slideMinSpeed) {
            rt.sliding = false;
            return false;
        }
        return true;
    }

    if (onGround && freshCrouch && horizSpeed >= prof.slideMinSpeed) {
        rt.sliding = true;
        rt.slideEndTimeMs = serverTimeMs + prof.slideDurationMs;
        float dirX = velocity[0];
        float dirY = velocity[1];
        if (horizSpeed > 1.0f) {
            dirX /= horizSpeed;
            dirY /= horizSpeed;
        } else if (forwardXY) {
            dirX = forwardXY[0];
            dirY = forwardXY[1];
        }
        const float targetSpeed = (prof.slideBoostSpeed > horizSpeed) ? prof.slideBoostSpeed : horizSpeed;
        velocity[0] = dirX * targetSpeed;
        velocity[1] = dirY * targetSpeed;
        return true;
    }
    return false;
}

bool StepDynamicMantleLerp(PlayerMoveRuntime& rt, int serverTimeMs,
                           float outOrigin[3], float outVelocity[3], bool& outFinished) {
    outFinished = false;
    if (!rt.mantling || !outOrigin) return false;

    const int dur = (rt.mantleDurationMs > 1) ? rt.mantleDurationMs : 1;
    const float rawT = static_cast<float>(serverTimeMs - rt.mantleStartTimeMs) / static_cast<float>(dur);
    const float t = ClampF(rawT, 0.0f, 1.0f);
    const float e = EvalEasing(EasingMode::SmoothStep, t);

    // Quadratic Bezier through mantleApex so vertical climb clears the ledge before moving forward
    const float u = 1.0f - e;
    for (int i = 0; i < 3; ++i) {
        outOrigin[i] = u * u * rt.mantleStart[i] + 2.0f * u * e * rt.mantleApex[i] + e * e * rt.mantleEnd[i];
    }
    if (outVelocity) {
        outVelocity[0] = 0.0f;
        outVelocity[1] = 0.0f;
        outVelocity[2] = 0.0f;
    }

    if (t >= 1.0f) {
        rt.mantling = false;
        outFinished = true;
    }
    return true;
}

// =========================================================================
// 2. Deterministic Recoil Spray Patterns & Ballistics
// =========================================================================

bool SetWeaponSprayPattern(std::uint32_t weaponIndex,
                           const std::vector<std::pair<float, float>>& offsets,
                           float recoveryRate,
                           bool loopLast) {
    if (weaponIndex == 0u || offsets.empty() || offsets.size() > kMaxSprayOffsets) return false;
    if (!std::isfinite(recoveryRate) || recoveryRate < 0.0f) return false;
    for (const auto& pt : offsets) {
        if (!std::isfinite(pt.first) || !std::isfinite(pt.second)) return false;
    }
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    SprayPattern pat{};
    pat.offsets = offsets;
    pat.recoveryRate = ClampF(recoveryRate, 0.0f, 200.0f);
    pat.loopLast = loopLast;
    st.sprayPatterns[weaponIndex] = std::move(pat);
    st.sprayActive.store(true, std::memory_order_release);
    return true;
}

void ClearWeaponSprayPattern(std::uint32_t weaponIndex) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.sprayPatterns.erase(weaponIndex);
    st.sprayActive.store(!st.sprayPatterns.empty(), std::memory_order_release);
}

bool HasWeaponSprayPattern(std::uint32_t weaponIndex) {
    if (!HasAnySprayPatterns()) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    return st.sprayPatterns.find(weaponIndex) != st.sprayPatterns.end();
}

bool HasAnySprayPatterns() {
    return State().sprayActive.load(std::memory_order_acquire);
}

bool SampleSprayOffset(int clientNum, std::uint32_t weaponIndex, std::uint64_t nowMs,
                       float& outPitch, float& outYaw, bool isClient) {
    if (!HasAnySprayPatterns()) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto it = st.sprayPatterns.find(weaponIndex);
    if (it == st.sprayPatterns.end() || it->second.offsets.empty()) return false;
    const auto& pat = it->second;

    const int domainClient = (clientNum & 0xFFFF) | (isClient ? 0x10000 : 0);
    const std::uint64_t key = MakeClientWeaponKey(domainClient, weaponIndex);
    auto& tracker = st.sprayTrackers[key];
    if (tracker.lastShotMs > 0u && nowMs >= tracker.lastShotMs && pat.recoveryRate > 0.0f) {
        const float elapsedSec = static_cast<float>(nowMs - tracker.lastShotMs) * 0.001f;
        tracker.shotIndex -= elapsedSec * pat.recoveryRate;
        if (tracker.shotIndex < 0.0f) tracker.shotIndex = 0.0f;
    }

    std::size_t idx = static_cast<std::size_t>(tracker.shotIndex);
    if (idx >= pat.offsets.size()) {
        idx = pat.loopLast ? (idx % pat.offsets.size()) : (pat.offsets.size() - 1u);
    }
    outPitch = pat.offsets[idx].first;
    outYaw = pat.offsets[idx].second;

    tracker.shotIndex = static_cast<float>(idx) + 1.0f;
    tracker.lastShotMs = nowMs;
    return true;
}

bool SetWeaponBallisticsProp(std::uint32_t weaponIndex, std::string_view prop, float value) {
    if (weaponIndex == 0u || !std::isfinite(value)) return false;
    const std::string k = ToLowerAscii(prop);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& mod = st.ballistics[weaponIndex];
    bool ok = true;
    if (k == "damagescale" || k == "damage_scale") mod.damageScale = ClampF(value, 0.0f, 100.0f);
    else if (k == "spreadscale" || k == "spread_scale") mod.spreadScale = ClampF(value, 0.0f, 20.0f);
    else if (k == "hipspreadscale" || k == "hip_spread_scale") mod.hipSpreadScale = ClampF(value, 0.0f, 20.0f);
    else if (k == "adsspreadscale" || k == "ads_spread_scale") mod.adsSpreadScale = ClampF(value, 0.0f, 20.0f);
    else if (k == "recoilscale" || k == "recoil_scale") mod.recoilScale = ClampF(value, 0.0f, 20.0f);
    else if (k == "rangescale" || k == "range_scale") mod.rangeScale = ClampF(value, 0.05f, 20.0f);
    else if (k == "penetration" || k == "penetrationoverride" || k == "penetratetype") mod.penetrationOverride = static_cast<int>(ClampF(value, -1.0f, 3.0f));
    else if (k == "ricochet" || k == "ricochetcount" || k == "ricochet_count") mod.ricochetCount = static_cast<int>(ClampF(value, 0.0f, 4.0f));
    else if (k == "explosive" || k == "explosiveoverride") mod.explosiveOverride = static_cast<int>(ClampF(value, -1.0f, 1.0f));
    else if (k == "pellets" || k == "pelletcount" || k == "shotcount") mod.pelletCountOverride = static_cast<int>(ClampF(value, -1.0f, 32.0f));
    else ok = false;

    if (!ok) return false;
    mod.active = true;
    st.ballisticsActive.store(true, std::memory_order_release);
    return true;
}

float GetWeaponBallisticsProp(std::uint32_t weaponIndex, std::string_view prop, bool* outValid) {
    const std::string k = ToLowerAscii(prop);
    const WeaponBallisticsMod mod = GetWeaponBallistics(weaponIndex);
    if (outValid) *outValid = true;
    if (k == "damagescale" || k == "damage_scale") return mod.damageScale;
    if (k == "spreadscale" || k == "spread_scale") return mod.spreadScale;
    if (k == "hipspreadscale" || k == "hip_spread_scale") return mod.hipSpreadScale;
    if (k == "adsspreadscale" || k == "ads_spread_scale") return mod.adsSpreadScale;
    if (k == "recoilscale" || k == "recoil_scale") return mod.recoilScale;
    if (k == "rangescale" || k == "range_scale") return mod.rangeScale;
    if (k == "penetration" || k == "penetrationoverride" || k == "penetratetype") return static_cast<float>(mod.penetrationOverride);
    if (k == "ricochet" || k == "ricochetcount" || k == "ricochet_count") return static_cast<float>(mod.ricochetCount);
    if (k == "explosive" || k == "explosiveoverride") return static_cast<float>(mod.explosiveOverride);
    if (k == "pellets" || k == "pelletcount" || k == "shotcount") return static_cast<float>(mod.pelletCountOverride);
    if (outValid) *outValid = false;
    return 0.0f;
}

void ClearWeaponBallistics(std::uint32_t weaponIndex) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.ballistics.erase(weaponIndex);
    st.ballisticsActive.store(!st.ballistics.empty(), std::memory_order_release);
}

bool HasAnyBallisticsMods() {
    return State().ballisticsActive.load(std::memory_order_acquire);
}

WeaponBallisticsMod GetWeaponBallistics(std::uint32_t weaponIndex) {
    if (!HasAnyBallisticsMods()) return {};
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto it = st.ballistics.find(weaponIndex);
    return (it != st.ballistics.end()) ? it->second : WeaponBallisticsMod{};
}

// =========================================================================
// 3. Co-op-Safe Per-Player Weapon Stat & Camo Overrides
// =========================================================================

bool SetPlayerWeaponModProp(int clientNum, std::uint32_t weaponIndex, std::string_view prop, float value) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return false;
    if (weaponIndex == 0u || !std::isfinite(value)) return false;
    const std::string k = ToLowerAscii(prop);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& mod = st.playerWeapMods[MakeClientWeaponKey(clientNum, weaponIndex)];
    bool ok = true;
    if (k == "damagescale" || k == "damage_scale" || k == "damage") mod.damageScale = ClampF(value, 0.0f, 100.0f);
    else if (k == "fireratescale" || k == "fire_rate_scale" || k == "rofscale") mod.fireRateScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "reloadscale" || k == "reload_scale") mod.reloadScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "adsscale" || k == "ads_scale") mod.adsScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "switchscale" || k == "switch_scale" || k == "raisescale") mod.switchScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "sprintrecoveryscale" || k == "sprint_recovery_scale" || k == "sprintoutscale") mod.sprintRecoveryScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "meleescale" || k == "melee_scale") mod.meleeScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "offhandscale" || k == "offhand_scale") mod.offhandScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "maxammoscale" || k == "max_ammo_scale") mod.maxAmmoScale = ClampF(value, 0.1f, 20.0f);
    else if (k == "clipsizescale" || k == "clip_size_scale") mod.clipSizeScale = ClampF(value, 0.1f, 20.0f);
    else if (k == "spreadscale" || k == "spread_scale") mod.spreadScale = ClampF(value, 0.0f, 20.0f);
    else if (k == "recoilscale" || k == "recoil_scale") mod.recoilScale = ClampF(value, 0.0f, 20.0f);
    else if (k == "movespeedscale" || k == "move_speed_scale") mod.moveSpeedScale = ClampF(value, 0.1f, 5.0f);
    else ok = false;

    if (!ok) return false;
    mod.active = true;
    st.RefreshPlayerWeapFlagsLocked();
    return true;
}

float GetPlayerWeaponModProp(int clientNum, std::uint32_t weaponIndex, std::string_view prop, bool* outValid) {
    const std::string k = ToLowerAscii(prop);
    const PerPlayerWeaponMod mod = GetPlayerWeaponMod(clientNum, weaponIndex);
    if (outValid) *outValid = true;
    if (k == "damagescale" || k == "damage_scale" || k == "damage") return mod.damageScale;
    if (k == "fireratescale" || k == "fire_rate_scale" || k == "rofscale") return mod.fireRateScale;
    if (k == "reloadscale" || k == "reload_scale") return mod.reloadScale;
    if (k == "adsscale" || k == "ads_scale") return mod.adsScale;
    if (k == "switchscale" || k == "switch_scale" || k == "raisescale") return mod.switchScale;
    if (k == "sprintrecoveryscale" || k == "sprint_recovery_scale" || k == "sprintoutscale") return mod.sprintRecoveryScale;
    if (k == "meleescale" || k == "melee_scale") return mod.meleeScale;
    if (k == "offhandscale" || k == "offhand_scale") return mod.offhandScale;
    if (k == "maxammoscale" || k == "max_ammo_scale") return mod.maxAmmoScale;
    if (k == "clipsizescale" || k == "clip_size_scale") return mod.clipSizeScale;
    if (k == "spreadscale" || k == "spread_scale") return mod.spreadScale;
    if (k == "recoilscale" || k == "recoil_scale") return mod.recoilScale;
    if (k == "movespeedscale" || k == "move_speed_scale") return mod.moveSpeedScale;
    if (outValid) *outValid = false;
    return 0.0f;
}

void ClearPlayerWeaponMod(int clientNum, std::uint32_t weaponIndex) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto it = st.playerWeapMods.find(MakeClientWeaponKey(clientNum, weaponIndex));
    if (it != st.playerWeapMods.end()) {
        std::string savedCamo = it->second.camoRelPath;
        if (savedCamo.empty()) {
            st.playerWeapMods.erase(it);
        } else {
            it->second = PerPlayerWeaponMod{};
            it->second.camoRelPath = std::move(savedCamo);
        }
        st.RefreshPlayerWeapFlagsLocked();
    }
}

void ClearAllPlayerWeaponMods(int clientNum) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const std::uint32_t cid = static_cast<std::uint32_t>(clientNum);
    for (auto it = st.playerWeapMods.begin(); it != st.playerWeapMods.end();) {
        if (static_cast<std::uint32_t>(it->first >> 32) == cid) {
            if (it->second.camoRelPath.empty()) {
                it = st.playerWeapMods.erase(it);
            } else {
                std::string saved = it->second.camoRelPath;
                it->second = PerPlayerWeaponMod{};
                it->second.camoRelPath = std::move(saved);
                ++it;
            }
        } else {
            ++it;
        }
    }
    st.RefreshPlayerWeapFlagsLocked();
}

bool HasAnyPlayerWeaponMods() {
    return State().playerWeapModsActive.load(std::memory_order_acquire);
}

PerPlayerWeaponMod GetPlayerWeaponMod(int clientNum, std::uint32_t weaponIndex) {
    if (!HasAnyPlayerWeaponMods() && !HasAnyWeaponCamos()) return {};
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients || weaponIndex == 0u) return {};
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto it = st.playerWeapMods.find(MakeClientWeaponKey(clientNum, weaponIndex));
    return (it != st.playerWeapMods.end()) ? it->second : PerPlayerWeaponMod{};
}

bool SetPlayerWeaponCamo(int clientNum, std::uint32_t weaponIndex, std::string_view relImagePath) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients || weaponIndex == 0u) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& mod = st.playerWeapMods[MakeClientWeaponKey(clientNum, weaponIndex)];
    mod.camoRelPath = std::string(relImagePath);
    st.RefreshPlayerWeapFlagsLocked();
    return true;
}

std::string GetPlayerWeaponCamo(int clientNum, std::uint32_t weaponIndex) {
    if (!HasAnyWeaponCamos()) return {};
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients || weaponIndex == 0u) return {};
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto it = st.playerWeapMods.find(MakeClientWeaponKey(clientNum, weaponIndex));
    return (it != st.playerWeapMods.end()) ? it->second.camoRelPath : std::string{};
}

void ClearPlayerWeaponCamo(int clientNum, std::uint32_t weaponIndex) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto it = st.playerWeapMods.find(MakeClientWeaponKey(clientNum, weaponIndex));
    if (it != st.playerWeapMods.end()) {
        it->second.camoRelPath.clear();
        if (!it->second.active) {
            st.playerWeapMods.erase(it);
        }
        st.RefreshPlayerWeapFlagsLocked();
    }
}

void ClearAllPlayerWeaponCamos(int clientNum) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const std::uint32_t cid = static_cast<std::uint32_t>(clientNum);
    for (auto it = st.playerWeapMods.begin(); it != st.playerWeapMods.end();) {
        if (static_cast<std::uint32_t>(it->first >> 32) == cid) {
            it->second.camoRelPath.clear();
            if (!it->second.active) {
                it = st.playerWeapMods.erase(it);
            } else {
                ++it;
            }
        } else {
            ++it;
        }
    }
    st.RefreshPlayerWeapFlagsLocked();
}

bool HasAnyWeaponCamos() {
    return State().weaponCamosActive.load(std::memory_order_acquire);
}

// =========================================================================
// 4. Frame-Rate Native Camera & Viewmodel Rig + Smooth Lerp Curves
// =========================================================================

EasingMode ParseEasingMode(std::string_view name) {
    const std::string k = ToLowerAscii(name);
    if (k == "ease_in" || k == "easein" || k == "quad_in") return EasingMode::EaseIn;
    if (k == "ease_out" || k == "easeout" || k == "quad_out") return EasingMode::EaseOut;
    if (k == "ease_in_out" || k == "easeinout" || k == "quad_in_out") return EasingMode::EaseInOut;
    if (k == "smoothstep" || k == "smooth") return EasingMode::SmoothStep;
    if (k == "cubic_out" || k == "cubicout") return EasingMode::CubicOut;
    if (k == "expo_out" || k == "expoout") return EasingMode::ExpoOut;
    return EasingMode::Linear;
}

float EvalEasing(EasingMode mode, float t) {
    const float x = ClampF(t, 0.0f, 1.0f);
    switch (mode) {
    case EasingMode::Linear:     return x;
    case EasingMode::EaseIn:     return x * x;
    case EasingMode::EaseOut:    return 1.0f - (1.0f - x) * (1.0f - x);
    case EasingMode::EaseInOut:  return (x < 0.5f) ? (2.0f * x * x) : (1.0f - 2.0f * (1.0f - x) * (1.0f - x));
    case EasingMode::SmoothStep: return x * x * (3.0f - 2.0f * x);
    case EasingMode::CubicOut: {
        const float u = 1.0f - x;
        return 1.0f - u * u * u;
    }
    case EasingMode::ExpoOut:
        return (x >= 1.0f) ? 1.0f : (1.0f - std::pow(2.0f, -10.0f * x));
    }
    return x;
}

void SetCameraOffset(float x, float y, float z, bool localSpace) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.cameraLerp.active = false;
    st.camera.offset = {ClampF(x, -10000.0f, 10000.0f),
                        ClampF(y, -10000.0f, 10000.0f),
                        ClampF(z, -10000.0f, 10000.0f)};
    st.camera.offsetLocal = localSpace;
    st.RefreshCameraFlagLocked();
}

void SetCameraAnglesOffset(float pitch, float yaw, float roll) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.cameraLerp.active = false;
    st.camera.anglesOffset = {ClampF(pitch, -180.0f, 180.0f),
                              ClampF(yaw, -180.0f, 180.0f),
                              ClampF(roll, -180.0f, 180.0f)};
    st.RefreshCameraFlagLocked();
}

void SetCameraRoll(float rollDeg) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.cameraLerp.active = false;
    st.camera.anglesOffset[2] = ClampF(rollDeg, -180.0f, 180.0f);
    st.RefreshCameraFlagLocked();
}

void SetCameraFOV(float fovDeg) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.cameraLerp.active = false;
    st.camera.fov = (fovDeg <= 0.0f) ? 0.0f : ClampF(fovDeg, 10.0f, 165.0f);
    st.RefreshCameraFlagLocked();
}

void LerpCamera(const float targetOffset[3], const float targetAngles[3], float targetRoll,
                float targetFov, std::uint32_t durationMs, EasingMode easing, std::uint64_t nowMs) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const std::array<float, 3> dstOff = targetOffset
        ? std::array<float, 3>{ClampF(targetOffset[0], -10000.0f, 10000.0f),
                               ClampF(targetOffset[1], -10000.0f, 10000.0f),
                               ClampF(targetOffset[2], -10000.0f, 10000.0f)}
        : st.camera.offset;
    const std::array<float, 3> dstAng = targetAngles
        ? std::array<float, 3>{ClampF(targetAngles[0], -180.0f, 180.0f),
                               ClampF(targetAngles[1], -180.0f, 180.0f),
                               ClampF(targetRoll, -180.0f, 180.0f)}
        : std::array<float, 3>{st.camera.anglesOffset[0], st.camera.anglesOffset[1], ClampF(targetRoll, -180.0f, 180.0f)};
    const float dstFov = (targetFov <= 0.0f) ? 0.0f : ClampF(targetFov, 10.0f, 165.0f);

    if (durationMs == 0u) {
        st.cameraLerp.active = false;
        st.camera.offset = dstOff;
        st.camera.anglesOffset = dstAng;
        st.camera.fov = dstFov;
        st.RefreshCameraFlagLocked();
        return;
    }

    st.cameraLerp.active = true;
    st.cameraLerp.startOffset = st.camera.offset;
    st.cameraLerp.targetOffset = dstOff;
    st.cameraLerp.startAngles = st.camera.anglesOffset;
    st.cameraLerp.targetAngles = dstAng;
    st.cameraLerp.startFov = st.camera.fov;
    st.cameraLerp.targetFov = dstFov;
    st.cameraLerp.startMs = nowMs;
    st.cameraLerp.durationMs = durationMs;
    st.cameraLerp.easing = easing;
    st.RefreshCameraFlagLocked();
}

void ResetCamera() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.camera = CameraSample{};
    st.cameraLerp = CameraLerpState{};
    st.cameraActive.store(false, std::memory_order_release);
}

bool IsCameraRigActive() {
    return State().cameraActive.load(std::memory_order_acquire);
}

CameraSample SampleCamera(std::uint64_t nowMs) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.cameraLerp.active) {
        const float rawT = (st.cameraLerp.durationMs > 0u && nowMs >= st.cameraLerp.startMs)
            ? static_cast<float>(nowMs - st.cameraLerp.startMs) / static_cast<float>(st.cameraLerp.durationMs)
            : 0.0f;
        const float e = EvalEasing(st.cameraLerp.easing, rawT);
        for (int i = 0; i < 3; ++i) {
            st.camera.offset[i] = LerpF(st.cameraLerp.startOffset[i], st.cameraLerp.targetOffset[i], e);
            st.camera.anglesOffset[i] = LerpF(st.cameraLerp.startAngles[i], st.cameraLerp.targetAngles[i], e);
        }
        if (st.cameraLerp.startFov > 0.0f && st.cameraLerp.targetFov > 0.0f) {
            st.camera.fov = LerpF(st.cameraLerp.startFov, st.cameraLerp.targetFov, e);
        } else if (st.cameraLerp.targetFov > 0.0f) {
            st.camera.fov = LerpF(65.0f, st.cameraLerp.targetFov, e);
        } else {
            st.camera.fov = (rawT >= 1.0f) ? 0.0f : LerpF(st.cameraLerp.startFov, 65.0f, e);
        }
        if (rawT >= 1.0f) {
            st.cameraLerp.active = false;
            st.camera.offset = st.cameraLerp.targetOffset;
            st.camera.anglesOffset = st.cameraLerp.targetAngles;
            st.camera.fov = st.cameraLerp.targetFov;
            st.RefreshCameraFlagLocked();
        }
    }
    return st.camera;
}

void SetViewmodelOffset(float x, float y, float z) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.viewmodelLerp.active = false;
    st.viewmodel.offset = {ClampF(x, -100.0f, 100.0f),
                           ClampF(y, -100.0f, 100.0f),
                           ClampF(z, -100.0f, 100.0f)};
    st.RefreshViewmodelFlagLocked();
}

void SetViewmodelAngles(float pitch, float yaw, float roll) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.viewmodelLerp.active = false;
    st.viewmodel.angles = {ClampF(pitch, -180.0f, 180.0f),
                           ClampF(yaw, -180.0f, 180.0f),
                           ClampF(roll, -180.0f, 180.0f)};
    st.RefreshViewmodelFlagLocked();
}

void SetViewmodelFOV(float fovDeg) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.viewmodelLerp.active = false;
    st.viewmodel.fov = (fovDeg <= 0.0f) ? 0.0f : ClampF(fovDeg, 20.0f, 140.0f);
    st.RefreshViewmodelFlagLocked();
}

void SetViewmodelBobScale(float scale) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.viewmodel.bobScale = ClampF(scale, 0.0f, 5.0f);
    st.RefreshViewmodelFlagLocked();
}

void LerpViewmodel(const float targetOffset[3], const float targetAngles[3], float targetFov,
                   std::uint32_t durationMs, EasingMode easing, std::uint64_t nowMs) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const std::array<float, 3> dstOff = targetOffset
        ? std::array<float, 3>{ClampF(targetOffset[0], -100.0f, 100.0f),
                               ClampF(targetOffset[1], -100.0f, 100.0f),
                               ClampF(targetOffset[2], -100.0f, 100.0f)}
        : st.viewmodel.offset;
    const std::array<float, 3> dstAng = targetAngles
        ? std::array<float, 3>{ClampF(targetAngles[0], -180.0f, 180.0f),
                               ClampF(targetAngles[1], -180.0f, 180.0f),
                               ClampF(targetAngles[2], -180.0f, 180.0f)}
        : st.viewmodel.angles;
    const float dstFov = (targetFov <= 0.0f) ? 0.0f : ClampF(targetFov, 20.0f, 140.0f);

    if (durationMs == 0u) {
        st.viewmodelLerp.active = false;
        st.viewmodel.offset = dstOff;
        st.viewmodel.angles = dstAng;
        st.viewmodel.fov = dstFov;
        st.RefreshViewmodelFlagLocked();
        return;
    }

    st.viewmodelLerp.active = true;
    st.viewmodelLerp.startOffset = st.viewmodel.offset;
    st.viewmodelLerp.targetOffset = dstOff;
    st.viewmodelLerp.startAngles = st.viewmodel.angles;
    st.viewmodelLerp.targetAngles = dstAng;
    st.viewmodelLerp.startFov = st.viewmodel.fov;
    st.viewmodelLerp.targetFov = dstFov;
    st.viewmodelLerp.startMs = nowMs;
    st.viewmodelLerp.durationMs = durationMs;
    st.viewmodelLerp.easing = easing;
    st.RefreshViewmodelFlagLocked();
}

void ResetViewmodel() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.viewmodel = ViewmodelSample{};
    st.viewmodelLerp = ViewmodelLerpState{};
    st.viewmodelActive.store(false, std::memory_order_release);
}

bool HideViewmodelPart(std::string_view tagName) {
    if (tagName.empty() || tagName.size() > 64u) return false;
    const std::string low = ToLowerAscii(tagName);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (std::find(st.viewmodel.hiddenParts.begin(), st.viewmodel.hiddenParts.end(), low) == st.viewmodel.hiddenParts.end()) {
        if (st.viewmodel.hiddenParts.size() >= 64u) return false;
        st.viewmodel.hiddenParts.push_back(low);
    }
    st.RefreshViewmodelFlagLocked();
    return true;
}

bool ShowViewmodelPart(std::string_view tagName) {
    if (tagName.empty()) return false;
    const std::string low = ToLowerAscii(tagName);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& vec = st.viewmodel.hiddenParts;
    const auto it = std::find(vec.begin(), vec.end(), low);
    if (it != vec.end()) {
        vec.erase(it);
    }
    st.RefreshViewmodelFlagLocked();
    return true;
}

bool AttachViewmodelModel(std::string_view modelName, std::string_view tagName,
                          const float offset[3], const float angles[3]) {
    if (modelName.empty() || modelName.size() > 128u || tagName.size() > 64u) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const std::string lowModel = ToLowerAscii(modelName);
    const std::string lowTag = ToLowerAscii(tagName);
    for (auto& att : st.viewmodel.attachments) {
        if (ToLowerAscii(att.modelName) == lowModel && ToLowerAscii(att.tagName) == lowTag) {
            if (offset) att.offset = {ClampF(offset[0], -100.0f, 100.0f), ClampF(offset[1], -100.0f, 100.0f), ClampF(offset[2], -100.0f, 100.0f)};
            if (angles) att.angles = {ClampF(angles[0], -180.0f, 180.0f), ClampF(angles[1], -180.0f, 180.0f), ClampF(angles[2], -180.0f, 180.0f)};
            st.RefreshViewmodelFlagLocked();
            return true;
        }
    }
    if (st.viewmodel.attachments.size() >= kMaxViewmodelAttachments) return false;
    ViewmodelAttachment att{};
    att.modelName = std::string(modelName);
    att.tagName = lowTag;
    if (offset) att.offset = {ClampF(offset[0], -100.0f, 100.0f), ClampF(offset[1], -100.0f, 100.0f), ClampF(offset[2], -100.0f, 100.0f)};
    if (angles) att.angles = {ClampF(angles[0], -180.0f, 180.0f), ClampF(angles[1], -180.0f, 180.0f), ClampF(angles[2], -180.0f, 180.0f)};
    st.viewmodel.attachments.push_back(std::move(att));
    st.RefreshViewmodelFlagLocked();
    return true;
}

bool DetachViewmodelModel(std::string_view modelOrTag) {
    if (modelOrTag.empty()) return false;
    const std::string low = ToLowerAscii(modelOrTag);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& vec = st.viewmodel.attachments;
    const auto oldSize = vec.size();
    vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const ViewmodelAttachment& a) {
        return ToLowerAscii(a.modelName) == low || ToLowerAscii(a.tagName) == low;
    }), vec.end());
    st.RefreshViewmodelFlagLocked();
    return vec.size() != oldSize;
}

bool IsViewmodelRigActive() {
    return State().viewmodelActive.load(std::memory_order_acquire);
}

ViewmodelSample SampleViewmodel(std::uint64_t nowMs) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.viewmodelLerp.active) {
        const float rawT = (st.viewmodelLerp.durationMs > 0u && nowMs >= st.viewmodelLerp.startMs)
            ? static_cast<float>(nowMs - st.viewmodelLerp.startMs) / static_cast<float>(st.viewmodelLerp.durationMs)
            : 0.0f;
        const float e = EvalEasing(st.viewmodelLerp.easing, rawT);
        for (int i = 0; i < 3; ++i) {
            st.viewmodel.offset[i] = LerpF(st.viewmodelLerp.startOffset[i], st.viewmodelLerp.targetOffset[i], e);
            st.viewmodel.angles[i] = LerpF(st.viewmodelLerp.startAngles[i], st.viewmodelLerp.targetAngles[i], e);
        }
        if (st.viewmodelLerp.startFov > 0.0f && st.viewmodelLerp.targetFov > 0.0f) {
            st.viewmodel.fov = LerpF(st.viewmodelLerp.startFov, st.viewmodelLerp.targetFov, e);
        } else if (st.viewmodelLerp.targetFov > 0.0f) {
            st.viewmodel.fov = LerpF(65.0f, st.viewmodelLerp.targetFov, e);
        } else {
            st.viewmodel.fov = (rawT >= 1.0f) ? 0.0f : LerpF(st.viewmodelLerp.startFov, 65.0f, e);
        }
        if (rawT >= 1.0f) {
            st.viewmodelLerp.active = false;
            st.viewmodel.offset = st.viewmodelLerp.targetOffset;
            st.viewmodel.angles = st.viewmodelLerp.targetAngles;
            st.viewmodel.fov = st.viewmodelLerp.targetFov;
            st.RefreshViewmodelFlagLocked();
        }
    }
    return st.viewmodel;
}

// =========================================================================
// 5. Unlimited Script-Registered Custom Perks
// =========================================================================

bool IsStockPerkName(std::string_view name) {
    static const std::unordered_set<std::string> kStock = {
        "specialty_longersprint", "specialty_unlimitedsprint", "specialty_scavanger",
        "specialty_fastreload", "specialty_bulletdamage", "specialty_bulletaccuracy",
        "specialty_flakjacket", "specialty_armorvest", "specialty_quickrevive",
        "specialty_altmelee", "specialty_rof", "specialty_extraammo",
        "specialty_endurance", "specialty_deadshot", "specialty_additionalprimaryweapon",
        "specialty_fastswitch", "specialty_stockpile", "specialty_fastads",
        "specialty_fastoffhand", "specialty_fastsprintrecovery", "specialty_fastmelee"
    };
    return kStock.find(ToLowerAscii(name)) != kStock.end();
}

bool RegisterCustomPerk(std::string_view name) {
    if (name.empty() || name.size() > 64u) return false;
    const std::string low = ToLowerAscii(name);
    if (IsStockPerkName(low)) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.customPerks.find(low) != st.customPerks.end()) return true;
    if (st.customPerks.size() >= kMaxCustomPerks) return false;
    st.customPerks[low] = PerkModifiers{};
    return true;
}

bool SetCustomPerkModifier(std::string_view name, std::string_view prop, float value) {
    if (!std::isfinite(value)) return false;
    const std::string low = ToLowerAscii(name);
    if (low.empty() || IsStockPerkName(low)) return false;
    const std::string k = ToLowerAscii(prop);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto it = st.customPerks.find(low);
    if (it == st.customPerks.end()) {
        if (st.customPerks.size() >= kMaxCustomPerks) return false;
        it = st.customPerks.emplace(low, PerkModifiers{}).first;
    }
    auto& m = it->second;
    if (k == "fireratescale" || k == "fire_rate_scale" || k == "rofscale") m.fireRateScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "reloadscale" || k == "reload_scale") m.reloadScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "switchscale" || k == "switch_scale") m.switchScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "adsscale" || k == "ads_scale") m.adsScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "sprintscale" || k == "sprint_scale") m.sprintScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "sprintrecoveryscale" || k == "sprint_recovery_scale") m.sprintRecoveryScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "meleescale" || k == "melee_scale") m.meleeScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "offhandscale" || k == "offhand_scale") m.offhandScale = ClampF(value, 0.05f, 10.0f);
    else if (k == "movespeedscale" || k == "move_speed_scale") m.moveSpeedScale = ClampF(value, 0.1f, 5.0f);
    else if (k == "maxammoscale" || k == "max_ammo_scale") m.maxAmmoScale = ClampF(value, 0.1f, 20.0f);
    else if (k == "explosivedamagescale" || k == "explosive_damage_scale" || k == "explosiveresistance") m.explosiveDamageScale = ClampF(value, 0.0f, 5.0f);
    else if (k == "spreadscale" || k == "spread_scale") m.spreadScale = ClampF(value, 0.0f, 10.0f);
    else if (k == "bulletdamagescale" || k == "bullet_damage_scale" || k == "damagescale") m.bulletDamageScale = ClampF(value, 0.0f, 50.0f);
    else return false;
    return true;
}

float GetCustomPerkModifier(std::string_view name, std::string_view prop, bool* outValid) {
    const std::string low = ToLowerAscii(name);
    const std::string k = ToLowerAscii(prop);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto it = st.customPerks.find(low);
    if (it == st.customPerks.end()) {
        if (outValid) *outValid = false;
        return 0.0f;
    }
    const auto& m = it->second;
    if (outValid) *outValid = true;
    if (k == "fireratescale" || k == "fire_rate_scale" || k == "rofscale") return m.fireRateScale;
    if (k == "reloadscale" || k == "reload_scale") return m.reloadScale;
    if (k == "switchscale" || k == "switch_scale") return m.switchScale;
    if (k == "adsscale" || k == "ads_scale") return m.adsScale;
    if (k == "sprintscale" || k == "sprint_scale") return m.sprintScale;
    if (k == "sprintrecoveryscale" || k == "sprint_recovery_scale") return m.sprintRecoveryScale;
    if (k == "meleescale" || k == "melee_scale") return m.meleeScale;
    if (k == "offhandscale" || k == "offhand_scale") return m.offhandScale;
    if (k == "movespeedscale" || k == "move_speed_scale") return m.moveSpeedScale;
    if (k == "maxammoscale" || k == "max_ammo_scale") return m.maxAmmoScale;
    if (k == "explosivedamagescale" || k == "explosive_damage_scale" || k == "explosiveresistance") return m.explosiveDamageScale;
    if (k == "spreadscale" || k == "spread_scale") return m.spreadScale;
    if (k == "bulletdamagescale" || k == "bullet_damage_scale" || k == "damagescale") return m.bulletDamageScale;
    if (outValid) *outValid = false;
    return 0.0f;
}

bool IsCustomPerkRegistered(std::string_view name) {
    const std::string low = ToLowerAscii(name);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    return st.customPerks.find(low) != st.customPerks.end();
}

bool SetPlayerCustomPerk(int clientNum, std::string_view name) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return false;
    const std::string low = ToLowerAscii(name);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.customPerks.find(low) == st.customPerks.end()) return false;
    st.playerCustomPerks[static_cast<std::size_t>(clientNum)].insert(low);
    st.RefreshCustomPerksFlagLocked();
    return true;
}

bool UnsetPlayerCustomPerk(int clientNum, std::string_view name) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return false;
    const std::string low = ToLowerAscii(name);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.customPerks.find(low) == st.customPerks.end()) return false;
    st.playerCustomPerks[static_cast<std::size_t>(clientNum)].erase(low);
    st.RefreshCustomPerksFlagLocked();
    return true;
}

bool HasPlayerCustomPerk(int clientNum, std::string_view name) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return false;
    const std::string low = ToLowerAscii(name);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto& s = st.playerCustomPerks[static_cast<std::size_t>(clientNum)];
    return s.find(low) != s.end();
}

std::vector<std::string> GetPlayerCustomPerks(int clientNum) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return {};
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto& s = st.playerCustomPerks[static_cast<std::size_t>(clientNum)];
    std::vector<std::string> out(s.begin(), s.end());
    std::sort(out.begin(), out.end());
    return out;
}

void ClearPlayerCustomPerks(int clientNum) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.playerCustomPerks[static_cast<std::size_t>(clientNum)].clear();
    st.RefreshCustomPerksFlagLocked();
}

bool HasAnyActiveCustomPerks() {
    return State().customPerksActive.load(std::memory_order_acquire);
}

PerkModifiers GetCombinedCustomPerkModifiers(int clientNum) {
    PerkModifiers out{};
    if (!HasAnyActiveCustomPerks()) return out;
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) return out;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    for (const auto& name : st.playerCustomPerks[static_cast<std::size_t>(clientNum)]) {
        const auto it = st.customPerks.find(name);
        if (it == st.customPerks.end()) continue;
        const auto& m = it->second;
        out.fireRateScale *= m.fireRateScale;
        out.reloadScale *= m.reloadScale;
        out.switchScale *= m.switchScale;
        out.adsScale *= m.adsScale;
        out.sprintScale *= m.sprintScale;
        out.sprintRecoveryScale *= m.sprintRecoveryScale;
        out.meleeScale *= m.meleeScale;
        out.offhandScale *= m.offhandScale;
        out.moveSpeedScale *= m.moveSpeedScale;
        out.maxAmmoScale *= m.maxAmmoScale;
        out.explosiveDamageScale *= m.explosiveDamageScale;
        out.spreadScale *= m.spreadScale;
        out.bulletDamageScale *= m.bulletDamageScale;
    }
    return out;
}

// =========================================================================
// 6. Per-Actor Freeze Gate
// =========================================================================

bool SetActorFrozen(int entnum, bool frozen) {
    if (entnum < 0 || static_cast<std::size_t>(entnum) >= kMaxActors) return false;
    auto& st = State();
    const bool prev = st.frozenActors[static_cast<std::size_t>(entnum)].exchange(frozen, std::memory_order_acq_rel);
    if (prev != frozen) {
        if (frozen) {
            st.frozenActorCount.fetch_add(1u, std::memory_order_acq_rel);
        } else {
            st.frozenActorCount.fetch_sub(1u, std::memory_order_acq_rel);
        }
    }
    return true;
}

bool IsActorFrozen(int entnum) {
    if (entnum < 0 || static_cast<std::size_t>(entnum) >= kMaxActors) return false;
    auto& st = State();
    if (st.frozenActorCount.load(std::memory_order_acquire) == 0u) return false;
    return st.frozenActors[static_cast<std::size_t>(entnum)].load(std::memory_order_acquire);
}

std::uint32_t FrozenActorCount() {
    return State().frozenActorCount.load(std::memory_order_acquire);
}

void ClearAllFrozenActors() {
    auto& st = State();
    for (auto& slot : st.frozenActors) {
        slot.store(false, std::memory_order_release);
    }
    st.frozenActorCount.store(0u, std::memory_order_release);
}

// =========================================================================
// 7. Live Engine Telemetry
// =========================================================================

void RecordPmoveActiveTick() {
    State().pmoveActiveTicks.fetch_add(1u, std::memory_order_relaxed);
}

void RecordDoubleJumpTrigger() {
    State().doubleJumpTriggers.fetch_add(1u, std::memory_order_relaxed);
}

void RecordCrouchSlideTrigger() {
    State().crouchSlideTriggers.fetch_add(1u, std::memory_order_relaxed);
}

void RecordAirAccelTick() {
    State().airAccelTicks.fetch_add(1u, std::memory_order_relaxed);
}

void RecordMantleStart() {
    State().mantleStarts.fetch_add(1u, std::memory_order_relaxed);
}

void RecordMantleEnd() {
    State().mantleEnds.fetch_add(1u, std::memory_order_relaxed);
}

void RecordRecoilSprayShot(float pitch, float yaw) {
    auto& st = State();
    st.recoilSprayShots.fetch_add(1u, std::memory_order_relaxed);
    st.lastRecoilPitch.store(pitch, std::memory_order_relaxed);
    st.lastRecoilYaw.store(yaw, std::memory_order_relaxed);
}

void RecordRecoilScaledShot(float pitchDelta, float yawDelta) {
    auto& st = State();
    st.recoilScaledShots.fetch_add(1u, std::memory_order_relaxed);
    st.lastRecoilPitch.store(pitchDelta, std::memory_order_relaxed);
    st.lastRecoilYaw.store(yawDelta, std::memory_order_relaxed);
}

void RecordSpreadScaledCall(float minSpread, float maxSpread) {
    auto& st = State();
    st.spreadScaledCalls.fetch_add(1u, std::memory_order_relaxed);
    st.lastSpreadMin.store(minSpread, std::memory_order_relaxed);
    st.lastSpreadMax.store(maxSpread, std::memory_order_relaxed);
}

void RecordBulletScaledShot(float damageScale) {
    auto& st = State();
    st.bulletScaledShots.fetch_add(1u, std::memory_order_relaxed);
    st.lastBulletDamageScale.store(damageScale, std::memory_order_relaxed);
}

void RecordCalcViewOverrideFrame() {
    State().calcViewOverrideFrames.fetch_add(1u, std::memory_order_relaxed);
}

GameplayTelemetry GetGameplayTelemetry() {
    const auto& st = State();
    GameplayTelemetry out{};
    out.pmoveActiveTicks = st.pmoveActiveTicks.load(std::memory_order_relaxed);
    out.doubleJumpTriggers = st.doubleJumpTriggers.load(std::memory_order_relaxed);
    out.crouchSlideTriggers = st.crouchSlideTriggers.load(std::memory_order_relaxed);
    out.airAccelTicks = st.airAccelTicks.load(std::memory_order_relaxed);
    out.mantleStarts = st.mantleStarts.load(std::memory_order_relaxed);
    out.mantleEnds = st.mantleEnds.load(std::memory_order_relaxed);
    out.recoilSprayShots = st.recoilSprayShots.load(std::memory_order_relaxed);
    out.recoilScaledShots = st.recoilScaledShots.load(std::memory_order_relaxed);
    out.lastRecoilPitch = st.lastRecoilPitch.load(std::memory_order_relaxed);
    out.lastRecoilYaw = st.lastRecoilYaw.load(std::memory_order_relaxed);
    out.spreadScaledCalls = st.spreadScaledCalls.load(std::memory_order_relaxed);
    out.lastSpreadMin = st.lastSpreadMin.load(std::memory_order_relaxed);
    out.lastSpreadMax = st.lastSpreadMax.load(std::memory_order_relaxed);
    out.bulletScaledShots = st.bulletScaledShots.load(std::memory_order_relaxed);
    out.lastBulletDamageScale = st.lastBulletDamageScale.load(std::memory_order_relaxed);
    out.calcViewOverrideFrames = st.calcViewOverrideFrames.load(std::memory_order_relaxed);
    return out;
}

// =========================================================================
// 8. Unified Map-Shutdown / Disconnect Reset
// =========================================================================

void ResetForMapShutdown() {
    ClearAllFrozenActors();
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.globalMove = MovePhysicsProfile{};
    st.hasPlayerMove.fill(false);
    st.playerMove.fill(MovePhysicsProfile{});
    st.serverRuntime.fill(PlayerMoveRuntime{});
    st.clientRuntime.fill(PlayerMoveRuntime{});
    st.moveActive.store(false, std::memory_order_release);

    st.sprayPatterns.clear();
    st.sprayTrackers.clear();
    st.sprayActive.store(false, std::memory_order_release);

    st.ballistics.clear();
    st.ballisticsActive.store(false, std::memory_order_release);

    st.playerWeapMods.clear();
    st.playerWeapModsActive.store(false, std::memory_order_release);
    st.weaponCamosActive.store(false, std::memory_order_release);

    st.camera = CameraSample{};
    st.cameraLerp = CameraLerpState{};
    st.cameraActive.store(false, std::memory_order_release);

    st.viewmodel = ViewmodelSample{};
    st.viewmodelLerp = ViewmodelLerpState{};
    st.viewmodelActive.store(false, std::memory_order_release);

    st.customPerks.clear();
    for (auto& s : st.playerCustomPerks) s.clear();
    st.customPerksActive.store(false, std::memory_order_release);

    st.pmoveActiveTicks.store(0u, std::memory_order_relaxed);
    st.doubleJumpTriggers.store(0u, std::memory_order_relaxed);
    st.crouchSlideTriggers.store(0u, std::memory_order_relaxed);
    st.airAccelTicks.store(0u, std::memory_order_relaxed);
    st.mantleStarts.store(0u, std::memory_order_relaxed);
    st.mantleEnds.store(0u, std::memory_order_relaxed);
    st.recoilSprayShots.store(0u, std::memory_order_relaxed);
    st.recoilScaledShots.store(0u, std::memory_order_relaxed);
    st.lastRecoilPitch.store(0.0f, std::memory_order_relaxed);
    st.lastRecoilYaw.store(0.0f, std::memory_order_relaxed);
    st.spreadScaledCalls.store(0u, std::memory_order_relaxed);
    st.lastSpreadMin.store(0.0f, std::memory_order_relaxed);
    st.lastSpreadMax.store(0.0f, std::memory_order_relaxed);
    st.bulletScaledShots.store(0u, std::memory_order_relaxed);
    st.lastBulletDamageScale.store(1.0f, std::memory_order_relaxed);
    st.calcViewOverrideFrames.store(0u, std::memory_order_relaxed);
}

} // namespace se::gameplay
