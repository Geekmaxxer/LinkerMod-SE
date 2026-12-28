#include "se_projectile_v2.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace se::proj_v2 {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kMaxStepDtSec = 1.0f;
constexpr std::size_t kWeaponEventCount = static_cast<std::size_t>(WeaponEventKind::Count);

bool IsValidEntNum(int entNum) {
    return entNum >= 0 && static_cast<std::size_t>(entNum) < kMaxEntities;
}

bool IsFiniteVec3(const float v[3]) {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

float ClampFloat(float v, float lo, float hi) {
    if (!std::isfinite(v)) return lo;
    return (std::max)(lo, (std::min)(hi, v));
}

int ClampInt(int v, int lo, int hi) {
    return (std::max)(lo, (std::min)(hi, v));
}

float Dot3(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

void Cross3(const float a[3], const float b[3], float out[3]) {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

float Length3(const float v[3]) {
    return std::hypot(v[0], v[1], v[2]);
}

bool Normalize3(const float in[3], float out[3]) {
    const float len = Length3(in);
    if (!std::isfinite(len) || len <= 1e-6f) {
        out[0] = 0.0f;
        out[1] = 0.0f;
        out[2] = 1.0f;
        return false;
    }
    const float inv = 1.0f / len;
    out[0] = in[0] * inv;
    out[1] = in[1] * inv;
    out[2] = in[2] * inv;
    return true;
}

// =========================================================================
// Internal State & Lock-Free Atomic Counters
// =========================================================================

std::mutex g_projMutex;
std::unordered_map<int, ProjectileRecord> g_projectiles;
std::atomic<std::uint32_t> g_activeProjectileCount{0u};

std::mutex g_aiSpeedMutex;
std::unordered_map<int, float> g_aiSpeedScales;
std::atomic<std::uint32_t> g_activeAiSpeedScaleCount{0u};

std::mutex g_weaponEventsMutex;
std::array<std::vector<WeaponEventListener>, kWeaponEventCount> g_weaponListeners{};
std::array<std::atomic<std::uint32_t>, kWeaponEventCount> g_weaponListenerCounts{};
std::atomic<std::uint32_t> g_totalWeaponListenerCount{0u};
std::uint32_t g_nextWeaponListenerHandle = 1u;

bool IsValidEventKind(WeaponEventKind kind) {
    return static_cast<std::size_t>(kind) < kWeaponEventCount;
}

void RefreshWeaponEventCountersLocked() {
    std::uint32_t total = 0u;
    for (std::size_t i = 0u; i < kWeaponEventCount; ++i) {
        const auto c = static_cast<std::uint32_t>(g_weaponListeners[i].size());
        g_weaponListenerCounts[i].store(c, std::memory_order_release);
        total += c;
    }
    g_totalWeaponListenerCount.store(total, std::memory_order_release);
}

} // namespace

// =========================================================================
// 1. Custom Projectile Behavior v2
// =========================================================================

bool HasActiveProjectiles() {
    return g_activeProjectileCount.load(std::memory_order_acquire) != 0u;
}

std::uint32_t ActiveProjectileCount() {
    return g_activeProjectileCount.load(std::memory_order_acquire);
}

ProjectileBehaviorSpec SanitizeBehaviorSpec(const ProjectileBehaviorSpec& raw) {
    ProjectileBehaviorSpec s = raw;
    s.gravityScale = std::isfinite(raw.gravityScale)
        ? ClampFloat(raw.gravityScale, kMinGravityScale, kMaxGravityScale)
        : 1.0f;
    s.bounceCount = ClampInt(raw.bounceCount, 0, kMaxBounceCount);
    s.restitution = std::isfinite(raw.restitution)
        ? ClampFloat(raw.restitution, kMinRestitution, kMaxRestitution)
        : 0.75f;
    s.homingTargetEnt = IsValidEntNum(raw.homingTargetEnt) ? raw.homingTargetEnt : -1;
    s.homingTurnRateDeg = std::isfinite(raw.homingTurnRateDeg)
        ? ClampFloat(raw.homingTurnRateDeg, 0.0f, kMaxHomingTurnRateDeg)
        : 0.0f;
    s.pierceCount = ClampInt(raw.pierceCount, 0, kMaxPierceCount);
    s.proxRadius = std::isfinite(raw.proxRadius)
        ? ClampFloat(raw.proxRadius, 0.0f, kMaxProxRadius)
        : 0.0f;
    s.clusterCount = ClampInt(raw.clusterCount, 0, 16);
    for (int i = 0; i < 3; ++i) {
        s.lightRgb[i] = std::isfinite(raw.lightRgb[i])
            ? ClampFloat(raw.lightRgb[i], 0.0f, 4.0f)
            : 0.0f;
    }
    s.lightRadius = std::isfinite(raw.lightRadius)
        ? ClampFloat(raw.lightRadius, 0.0f, kMaxLightRadius)
        : 0.0f;
    s.baseGravity = (std::isfinite(raw.baseGravity) && raw.baseGravity >= 0.0f)
        ? ClampFloat(raw.baseGravity, 0.0f, 4000.0f)
        : kDefaultBaseGravity;
    return s;
}

bool SetProjectileBehavior(int entNum, const ProjectileBehaviorSpec& spec) {
    if (!IsValidEntNum(entNum)) return false;

    const ProjectileBehaviorSpec clean = SanitizeBehaviorSpec(spec);
    ProjectileRecord rec{};
    rec.entNum = entNum;
    rec.spec = clean;
    rec.bouncesRemaining = clean.bounceCount;
    rec.piercesRemaining = clean.pierceCount;
    rec.bouncesPerformed = 0;
    rec.piercesPerformed = 0;
    rec.detonated = false;

    std::lock_guard<std::mutex> lock(g_projMutex);
    g_projectiles[entNum] = std::move(rec);
    g_activeProjectileCount.store(static_cast<std::uint32_t>(g_projectiles.size()),
                                  std::memory_order_release);
    return true;
}

bool TryGetProjectileBehavior(int entNum, ProjectileRecord& outRecord) {
    if (!IsValidEntNum(entNum) || !HasActiveProjectiles()) return false;
    std::lock_guard<std::mutex> lock(g_projMutex);
    const auto it = g_projectiles.find(entNum);
    if (it == g_projectiles.end()) return false;
    outRecord = it->second;
    return true;
}

bool RemoveProjectile(int entNum) {
    if (!IsValidEntNum(entNum) || !HasActiveProjectiles()) return false;
    std::lock_guard<std::mutex> lock(g_projMutex);
    const std::size_t erased = g_projectiles.erase(entNum);
    if (erased > 0u) {
        g_activeProjectileCount.store(static_cast<std::uint32_t>(g_projectiles.size()),
                                      std::memory_order_release);
        return true;
    }
    return false;
}

std::vector<int> SnapshotActiveProjectileEntNums() {
    std::vector<int> out;
    if (!HasActiveProjectiles()) return out;
    std::lock_guard<std::mutex> lock(g_projMutex);
    out.reserve(g_projectiles.size());
    for (const auto& kv : g_projectiles) {
        if (!kv.second.detonated) {
            out.push_back(kv.first);
        }
    }
    return out;
}

void ClearAllProjectiles() {
    std::lock_guard<std::mutex> lock(g_projMutex);
    g_projectiles.clear();
    g_activeProjectileCount.store(0u, std::memory_order_release);
}

bool StepProjectile(int entNum,
                    const float pos[3],
                    const float vel[3],
                    bool targetPosValid,
                    const float targetPos[3],
                    float dtSec,
                    const ProjectileTraceFn& traceFn,
                    StepResult& out) {
    out = StepResult{};
    if (!IsValidEntNum(entNum) || !IsFiniteVec3(pos) || !IsFiniteVec3(vel) ||
        !std::isfinite(dtSec) || dtSec <= 0.0f) {
        return false;
    }
    const float stepDt = (std::min)(dtSec, kMaxStepDtSec);
    if (targetPosValid && !IsFiniteVec3(targetPos)) {
        targetPosValid = false;
    }
    if (!HasActiveProjectiles()) {
        return false;
    }

    ProjectileRecord rec{};
    {
        std::lock_guard<std::mutex> lock(g_projMutex);
        const auto it = g_projectiles.find(entNum);
        if (it == g_projectiles.end() || it->second.detonated) {
            return false;
        }
        rec = it->second;
    }

    float curPos[3]{pos[0], pos[1], pos[2]};
    float curVel[3]{vel[0], vel[1], vel[2]};

    // 1. Custom gravity integration
    curVel[2] -= rec.spec.baseGravity * rec.spec.gravityScale * stepDt;
    if (!IsFiniteVec3(curVel)) {
        return false;
    }

    // 2. Smooth homing steering toward targetPos at homingTurnRateDeg
    if (targetPosValid && rec.spec.homingTurnRateDeg > 0.0f) {
        const float toTarget[3]{
            targetPos[0] - curPos[0],
            targetPos[1] - curPos[1],
            targetPos[2] - curPos[2]
        };
        const float distToTarget = Length3(toTarget);
        const float speed = Length3(curVel);
        if (std::isfinite(distToTarget) && distToTarget > 1e-4f &&
            std::isfinite(speed) && speed > 1e-4f) {
            float curDir[3]{};
            float desDir[3]{};
            if (Normalize3(curVel, curDir) && Normalize3(toTarget, desDir)) {
                const float cosAngle = ClampFloat(Dot3(curDir, desDir), -1.0f, 1.0f);
                const float angleRad = std::acos(cosAngle);
                const float maxTurnRad = rec.spec.homingTurnRateDeg * (kPi / 180.0f) * stepDt;

                float newDir[3]{curDir[0], curDir[1], curDir[2]};
                if (angleRad <= maxTurnRad || angleRad <= 1e-5f) {
                    newDir[0] = desDir[0];
                    newDir[1] = desDir[1];
                    newDir[2] = desDir[2];
                } else {
                    float axis[3]{};
                    Cross3(curDir, desDir, axis);
                    if (Length3(axis) <= 1e-5f) {
                        // Antiparallel fallback: pick a stable orthogonal axis
                        const bool useZ = (std::fabs(curDir[2]) < 0.9f);
                        const float upRef[3]{useZ ? 0.0f : 1.0f, 0.0f, useZ ? 1.0f : 0.0f};
                        Cross3(curDir, upRef, axis);
                    }
                    Normalize3(axis, axis);

                    float axisCrossDir[3]{};
                    Cross3(axis, curDir, axisCrossDir);
                    const float c = std::cos(maxTurnRad);
                    const float s = std::sin(maxTurnRad);
                    const float rotated[3]{
                        curDir[0] * c + axisCrossDir[0] * s,
                        curDir[1] * c + axisCrossDir[1] * s,
                        curDir[2] * c + axisCrossDir[2] * s
                    };
                    Normalize3(rotated, newDir);
                }

                const float steeredVel[3]{
                    newDir[0] * speed,
                    newDir[1] * speed,
                    newDir[2] * speed
                };
                if (IsFiniteVec3(steeredVel)) {
                    curVel[0] = steeredVel[0];
                    curVel[1] = steeredVel[1];
                    curVel[2] = steeredVel[2];
                }
            }
        }
    }

    const float endPos[3]{
        curPos[0] + curVel[0] * stepDt,
        curPos[1] + curVel[1] * stepDt,
        curPos[2] + curVel[2] * stepDt
    };
    if (!IsFiniteVec3(endPos)) {
        return false;
    }

    // 3. Swept proximity trigger check (closest point on segment [curPos, endPos])
    if (targetPosValid && rec.spec.proxRadius > 0.0f) {
        const float seg[3]{
            endPos[0] - curPos[0],
            endPos[1] - curPos[1],
            endPos[2] - curPos[2]
        };
        const float segLenSq = Dot3(seg, seg);
        float t = 0.0f;
        if (std::isfinite(segLenSq) && segLenSq > 1e-6f) {
            const float toT[3]{
                targetPos[0] - curPos[0],
                targetPos[1] - curPos[1],
                targetPos[2] - curPos[2]
            };
            const float dotTS = Dot3(toT, seg);
            if (std::isfinite(dotTS)) {
                t = ClampFloat(dotTS / segLenSq, 0.0f, 1.0f);
            }
        }
        const float closest[3]{
            curPos[0] + seg[0] * t,
            curPos[1] + seg[1] * t,
            curPos[2] + seg[2] * t
        };
        const float diff[3]{
            closest[0] - targetPos[0],
            closest[1] - targetPos[1],
            closest[2] - targetPos[2]
        };
        const float dist = Length3(diff);
        if (IsFiniteVec3(closest) && std::isfinite(dist) && dist <= rec.spec.proxRadius) {
            out.valid = true;
            out.proxTriggered = true;
            out.shouldExplode = true;
            out.triggerCluster = rec.spec.hasClusterCallback;
            out.hitEntNum = rec.spec.homingTargetEnt;
            for (int i = 0; i < 3; ++i) {
                out.newPos[i] = closest[i];
                out.newVel[i] = curVel[i];
                out.hitPos[i] = closest[i];
            }
            if (!IsFiniteVec3(out.newPos) || !IsFiniteVec3(out.newVel)) {
                out = StepResult{};
                return false;
            }
            out.bouncesRemaining = rec.bouncesRemaining;
            out.piercesRemaining = rec.piercesRemaining;
            RemoveProjectile(entNum);
            return true;
        }
    }

    // 4. Trace sweep for pierce, bounce reflection, or detonation
    ProjectileTraceHit traceHit{};
    if (traceFn) {
        traceHit = traceFn(curPos, endPos, entNum);
    }

    if (traceHit.hit) {
        float norm[3]{0.0f, 0.0f, 1.0f};
        Normalize3(traceHit.normal, norm);
        const float frac = ClampFloat(traceHit.fraction, 0.0f, 1.0f);
        float impactPos[3]{
            traceHit.hitPos[0],
            traceHit.hitPos[1],
            traceHit.hitPos[2]
        };
        if (!IsFiniteVec3(impactPos)) {
            impactPos[0] = curPos[0] + (endPos[0] - curPos[0]) * frac;
            impactPos[1] = curPos[1] + (endPos[1] - curPos[1]) * frac;
            impactPos[2] = curPos[2] + (endPos[2] - curPos[2]) * frac;
        }
        if (!IsFiniteVec3(impactPos)) {
            out = StepResult{};
            return false;
        }

        out.hitEntNum = traceHit.hitEntNum;
        for (int i = 0; i < 3; ++i) {
            out.hitPos[i] = impactPos[i];
            out.hitNormal[i] = norm[i];
        }

        const bool isDynamicEntityHit = traceHit.hitEntity &&
                                        traceHit.hitEntNum >= 0 &&
                                        traceHit.hitEntNum < kWorldEntNumThreshold;

        if (isDynamicEntityHit && rec.piercesRemaining > 0) {
            // Pierce through dynamic entity while pierces remain
            const bool alreadyPierced = std::find(
                rec.piercedEntities.begin(),
                rec.piercedEntities.end(),
                traceHit.hitEntNum) != rec.piercedEntities.end();
            if (!alreadyPierced) {
                rec.piercedEntities.push_back(traceHit.hitEntNum);
                --rec.piercesRemaining;
                ++rec.piercesPerformed;
                out.pierced = true;
            }
            for (int i = 0; i < 3; ++i) {
                out.newPos[i] = endPos[i];
                out.newVel[i] = curVel[i];
            }
        } else if (rec.bouncesRemaining > 0) {
            // Exact specular reflection: v' = restitution * (v - 2 * dot(v, n) * n)
            const float vn = Dot3(curVel, norm);
            const float reflVel[3]{
                rec.spec.restitution * (curVel[0] - 2.0f * vn * norm[0]),
                rec.spec.restitution * (curVel[1] - 2.0f * vn * norm[1]),
                rec.spec.restitution * (curVel[2] - 2.0f * vn * norm[2])
            };
            const float remainDt = stepDt * (1.0f - frac);
            for (int i = 0; i < 3; ++i) {
                out.newVel[i] = reflVel[i];
                out.newPos[i] = impactPos[i] + norm[i] * 0.25f + reflVel[i] * remainDt;
            }
            --rec.bouncesRemaining;
            ++rec.bouncesPerformed;
            out.bounced = true;
        } else {
            // Detonate on impact (bounces exhausted)
            for (int i = 0; i < 3; ++i) {
                out.newPos[i] = impactPos[i];
                out.newVel[i] = curVel[i];
            }
            out.shouldExplode = true;
            out.triggerCluster = rec.spec.hasClusterCallback;
            rec.detonated = true;
        }
    } else {
        for (int i = 0; i < 3; ++i) {
            out.newPos[i] = endPos[i];
            out.newVel[i] = curVel[i];
        }
    }

    if (!IsFiniteVec3(out.newPos) || !IsFiniteVec3(out.newVel)) {
        out = StepResult{};
        return false;
    }

    out.valid = true;
    out.bouncesRemaining = rec.bouncesRemaining;
    out.piercesRemaining = rec.piercesRemaining;

    {
        std::lock_guard<std::mutex> lock(g_projMutex);
        if (rec.detonated) {
            g_projectiles.erase(entNum);
        } else {
            const auto it = g_projectiles.find(entNum);
            if (it != g_projectiles.end()) {
                it->second = std::move(rec);
            }
        }
        g_activeProjectileCount.store(static_cast<std::uint32_t>(g_projectiles.size()),
                                      std::memory_order_release);
    }

    return true;
}

// =========================================================================
// 2. Cryo / Sprint AI Speed Scale Registry
// =========================================================================

bool HasActiveAiSpeedScales() {
    return g_activeAiSpeedScaleCount.load(std::memory_order_acquire) != 0u;
}

std::uint32_t ActiveAiSpeedScaleCount() {
    return g_activeAiSpeedScaleCount.load(std::memory_order_acquire);
}

bool SetAiSpeedScale(int entNum, float scale, float* outClampedScale) {
    if (!IsValidEntNum(entNum) || !std::isfinite(scale)) {
        return false;
    }
    const float clamped = ClampFloat(scale, kMinAiSpeedScale, kMaxAiSpeedScale);
    if (outClampedScale) {
        *outClampedScale = clamped;
    }

    std::lock_guard<std::mutex> lock(g_aiSpeedMutex);
    g_aiSpeedScales[entNum] = clamped;
    g_activeAiSpeedScaleCount.store(static_cast<std::uint32_t>(g_aiSpeedScales.size()),
                                    std::memory_order_release);
    return true;
}

float GetAiSpeedScale(int entNum) {
    if (!IsValidEntNum(entNum) || !HasActiveAiSpeedScales()) {
        return 1.0f;
    }
    std::lock_guard<std::mutex> lock(g_aiSpeedMutex);
    const auto it = g_aiSpeedScales.find(entNum);
    return (it != g_aiSpeedScales.end()) ? it->second : 1.0f;
}

bool ClearAiSpeedScale(int entNum) {
    if (!IsValidEntNum(entNum) || !HasActiveAiSpeedScales()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_aiSpeedMutex);
    const std::size_t erased = g_aiSpeedScales.erase(entNum);
    if (erased > 0u) {
        g_activeAiSpeedScaleCount.store(static_cast<std::uint32_t>(g_aiSpeedScales.size()),
                                        std::memory_order_release);
        return true;
    }
    return false;
}

std::vector<std::pair<int, float>> SnapshotAiSpeedScales() {
    std::vector<std::pair<int, float>> out;
    if (!HasActiveAiSpeedScales()) return out;
    std::lock_guard<std::mutex> lock(g_aiSpeedMutex);
    out.reserve(g_aiSpeedScales.size());
    for (const auto& kv : g_aiSpeedScales) {
        out.emplace_back(kv.first, kv.second);
    }
    return out;
}

void ClearAllAiSpeedScales() {
    std::lock_guard<std::mutex> lock(g_aiSpeedMutex);
    g_aiSpeedScales.clear();
    g_activeAiSpeedScaleCount.store(0u, std::memory_order_release);
}

// =========================================================================
// 3. Complete Weapon Lifecycle Event Bus Registry
// =========================================================================

bool HasActiveWeaponLifecycleListeners() {
    return g_totalWeaponListenerCount.load(std::memory_order_acquire) != 0u;
}

bool HasWeaponLifecycleListeners(WeaponEventKind kind) {
    if (!IsValidEventKind(kind)) return false;
    return g_weaponListenerCounts[static_cast<std::size_t>(kind)].load(std::memory_order_acquire) != 0u;
}

std::uint32_t AddListener(WeaponEventKind kind, unsigned int funcHandle, int scriptInstance) {
    if (!IsValidEventKind(kind) || funcHandle == 0u) {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(g_weaponEventsMutex);
    const std::uint32_t handle = g_nextWeaponListenerHandle++;
    if (g_nextWeaponListenerHandle == 0u) {
        g_nextWeaponListenerHandle = 1u;
    }

    auto& vec = g_weaponListeners[static_cast<std::size_t>(kind)];
    vec.push_back(WeaponEventListener{handle, kind, funcHandle, scriptInstance});
    RefreshWeaponEventCountersLocked();
    return handle;
}

bool RemoveListener(std::uint32_t handle) {
    if (handle == 0u || !HasActiveWeaponLifecycleListeners()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_weaponEventsMutex);
    for (std::size_t i = 0u; i < kWeaponEventCount; ++i) {
        auto& vec = g_weaponListeners[i];
        const auto it = std::find_if(vec.begin(), vec.end(),
            [handle](const WeaponEventListener& l) { return l.handle == handle; });
        if (it != vec.end()) {
            vec.erase(it);
            RefreshWeaponEventCountersLocked();
            return true;
        }
    }
    return false;
}

std::size_t Count(WeaponEventKind kind) {
    if (!IsValidEventKind(kind)) return 0u;
    return static_cast<std::size_t>(
        g_weaponListenerCounts[static_cast<std::size_t>(kind)].load(std::memory_order_acquire));
}

std::size_t TotalListenerCount() {
    return static_cast<std::size_t>(
        g_totalWeaponListenerCount.load(std::memory_order_acquire));
}

std::vector<WeaponEventListener> SnapshotListeners(WeaponEventKind kind) {
    std::vector<WeaponEventListener> out;
    if (!IsValidEventKind(kind) || !HasWeaponLifecycleListeners(kind)) {
        return out;
    }
    std::lock_guard<std::mutex> lock(g_weaponEventsMutex);
    out = g_weaponListeners[static_cast<std::size_t>(kind)];
    return out;
}

void ClearListenersForInstance(int scriptInstance) {
    if (!HasActiveWeaponLifecycleListeners()) return;
    std::lock_guard<std::mutex> lock(g_weaponEventsMutex);
    for (std::size_t i = 0u; i < kWeaponEventCount; ++i) {
        auto& vec = g_weaponListeners[i];
        vec.erase(
            std::remove_if(vec.begin(), vec.end(),
                [scriptInstance](const WeaponEventListener& l) {
                    return l.scriptInstance == scriptInstance;
                }),
            vec.end());
    }
    RefreshWeaponEventCountersLocked();
}

void ClearAllListeners() {
    std::lock_guard<std::mutex> lock(g_weaponEventsMutex);
    for (std::size_t i = 0u; i < kWeaponEventCount; ++i) {
        g_weaponListeners[i].clear();
    }
    RefreshWeaponEventCountersLocked();
}

// =========================================================================
// 4. Unified Map-Shutdown / Disconnect Cleanup
// =========================================================================

void ResetAll() {
    ClearAllProjectiles();
    ClearAllAiSpeedScales();
    ClearAllListeners();
}

} // namespace se::proj_v2
