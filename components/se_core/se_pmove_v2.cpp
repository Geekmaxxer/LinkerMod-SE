#include "se_pmove_v2.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <mutex>
#include <string>

namespace se::pmove_v2 {
namespace {

constexpr float kDegToRad = 0.017453292519943295f;
constexpr int kWallJumpCooldownMs = 200;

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

int ClampI(int v, int lo, int hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

bool IsFiniteVec3(const float v[3]) {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

bool IsValidWallHit(const WallTraceResult& res) {
    if (!res.hit || res.fraction >= 1.0f || res.fraction < 0.0f) {
        return false;
    }
    if (!std::isfinite(res.normal[0]) || !std::isfinite(res.normal[1]) || !std::isfinite(res.normal[2])) {
        return false;
    }
    if (std::fabs(res.normal[2]) >= 0.35f) {
        return false;
    }
    const float xyLenSq = res.normal[0] * res.normal[0] + res.normal[1] * res.normal[1];
    return xyLenSq > 0.25f;
}

struct ClientDomainRuntime {
    bool prevJumpHeld = false;
    int lastCmdServerTime = 0;
    bool hasLastCmdServerTime = false;

    // Wallrun
    bool wallrunning = false;
    int wallSide = 0;
    std::array<float, 3> wallNormal{0.0f, 0.0f, 0.0f};
    int wallrunElapsedMs = 0;
    int wallrunCooldownMs = 0;
    float desiredRollDeg = 0.0f;

    // Grapple
    bool grappleActive = false;
    std::array<float, 3> grappleTarget{0.0f, 0.0f, 0.0f};
    float grappleSpeed = 600.0f;
    int grappleMaxTimeMs = 3000;
    int grappleElapsedMs = 0;

    // Dash
    bool dashActive = false;
    std::array<float, 2> dashDir{1.0f, 0.0f};
    float dashSpeed = 600.0f;
    int dashRemainingMs = 0;

    // One-shot impulse
    bool hasPendingImpulse = false;
    std::array<float, 3> pendingImpulse{0.0f, 0.0f, 0.0f};

    // Jetpack
    float jetpackFuel = 100.0f;

    // Physics zone entry tracking (IDs currently inside)
    std::vector<int> insideZoneIds;
};

struct PmoveV2State {
    std::atomic<bool> anyFeatureActive{false};
    std::atomic<bool> hasWallrunStartListeners{false};
    std::atomic<bool> hasWallrunEndListeners{false};

    // Telemetry counters (server authoritative ticks)
    std::atomic<std::uint32_t> wallrunStarts{0u};
    std::atomic<std::uint32_t> grappleTicks{0u};
    std::atomic<std::uint32_t> dashTicks{0u};
    std::atomic<std::uint32_t> impulseApplied{0u};
    std::atomic<std::uint32_t> jetpackTicks{0u};
    std::atomic<std::uint32_t> zoneTicks{0u};

    std::mutex mutex;

    WallrunConfig wallrun{};
    JetpackConfig jetpack{};
    std::vector<PhysicsZone> zones;

    std::array<ClientDomainRuntime, kMaxClients> serverRuntime{};
    std::array<ClientDomainRuntime, kMaxClients> clientRuntime{};

    std::mutex listenerMutex;
    std::uint32_t nextListenerId = 1u;
    std::vector<WallrunListener> wallrunStartListeners;
    std::vector<WallrunListener> wallrunEndListeners;

    void RefreshActiveFlagLocked() noexcept {
        bool active = wallrun.enabled || jetpack.enabled || !zones.empty();
        if (!active) {
            for (std::size_t i = 0; i < kMaxClients; ++i) {
                const auto& sr = serverRuntime[i];
                const auto& cr = clientRuntime[i];
                if (sr.grappleActive || sr.dashActive || sr.hasPendingImpulse || sr.wallrunning ||
                    cr.grappleActive || cr.dashActive || cr.hasPendingImpulse || cr.wallrunning) {
                    active = true;
                    break;
                }
            }
        }
        anyFeatureActive.store(active, std::memory_order_release);
    }

    void RefreshListenerFlagsLocked() noexcept {
        hasWallrunStartListeners.store(!wallrunStartListeners.empty(), std::memory_order_release);
        hasWallrunEndListeners.store(!wallrunEndListeners.empty(), std::memory_order_release);
    }
};

PmoveV2State& State() {
    static PmoveV2State s;
    return s;
}

bool ContainsZoneId(const std::vector<int>& ids, int id) {
    for (int v : ids) {
        if (v == id) return true;
    }
    return false;
}

void SyncJetpackFuelOnConfigLocked(PmoveV2State& st, bool wasEnabled) {
    const float maxF = st.jetpack.maxFuel;
    for (std::size_t i = 0; i < kMaxClients; ++i) {
        if (!wasEnabled && st.jetpack.enabled) {
            st.serverRuntime[i].jetpackFuel = maxF;
            st.clientRuntime[i].jetpackFuel = maxF;
        } else {
            if (st.serverRuntime[i].jetpackFuel > maxF) st.serverRuntime[i].jetpackFuel = maxF;
            if (st.clientRuntime[i].jetpackFuel > maxF) st.clientRuntime[i].jetpackFuel = maxF;
        }
    }
}

} // namespace

bool IsAnyFeatureActive() noexcept {
    return State().anyFeatureActive.load(std::memory_order_acquire);
}

bool SetConfigProp(std::string_view prop, float value) {
    if (!std::isfinite(value)) return false;
    const std::string k = ToLowerAscii(prop);

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);

    if (k == "wallrun" || k == "wallrun_enabled" || k == "wallrunenabled") {
        st.wallrun.enabled = (value != 0.0f);
        if (!st.wallrun.enabled) {
            for (std::size_t i = 0; i < kMaxClients; ++i) {
                st.serverRuntime[i].wallrunning = false;
                st.serverRuntime[i].wallSide = 0;
                st.serverRuntime[i].wallrunElapsedMs = 0;
                st.serverRuntime[i].desiredRollDeg = 0.0f;
                st.clientRuntime[i].wallrunning = false;
                st.clientRuntime[i].wallSide = 0;
                st.clientRuntime[i].wallrunElapsedMs = 0;
                st.clientRuntime[i].desiredRollDeg = 0.0f;
            }
        }
        st.RefreshActiveFlagLocked();
        return true;
    }
    if (k == "wallrun_speed" || k == "wallrunspeed") {
        st.wallrun.speed = ClampF(value, 50.0f, 1500.0f);
        return true;
    }
    if (k == "wallrun_gravity_scale" || k == "wallrungravityscale") {
        st.wallrun.gravityScale = ClampF(value, 0.0f, 2.0f);
        return true;
    }
    if (k == "wallrun_max_duration_ms" || k == "wallrunmaxdurationms") {
        const float clamped = ClampF(value, 100.0f, 30000.0f);
        st.wallrun.maxDurationMs = ClampI(static_cast<int>(clamped), 100, 30000);
        return true;
    }
    if (k == "wallrun_tilt_deg" || k == "wallruntiltdeg") {
        st.wallrun.tiltDeg = ClampF(value, 0.0f, 45.0f);
        return true;
    }
    if (k == "wall_jump_kick_speed" || k == "walljumpkickspeed") {
        st.wallrun.wallJumpKickSpeed = ClampF(value, 0.0f, 1200.0f);
        return true;
    }
    if (k == "wall_jump_up_speed" || k == "walljumpupspeed") {
        st.wallrun.wallJumpUpSpeed = ClampF(value, 0.0f, 1200.0f);
        return true;
    }

    if (k == "jetpack" || k == "jetpack_enabled" || k == "jetpackenabled") {
        const bool wasEnabled = st.jetpack.enabled;
        st.jetpack.enabled = (value != 0.0f);
        SyncJetpackFuelOnConfigLocked(st, wasEnabled);
        st.RefreshActiveFlagLocked();
        return true;
    }
    if (k == "jetpack_thrust_accel" || k == "jetpackthrustaccel" || k == "jetpack_thrust") {
        st.jetpack.thrustAccel = ClampF(value, 0.0f, 5000.0f);
        return true;
    }
    if (k == "jetpack_max_fuel" || k == "jetpackmaxfuel") {
        st.jetpack.maxFuel = ClampF(value, 1.0f, 10000.0f);
        SyncJetpackFuelOnConfigLocked(st, st.jetpack.enabled);
        return true;
    }
    if (k == "jetpack_burn_rate" || k == "jetpackburnrate" ||
        k == "jetpack_burn_rate_per_sec" || k == "jetpackburnratepersec") {
        st.jetpack.burnRatePerSec = ClampF(value, 0.0f, 1000.0f);
        return true;
    }
    if (k == "jetpack_recharge_rate" || k == "jetpackrechargerate" ||
        k == "jetpack_recharge_rate_per_sec" || k == "jetpackrechargeratepersec") {
        st.jetpack.rechargeRatePerSec = ClampF(value, 0.0f, 1000.0f);
        return true;
    }

    return false;
}

float GetConfigProp(std::string_view prop, bool* outValid) {
    const std::string k = ToLowerAscii(prop);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);

    if (outValid) *outValid = true;
    if (k == "wallrun" || k == "wallrun_enabled" || k == "wallrunenabled") return st.wallrun.enabled ? 1.0f : 0.0f;
    if (k == "wallrun_speed" || k == "wallrunspeed") return st.wallrun.speed;
    if (k == "wallrun_gravity_scale" || k == "wallrungravityscale") return st.wallrun.gravityScale;
    if (k == "wallrun_max_duration_ms" || k == "wallrunmaxdurationms") return static_cast<float>(st.wallrun.maxDurationMs);
    if (k == "wallrun_tilt_deg" || k == "wallruntiltdeg") return st.wallrun.tiltDeg;
    if (k == "wall_jump_kick_speed" || k == "walljumpkickspeed") return st.wallrun.wallJumpKickSpeed;
    if (k == "wall_jump_up_speed" || k == "walljumpupspeed") return st.wallrun.wallJumpUpSpeed;

    if (k == "jetpack" || k == "jetpack_enabled" || k == "jetpackenabled") return st.jetpack.enabled ? 1.0f : 0.0f;
    if (k == "jetpack_thrust_accel" || k == "jetpackthrustaccel" || k == "jetpack_thrust") return st.jetpack.thrustAccel;
    if (k == "jetpack_max_fuel" || k == "jetpackmaxfuel") return st.jetpack.maxFuel;
    if (k == "jetpack_burn_rate" || k == "jetpackburnrate" ||
        k == "jetpack_burn_rate_per_sec" || k == "jetpackburnratepersec") return st.jetpack.burnRatePerSec;
    if (k == "jetpack_recharge_rate" || k == "jetpackrechargerate" ||
        k == "jetpack_recharge_rate_per_sec" || k == "jetpackrechargeratepersec") return st.jetpack.rechargeRatePerSec;

    if (outValid) *outValid = false;
    return 0.0f;
}

void SetWallrunConfig(const WallrunConfig& cfg) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.wallrun.enabled = cfg.enabled;
    st.wallrun.speed = ClampF(cfg.speed, 50.0f, 1500.0f);
    st.wallrun.gravityScale = ClampF(cfg.gravityScale, 0.0f, 2.0f);
    st.wallrun.maxDurationMs = ClampI(cfg.maxDurationMs, 100, 30000);
    st.wallrun.tiltDeg = ClampF(cfg.tiltDeg, 0.0f, 45.0f);
    st.wallrun.wallJumpKickSpeed = ClampF(cfg.wallJumpKickSpeed, 0.0f, 1200.0f);
    st.wallrun.wallJumpUpSpeed = ClampF(cfg.wallJumpUpSpeed, 0.0f, 1200.0f);
    if (!st.wallrun.enabled) {
        for (std::size_t i = 0; i < kMaxClients; ++i) {
            st.serverRuntime[i].wallrunning = false;
            st.serverRuntime[i].wallSide = 0;
            st.serverRuntime[i].wallrunElapsedMs = 0;
            st.serverRuntime[i].desiredRollDeg = 0.0f;
            st.clientRuntime[i].wallrunning = false;
            st.clientRuntime[i].wallSide = 0;
            st.clientRuntime[i].wallrunElapsedMs = 0;
            st.clientRuntime[i].desiredRollDeg = 0.0f;
        }
    }
    st.RefreshActiveFlagLocked();
}

WallrunConfig GetWallrunConfig() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    return st.wallrun;
}

void SetJetpackConfig(bool enabled, float thrustAccel, float maxFuel,
                      float burnRatePerSec, float rechargeRatePerSec) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const bool wasEnabled = st.jetpack.enabled;
    st.jetpack.enabled = enabled;
    st.jetpack.thrustAccel = ClampF(thrustAccel, 0.0f, 5000.0f);
    st.jetpack.maxFuel = ClampF(maxFuel, 1.0f, 10000.0f);
    st.jetpack.burnRatePerSec = ClampF(burnRatePerSec, 0.0f, 1000.0f);
    st.jetpack.rechargeRatePerSec = ClampF(rechargeRatePerSec, 0.0f, 1000.0f);
    SyncJetpackFuelOnConfigLocked(st, wasEnabled);
    st.RefreshActiveFlagLocked();
}

JetpackConfig GetJetpackConfig() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    return st.jetpack;
}

bool StartGrapple(int clientNum, const float targetOrigin[3], float speed, int maxTimeMs) {
    if (clientNum < 0 || clientNum >= static_cast<int>(kMaxClients)) return false;
    if (!IsFiniteVec3(targetOrigin) || !std::isfinite(speed)) return false;

    const float clampedSpeed = ClampF(speed, 50.0f, 3000.0f);
    const int clampedMaxMs = ClampI(maxTimeMs, 100, 15000);

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto initGrapple = [&](ClientDomainRuntime& rt) {
        rt.grappleActive = true;
        rt.grappleTarget = {targetOrigin[0], targetOrigin[1], targetOrigin[2]};
        rt.grappleSpeed = clampedSpeed;
        rt.grappleMaxTimeMs = clampedMaxMs;
        rt.grappleElapsedMs = 0;
    };
    initGrapple(st.serverRuntime[static_cast<std::size_t>(clientNum)]);
    initGrapple(st.clientRuntime[static_cast<std::size_t>(clientNum)]);
    st.RefreshActiveFlagLocked();
    return true;
}

bool StopGrapple(int clientNum) {
    if (clientNum < 0 || clientNum >= static_cast<int>(kMaxClients)) return false;

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto clearGrapple = [](ClientDomainRuntime& rt) {
        rt.grappleActive = false;
        rt.grappleElapsedMs = 0;
    };
    clearGrapple(st.serverRuntime[static_cast<std::size_t>(clientNum)]);
    clearGrapple(st.clientRuntime[static_cast<std::size_t>(clientNum)]);
    st.RefreshActiveFlagLocked();
    return true;
}

bool IsGrappleActive(bool isClient, int clientNum) {
    if (clientNum < 0 || clientNum >= static_cast<int>(kMaxClients)) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto& rt = isClient
        ? st.clientRuntime[static_cast<std::size_t>(clientNum)]
        : st.serverRuntime[static_cast<std::size_t>(clientNum)];
    return rt.grappleActive;
}

bool ApplyDash(int clientNum, const float dir[3], float speed, int durationMs) {
    if (clientNum < 0 || clientNum >= static_cast<int>(kMaxClients)) return false;
    if (!IsFiniteVec3(dir) || !std::isfinite(speed)) return false;

    const float xyLen = std::hypot(dir[0], dir[1]);
    if (xyLen < 1e-4f) return false;

    const float nx = dir[0] / xyLen;
    const float ny = dir[1] / xyLen;
    const float clampedSpeed = ClampF(speed, 50.0f, 3000.0f);
    const int clampedDurMs = ClampI(durationMs, 20, 5000);

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto initDash = [&](ClientDomainRuntime& rt) {
        rt.dashActive = true;
        rt.dashDir = {nx, ny};
        rt.dashSpeed = clampedSpeed;
        rt.dashRemainingMs = clampedDurMs;
    };
    initDash(st.serverRuntime[static_cast<std::size_t>(clientNum)]);
    initDash(st.clientRuntime[static_cast<std::size_t>(clientNum)]);
    st.RefreshActiveFlagLocked();
    return true;
}

bool ApplyImpulse(int clientNum, const float vec[3]) {
    if (clientNum < 0 || clientNum >= static_cast<int>(kMaxClients)) return false;
    if (!IsFiniteVec3(vec)) return false;

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto addImp = [&](ClientDomainRuntime& rt) {
        rt.pendingImpulse[0] += vec[0];
        rt.pendingImpulse[1] += vec[1];
        rt.pendingImpulse[2] += vec[2];
        rt.hasPendingImpulse = true;
    };
    addImp(st.serverRuntime[static_cast<std::size_t>(clientNum)]);
    addImp(st.clientRuntime[static_cast<std::size_t>(clientNum)]);
    st.RefreshActiveFlagLocked();
    return true;
}

bool AddPhysicsZone(const PhysicsZone& zone) {
    if (!IsFiniteVec3(zone.mins.data()) || !IsFiniteVec3(zone.maxs.data()) ||
        !IsFiniteVec3(zone.launchVec.data())) {
        return false;
    }

    PhysicsZone normalized = zone;
    for (int i = 0; i < 3; ++i) {
        if (normalized.mins[static_cast<std::size_t>(i)] > normalized.maxs[static_cast<std::size_t>(i)]) {
            std::swap(normalized.mins[static_cast<std::size_t>(i)],
                      normalized.maxs[static_cast<std::size_t>(i)]);
        }
    }
    normalized.gravityScale = ClampF(normalized.gravityScale, 0.0f, 10.0f);
    normalized.frictionScale = ClampF(normalized.frictionScale, 0.0f, 10.0f);
    normalized.speedScale = ClampF(normalized.speedScale, 0.05f, 10.0f);

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    for (auto& existing : st.zones) {
        if (existing.id == normalized.id) {
            existing = normalized;
            st.RefreshActiveFlagLocked();
            return true;
        }
    }
    if (st.zones.size() >= kMaxPhysicsZones) {
        return false;
    }
    st.zones.push_back(normalized);
    st.RefreshActiveFlagLocked();
    return true;
}

bool AddPhysicsZone(int id, const float mins[3], const float maxs[3],
                    float gravityScale, float frictionScale, float speedScale,
                    const float launchVec[3], bool continuousLaunch) {
    if (!IsFiniteVec3(mins) || !IsFiniteVec3(maxs)) return false;
    if (launchVec && !IsFiniteVec3(launchVec)) return false;

    PhysicsZone z{};
    z.id = id;
    z.mins = {mins[0], mins[1], mins[2]};
    z.maxs = {maxs[0], maxs[1], maxs[2]};
    z.gravityScale = gravityScale;
    z.frictionScale = frictionScale;
    z.speedScale = speedScale;
    if (launchVec) {
        z.launchVec = {launchVec[0], launchVec[1], launchVec[2]};
    }
    z.continuousLaunch = continuousLaunch;
    return AddPhysicsZone(z);
}

bool RemovePhysicsZone(int id) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto oldSize = st.zones.size();
    st.zones.erase(
        std::remove_if(st.zones.begin(), st.zones.end(),
                       [id](const PhysicsZone& z) { return z.id == id; }),
        st.zones.end());
    if (st.zones.size() == oldSize) {
        return false;
    }
    auto eraseId = [id](std::vector<int>& vec) {
        vec.erase(std::remove(vec.begin(), vec.end(), id), vec.end());
    };
    for (std::size_t i = 0; i < kMaxClients; ++i) {
        eraseId(st.serverRuntime[i].insideZoneIds);
        eraseId(st.clientRuntime[i].insideZoneIds);
    }
    st.RefreshActiveFlagLocked();
    return true;
}

void ClearPhysicsZones() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.zones.clear();
    for (std::size_t i = 0; i < kMaxClients; ++i) {
        st.serverRuntime[i].insideZoneIds.clear();
        st.clientRuntime[i].insideZoneIds.clear();
    }
    st.RefreshActiveFlagLocked();
}

std::size_t GetPhysicsZoneCount() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    return st.zones.size();
}

int ComputeStepMsec(bool isClient, int clientNum, int cmdServerTime, int oldCmdServerTime) {
    if (clientNum < 0 || clientNum >= static_cast<int>(kMaxClients)) {
        return 20;
    }
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& rt = isClient
        ? st.clientRuntime[static_cast<std::size_t>(clientNum)]
        : st.serverRuntime[static_cast<std::size_t>(clientNum)];

    int msec = 0;
    if (rt.hasLastCmdServerTime) {
        const std::int64_t delta = static_cast<std::int64_t>(cmdServerTime) -
                                   static_cast<std::int64_t>(rt.lastCmdServerTime);
        if (delta >= 1 && delta <= 200) {
            msec = static_cast<int>(delta);
        }
    }
    if (msec == 0) {
        const std::int64_t delta = static_cast<std::int64_t>(cmdServerTime) -
                                   static_cast<std::int64_t>(oldCmdServerTime);
        if (delta >= 1 && delta <= 200) {
            msec = static_cast<int>(delta);
        } else {
            msec = 20;
        }
    }
    rt.lastCmdServerTime = cmdServerTime;
    rt.hasLastCmdServerTime = true;
    return msec;
}

void StepPmoveV2(bool isClient, int clientNum, PmoveV2Input& io, PmoveV2Events& outEvents) {
    outEvents = PmoveV2Events{};

    if (!IsAnyFeatureActive()) {
        return;
    }
    if (clientNum < 0 || clientNum >= static_cast<int>(kMaxClients)) {
        return;
    }

    int msec = io.msec;
    float frametime = std::isfinite(io.frametime) ? io.frametime : 0.0f;
    if (frametime <= 0.0f && msec > 0) {
        msec = ClampI(msec, 0, 200);
        frametime = static_cast<float>(msec) * 0.001f;
    } else if (msec <= 0 && frametime > 0.0f) {
        frametime = ClampF(frametime, 0.0f, 0.2f);
        msec = static_cast<int>(std::lround(frametime * 1000.0f));
    }
    msec = ClampI(msec, 0, 200);
    frametime = ClampF(frametime, 0.0f, 0.2f);
    const float gravity = (std::isfinite(io.gravity) && io.gravity > 0.0f) ? io.gravity : 800.0f;
    const float baseSpeed = (std::isfinite(io.speed) && io.speed > 0.0f) ? io.speed : 190.0f;

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);

    auto& rt = isClient
        ? st.clientRuntime[static_cast<std::size_t>(clientNum)]
        : st.serverRuntime[static_cast<std::size_t>(clientNum)];

    const bool jumpPressed = io.jumpHeld && !rt.prevJumpHeld;
    const bool movingForward = io.forwardHeld || (io.forwardMove > 16);
    bool stateMayHaveDeactivated = false;

    // -------------------------------------------------------------------------
    // 1. Physics Volumes (AABB)
    // -------------------------------------------------------------------------
    if (!st.zones.empty()) {
        std::vector<int> currentInside;
        bool inAny = false;
        int firstId = 0;
        float gravScale = 1.0f;
        float fricScale = 1.0f;
        float spdScale = 1.0f;
        float launchAdd[3]{0.0f, 0.0f, 0.0f};

        for (const auto& z : st.zones) {
            if (io.origin[0] >= z.mins[0] && io.origin[0] <= z.maxs[0] &&
                io.origin[1] >= z.mins[1] && io.origin[1] <= z.maxs[1] &&
                io.origin[2] >= z.mins[2] && io.origin[2] <= z.maxs[2]) {
                if (!inAny) {
                    inAny = true;
                    firstId = z.id;
                }
                currentInside.push_back(z.id);
                gravScale *= z.gravityScale;
                fricScale *= z.frictionScale;
                spdScale *= z.speedScale;

                const bool hasLaunch =
                    (z.launchVec[0] != 0.0f || z.launchVec[1] != 0.0f || z.launchVec[2] != 0.0f);
                if (hasLaunch) {
                    if (z.continuousLaunch) {
                        launchAdd[0] += z.launchVec[0] * frametime;
                        launchAdd[1] += z.launchVec[1] * frametime;
                        launchAdd[2] += z.launchVec[2] * frametime;
                    } else if (!ContainsZoneId(rt.insideZoneIds, z.id)) {
                        launchAdd[0] += z.launchVec[0];
                        launchAdd[1] += z.launchVec[1];
                        launchAdd[2] += z.launchVec[2];
                    }
                }
            }
        }

        rt.insideZoneIds = std::move(currentInside);

        if (inAny) {
            gravScale = ClampF(gravScale, 0.0f, 100.0f);
            fricScale = ClampF(fricScale, 0.0f, 100.0f);
            spdScale = ClampF(spdScale, 0.05f, 100.0f);
            outEvents.inPhysicsZone = true;
            outEvents.physicsZoneId = firstId;
            outEvents.effectiveGravityScale = gravScale;
            outEvents.effectiveFrictionScale = fricScale;
            outEvents.effectiveSpeedScale = spdScale;

            if (!io.onGround && std::fabs(gravScale - 1.0f) > 0.001f) {
                io.velocity[2] += gravity * (1.0f - gravScale) * frametime;
            }

            if (std::fabs(spdScale - 1.0f) > 0.001f) {
                const float horizSpd = std::hypot(io.velocity[0], io.velocity[1]);
                if (horizSpd > 1.0f) {
                    const float targetMax = baseSpeed * spdScale;
                    if (spdScale > 1.0f && horizSpd < targetMax) {
                        const float newSpd = (std::min)(targetMax, horizSpd * spdScale);
                        const float ratio = newSpd / horizSpd;
                        io.velocity[0] *= ratio;
                        io.velocity[1] *= ratio;
                    } else if (spdScale < 1.0f && horizSpd > targetMax) {
                        const float newSpd = (std::max)(targetMax, horizSpd * spdScale);
                        const float ratio = newSpd / horizSpd;
                        io.velocity[0] *= ratio;
                        io.velocity[1] *= ratio;
                    }
                }
            }

            if (io.onGround && io.hasPrevVelocity && std::fabs(fricScale - 1.0f) > 0.001f) {
                const float prevSpd = std::hypot(io.prevVelocity[0], io.prevVelocity[1]);
                const float curSpd = std::hypot(io.velocity[0], io.velocity[1]);
                if (prevSpd > 10.0f && curSpd < prevSpd) {
                    const float lost = prevSpd - curSpd;
                    const float targetSpd = (std::max)(0.0f, prevSpd - lost * fricScale);
                    const float ratio = (curSpd > 0.1f) ? (targetSpd / curSpd) : 0.0f;
                    io.velocity[0] *= ratio;
                    io.velocity[1] *= ratio;
                }
            }

            if (launchAdd[0] != 0.0f || launchAdd[1] != 0.0f || launchAdd[2] != 0.0f) {
                io.velocity[0] += launchAdd[0];
                io.velocity[1] += launchAdd[1];
                io.velocity[2] += launchAdd[2];
            }

            if (!isClient) {
                st.zoneTicks.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    } else if (!rt.insideZoneIds.empty()) {
        rt.insideZoneIds.clear();
    }

    // -------------------------------------------------------------------------
    // 2. Grappling Hook / Zip-Pull
    // -------------------------------------------------------------------------
    if (rt.grappleActive) {
        const float dx = rt.grappleTarget[0] - io.origin[0];
        const float dy = rt.grappleTarget[1] - io.origin[1];
        const float dz = rt.grappleTarget[2] - io.origin[2];
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);

        if (dist <= kGrappleStopRadius || rt.grappleElapsedMs >= rt.grappleMaxTimeMs || jumpPressed) {
            rt.grappleActive = false;
            rt.grappleElapsedMs = 0;
            outEvents.grappleActive = false;
            outEvents.grappleStopped = true;
            stateMayHaveDeactivated = true;
        } else {
            const float invDist = 1.0f / dist;
            io.velocity[0] = dx * invDist * rt.grappleSpeed;
            io.velocity[1] = dy * invDist * rt.grappleSpeed;
            io.velocity[2] = dz * invDist * rt.grappleSpeed;
            rt.grappleElapsedMs += msec;
            outEvents.grappleActive = true;
            if (!isClient) {
                st.grappleTicks.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    }

    // -------------------------------------------------------------------------
    // 3. Directional Dash
    // -------------------------------------------------------------------------
    if (rt.dashActive && !outEvents.grappleActive) {
        if (rt.dashRemainingMs <= 0) {
            rt.dashActive = false;
            stateMayHaveDeactivated = true;
        } else {
            io.velocity[0] = rt.dashDir[0] * rt.dashSpeed;
            io.velocity[1] = rt.dashDir[1] * rt.dashSpeed;
            rt.dashRemainingMs -= msec;
            outEvents.dashActive = true;
            if (!isClient) {
                st.dashTicks.fetch_add(1u, std::memory_order_relaxed);
            }
            if (rt.dashRemainingMs <= 0) {
                rt.dashActive = false;
                rt.dashRemainingMs = 0;
                stateMayHaveDeactivated = true;
            }
        }
    }

    // -------------------------------------------------------------------------
    // 4. Wallrunning
    // -------------------------------------------------------------------------
    if (rt.wallrunCooldownMs > 0) {
        rt.wallrunCooldownMs = (std::max)(0, rt.wallrunCooldownMs - msec);
    }
    if (io.onGround) {
        rt.wallrunCooldownMs = 0;
        rt.wallrunElapsedMs = 0;
    }

    const bool canWallrun =
        st.wallrun.enabled &&
        !io.onGround &&
        !outEvents.grappleActive &&
        ((io.pmFlags & 0x0Cu) == 0u) &&
        movingForward &&
        rt.wallrunCooldownMs == 0 &&
        (rt.wallrunElapsedMs < st.wallrun.maxDurationMs) &&
        (io.traceFn != nullptr);

    int detectedSide = 0;
    WallTraceResult detectedTrace{};

    if (canWallrun) {
        const float yawRad = io.viewangles[1] * kDegToRad;
        const float fwdX = std::cos(yawRad);
        const float fwdY = std::sin(yawRad);
        const float rightX = fwdY;
        const float rightY = -fwdX;

        const float start[3] = {
            io.origin[0],
            io.origin[1],
            io.origin[2] + kWallrunTraceHeightOffset
        };
        const float endRight[3] = {
            start[0] + rightX * kWallrunTraceDist,
            start[1] + rightY * kWallrunTraceDist,
            start[2]
        };
        const float endLeft[3] = {
            start[0] - rightX * kWallrunTraceDist,
            start[1] - rightY * kWallrunTraceDist,
            start[2]
        };

        auto tryRight = [&]() -> WallTraceResult {
            return io.traceFn(io.traceUserData, start, endRight);
        };
        auto tryLeft = [&]() -> WallTraceResult {
            return io.traceFn(io.traceUserData, start, endLeft);
        };

        if (rt.wallrunning && rt.wallSide != 0) {
            const WallTraceResult pref = (rt.wallSide > 0) ? tryRight() : tryLeft();
            if (IsValidWallHit(pref)) {
                detectedSide = rt.wallSide;
                detectedTrace = pref;
            }
        }
        if (detectedSide == 0) {
            const WallTraceResult rightRes = tryRight();
            const WallTraceResult leftRes = tryLeft();
            const bool rightOk = IsValidWallHit(rightRes);
            const bool leftOk = IsValidWallHit(leftRes);
            if (rightOk && (!leftOk || rightRes.fraction <= leftRes.fraction)) {
                detectedSide = +1;
                detectedTrace = rightRes;
            } else if (leftOk) {
                detectedSide = -1;
                detectedTrace = leftRes;
            }
        }
    }

    if (detectedSide != 0) {
        const float yawRad = io.viewangles[1] * kDegToRad;
        const float fwdX = std::cos(yawRad);
        const float fwdY = std::sin(yawRad);

        const float nXY = std::hypot(detectedTrace.normal[0], detectedTrace.normal[1]);
        const float nx = (nXY > 1e-5f) ? (detectedTrace.normal[0] / nXY) : 0.0f;
        const float ny = (nXY > 1e-5f) ? (detectedTrace.normal[1] / nXY) : 0.0f;

        // Project player forward onto the wall plane
        const float dotFwdN = fwdX * nx + fwdY * ny;
        float tanX = fwdX - dotFwdN * nx;
        float tanY = fwdY - dotFwdN * ny;
        const float tanLen = std::hypot(tanX, tanY);
        if (tanLen > 1e-4f) {
            tanX /= tanLen;
            tanY /= tanLen;
        } else {
            tanX = fwdX;
            tanY = fwdY;
        }

        if (rt.wallrunning && jumpPressed) {
            // Wall-jump launch away from wall + upward impulse
            io.velocity[0] = tanX * st.wallrun.speed + nx * st.wallrun.wallJumpKickSpeed;
            io.velocity[1] = tanY * st.wallrun.speed + ny * st.wallrun.wallJumpKickSpeed;
            io.velocity[2] = st.wallrun.wallJumpUpSpeed;

            outEvents.wallJumped = true;
            outEvents.wallrunEnded = true;
            outEvents.wallrunning = false;
            outEvents.wallSide = rt.wallSide;
            outEvents.wallNormal[0] = nx;
            outEvents.wallNormal[1] = ny;
            outEvents.wallNormal[2] = detectedTrace.normal[2];
            outEvents.desiredRollDeg = 0.0f;

            rt.wallrunning = false;
            rt.wallSide = 0;
            rt.wallrunElapsedMs = 0;
            rt.wallrunCooldownMs = kWallJumpCooldownMs;
            rt.desiredRollDeg = 0.0f;
            stateMayHaveDeactivated = true;
        } else {
            if (!rt.wallrunning) {
                rt.wallrunning = true;
                rt.wallrunElapsedMs = 0;
                outEvents.wallrunStarted = true;
                if (!isClient) {
                    st.wallrunStarts.fetch_add(1u, std::memory_order_relaxed);
                }
            }
            rt.wallSide = detectedSide;
            rt.wallNormal = {nx, ny, detectedTrace.normal[2]};
            rt.wallrunElapsedMs += msec;

            if (!outEvents.dashActive) {
                io.velocity[0] = tanX * st.wallrun.speed;
                io.velocity[1] = tanY * st.wallrun.speed;
            }

            // Reduce gravity and clamp downward velocity
            io.velocity[2] += gravity * (1.0f - st.wallrun.gravityScale) * frametime;
            if (io.velocity[2] < kWallrunMaxDownVel) {
                io.velocity[2] = kWallrunMaxDownVel;
            }

            const float roll = (detectedSide > 0) ? st.wallrun.tiltDeg : -st.wallrun.tiltDeg;
            rt.desiredRollDeg = roll;

            outEvents.wallrunning = true;
            outEvents.wallSide = detectedSide;
            outEvents.wallNormal[0] = nx;
            outEvents.wallNormal[1] = ny;
            outEvents.wallNormal[2] = detectedTrace.normal[2];
            outEvents.desiredRollDeg = roll;
        }
    } else if (rt.wallrunning) {
        outEvents.wallrunEnded = true;
        outEvents.wallrunning = false;
        outEvents.wallSide = rt.wallSide;
        outEvents.wallNormal[0] = rt.wallNormal[0];
        outEvents.wallNormal[1] = rt.wallNormal[1];
        outEvents.wallNormal[2] = rt.wallNormal[2];
        outEvents.desiredRollDeg = 0.0f;

        rt.wallrunning = false;
        rt.wallSide = 0;
        rt.wallrunElapsedMs = 0;
        rt.desiredRollDeg = 0.0f;
        stateMayHaveDeactivated = true;
    }

    // -------------------------------------------------------------------------
    // 5. Exo-Jump / Jetpack Boost
    // -------------------------------------------------------------------------
    if (st.jetpack.enabled) {
        if (io.onGround) {
            rt.jetpackFuel = (std::min)(st.jetpack.maxFuel,
                                        rt.jetpackFuel + st.jetpack.rechargeRatePerSec * frametime);
        } else if (io.jumpHeld && rt.jetpackFuel > 0.0f &&
                   !outEvents.wallrunning && !outEvents.grappleActive && !outEvents.wallJumped) {
            const float burn = st.jetpack.burnRatePerSec * frametime;
            float frac = 1.0f;
            if (burn > 0.0f && rt.jetpackFuel < burn) {
                frac = rt.jetpackFuel / burn;
                rt.jetpackFuel = 0.0f;
            } else {
                rt.jetpackFuel = (std::max)(0.0f, rt.jetpackFuel - burn);
            }
            io.velocity[2] += st.jetpack.thrustAccel * frametime * frac;
            outEvents.jetpackThrusting = true;
            if (!isClient) {
                st.jetpackTicks.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        outEvents.jetpackFuel = rt.jetpackFuel;
    }

    // -------------------------------------------------------------------------
    // 6. One-Shot Impulse (consumed on next PmoveSingle tick)
    // -------------------------------------------------------------------------
    if (rt.hasPendingImpulse) {
        io.velocity[0] += rt.pendingImpulse[0];
        io.velocity[1] += rt.pendingImpulse[1];
        io.velocity[2] += rt.pendingImpulse[2];
        rt.pendingImpulse = {0.0f, 0.0f, 0.0f};
        rt.hasPendingImpulse = false;
        outEvents.impulseApplied = true;
        if (!isClient) {
            st.impulseApplied.fetch_add(1u, std::memory_order_relaxed);
        }
        stateMayHaveDeactivated = true;
    }

    rt.prevJumpHeld = io.jumpHeld;

    if (stateMayHaveDeactivated) {
        st.RefreshActiveFlagLocked();
    }
}

PmoveV2Stats GetStats() noexcept {
    auto& st = State();
    PmoveV2Stats s{};
    s.wallrun_starts = st.wallrunStarts.load(std::memory_order_relaxed);
    s.grapple_ticks = st.grappleTicks.load(std::memory_order_relaxed);
    s.dash_ticks = st.dashTicks.load(std::memory_order_relaxed);
    s.impulse_applied = st.impulseApplied.load(std::memory_order_relaxed);
    s.jetpack_ticks = st.jetpackTicks.load(std::memory_order_relaxed);
    s.zone_ticks = st.zoneTicks.load(std::memory_order_relaxed);
    return s;
}

std::uint32_t AddWallrunListener(bool isStart, int inst, std::uint32_t funcHandle) {
    if (funcHandle == 0u) return 0u;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.listenerMutex);
    const std::uint32_t id = st.nextListenerId++;
    WallrunListener l{id, inst, funcHandle};
    if (isStart) {
        st.wallrunStartListeners.push_back(l);
    } else {
        st.wallrunEndListeners.push_back(l);
    }
    st.RefreshListenerFlagsLocked();
    return id;
}

bool RemoveWallrunListener(std::uint32_t id) {
    if (id == 0u) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.listenerMutex);
    auto eraseFrom = [id](std::vector<WallrunListener>& vec) -> bool {
        const auto old = vec.size();
        vec.erase(std::remove_if(vec.begin(), vec.end(),
                                 [id](const WallrunListener& l) { return l.id == id; }),
                  vec.end());
        return vec.size() != old;
    };
    const bool removed = eraseFrom(st.wallrunStartListeners) || eraseFrom(st.wallrunEndListeners);
    if (removed) {
        st.RefreshListenerFlagsLocked();
    }
    return removed;
}

bool HasWallrunListeners(bool isStart) noexcept {
    auto& st = State();
    return isStart
        ? st.hasWallrunStartListeners.load(std::memory_order_acquire)
        : st.hasWallrunEndListeners.load(std::memory_order_acquire);
}

std::vector<WallrunListener> SnapshotWallrunListeners(bool isStart) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.listenerMutex);
    return isStart ? st.wallrunStartListeners : st.wallrunEndListeners;
}

void ClearWallrunListenersForInstance(int inst) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.listenerMutex);
    auto eraseInst = [inst](std::vector<WallrunListener>& vec) {
        vec.erase(std::remove_if(vec.begin(), vec.end(),
                                 [inst](const WallrunListener& l) { return l.inst == inst; }),
                  vec.end());
    };
    eraseInst(st.wallrunStartListeners);
    eraseInst(st.wallrunEndListeners);
    st.RefreshListenerFlagsLocked();
}

void ResetAll() {
    auto& st = State();
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        st.wallrun = WallrunConfig{};
        st.jetpack = JetpackConfig{};
        st.zones.clear();
        for (std::size_t i = 0; i < kMaxClients; ++i) {
            st.serverRuntime[i] = ClientDomainRuntime{};
            st.clientRuntime[i] = ClientDomainRuntime{};
        }
        st.wallrunStarts.store(0u, std::memory_order_relaxed);
        st.grappleTicks.store(0u, std::memory_order_relaxed);
        st.dashTicks.store(0u, std::memory_order_relaxed);
        st.impulseApplied.store(0u, std::memory_order_relaxed);
        st.jetpackTicks.store(0u, std::memory_order_relaxed);
        st.zoneTicks.store(0u, std::memory_order_relaxed);
        st.RefreshActiveFlagLocked();
    }
    {
        std::lock_guard<std::mutex> lock(st.listenerMutex);
        st.wallrunStartListeners.clear();
        st.wallrunEndListeners.clear();
        st.RefreshListenerFlagsLocked();
    }
}

} // namespace se::pmove_v2
