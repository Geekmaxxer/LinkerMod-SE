#include "se_world_ai_state.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace se::world {
namespace {

constexpr const char* kHitlocNames[kHitlocCount] = {
    "none",            // 0
    "helmet",          // 1
    "head",            // 2
    "neck",            // 3
    "torso_upper",     // 4
    "torso_lower",     // 5
    "right_arm_upper", // 6
    "left_arm_upper",  // 7
    "right_arm_lower", // 8
    "left_arm_lower",  // 9
    "right_hand",      // 10
    "left_hand",       // 11
    "right_leg_upper", // 12
    "left_leg_upper",  // 13
    "right_leg_lower", // 14
    "left_leg_lower",  // 15
    "right_foot",      // 16
    "left_foot",       // 17
    "gun",             // 18
};

std::string ToLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool IsValidEntNum(int entNum) {
    return entNum >= 0 && static_cast<std::size_t>(entNum) < kMaxWorldEntities;
}

bool IsFiniteVec3(const float v[3]) {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

// =========================================================================
// 1. Hitloc Damage Table State
// =========================================================================

struct EntityHitlocTable {
    bool hasAll = false;
    float allScale = 1.0f;
    std::array<bool, kHitlocCount> hasSpecific{};
    std::array<float, kHitlocCount> specificScale{};

    bool IsEmpty() const {
        if (hasAll) return false;
        for (bool b : hasSpecific) {
            if (b) return false;
        }
        return true;
    }

    std::uint32_t ActiveEntries() const {
        std::uint32_t n = hasAll ? 1u : 0u;
        for (bool b : hasSpecific) {
            if (b) ++n;
        }
        return n;
    }
};

std::mutex g_hitlocMutex;
std::unordered_map<int, EntityHitlocTable> g_hitlocTables;
std::atomic<std::uint32_t> g_activeHitlocCount{0u};

void RecomputeHitlocCountLocked() {
    std::uint32_t total = 0u;
    for (const auto& kv : g_hitlocTables) {
        total += kv.second.ActiveEntries();
    }
    g_activeHitlocCount.store(total, std::memory_order_release);
}

// =========================================================================
// 2. Timescale Ramp State
// =========================================================================

struct TimescaleState {
    bool hasBaseline = false;
    float baselineScale = 1.0f;
    bool rampActive = false;
    float startScale = 1.0f;
    float targetScale = 1.0f;
    float currentScale = 1.0f;
    std::uint64_t startMs = 0u;
    std::uint32_t durationMs = 0u;
};

std::mutex g_timescaleMutex;
TimescaleState g_timescale{};
std::atomic<bool> g_timescaleRampActive{false};
std::atomic<bool> g_timescaleHasOverride{false};

// =========================================================================
// 3. Dynamic Lights State (Entity-Attached & Timed Standalone)
// =========================================================================

std::mutex g_lightsMutex;
std::vector<AttachedDynamicLight> g_attachedLights;
std::atomic<std::uint32_t> g_attachedLightCount{0u};

std::vector<TimedDynamicLight> g_timedLights;
std::uint32_t g_nextTimedLightId = 1u;
std::atomic<std::uint32_t> g_timedLightCount{0u};

// =========================================================================
// 4. Atmosphere State (Fog & Sun Baseline)
// =========================================================================

std::mutex g_atmoMutex;
FogOverrideState g_fogState{};
SunOverrideState g_sunState{};

// =========================================================================
// 5. Entity XAnim Override State
// =========================================================================

std::mutex g_animMutex;
std::unordered_map<int, EntityAnimOverride> g_entityAnims;

} // namespace

// =========================================================================
// 1. Per-Entity / Per-Hitloc Damage Multiplier Table
// =========================================================================

int ParseHitlocName(std::string_view hitlocName) {
    if (hitlocName.empty()) return kHitlocInvalid;
    const std::string low = ToLowerAscii(hitlocName);
    if (low == "all") return kHitlocAll;
    for (int i = 0; i < kHitlocCount; ++i) {
        if (low == kHitlocNames[i]) return i;
    }
    return kHitlocInvalid;
}

const char* HitlocIdToName(int hitLocId) {
    if (hitLocId == kHitlocAll) return "all";
    if (hitLocId >= 0 && hitLocId < kHitlocCount) {
        return kHitlocNames[hitLocId];
    }
    return "";
}

bool SetHitlocScale(int entNum, std::string_view hitlocName, float scale) {
    if (!IsValidEntNum(entNum)) return false;
    if (!std::isfinite(scale) || scale < 0.0f) return false;
    const int parsed = ParseHitlocName(hitlocName);
    if (parsed == kHitlocInvalid) return false;

    const float clamped = (std::min)(scale, 1000.0f);
    std::lock_guard<std::mutex> lock(g_hitlocMutex);
    auto& tbl = g_hitlocTables[entNum];
    if (parsed == kHitlocAll) {
        tbl.hasAll = true;
        tbl.allScale = clamped;
    } else {
        tbl.hasSpecific[static_cast<std::size_t>(parsed)] = true;
        tbl.specificScale[static_cast<std::size_t>(parsed)] = clamped;
    }
    RecomputeHitlocCountLocked();
    return true;
}

float GetHitlocScale(int entNum, std::string_view hitlocName) {
    if (!IsValidEntNum(entNum)) return 1.0f;
    const int parsed = ParseHitlocName(hitlocName);
    if (parsed == kHitlocInvalid) return 1.0f;
    if (g_activeHitlocCount.load(std::memory_order_acquire) == 0u) return 1.0f;

    std::lock_guard<std::mutex> lock(g_hitlocMutex);
    const auto it = g_hitlocTables.find(entNum);
    if (it == g_hitlocTables.end()) return 1.0f;
    const auto& tbl = it->second;
    if (parsed == kHitlocAll) {
        return tbl.hasAll ? tbl.allScale : 1.0f;
    }
    if (tbl.hasSpecific[static_cast<std::size_t>(parsed)]) {
        return tbl.specificScale[static_cast<std::size_t>(parsed)];
    }
    return tbl.hasAll ? tbl.allScale : 1.0f;
}

bool ClearHitlocScales(int entNum) {
    if (!IsValidEntNum(entNum)) return false;
    std::lock_guard<std::mutex> lock(g_hitlocMutex);
    const std::size_t erased = g_hitlocTables.erase(entNum);
    if (erased > 0u) {
        RecomputeHitlocCountLocked();
        return true;
    }
    return false;
}

int ApplyHitlocDamageScale(int entNum, int hitLocId, int baseDamage) {
    // O(1) lock-free fast-path when no hitloc multipliers are registered.
    if (g_activeHitlocCount.load(std::memory_order_acquire) == 0u) {
        return baseDamage;
    }
    if (!IsValidEntNum(entNum) || baseDamage <= 0) {
        return baseDamage;
    }

    float scale = 1.0f;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(g_hitlocMutex);
        const auto it = g_hitlocTables.find(entNum);
        if (it != g_hitlocTables.end()) {
            const auto& tbl = it->second;
            if (hitLocId >= 0 && hitLocId < kHitlocCount &&
                tbl.hasSpecific[static_cast<std::size_t>(hitLocId)]) {
                scale = tbl.specificScale[static_cast<std::size_t>(hitLocId)];
                found = true;
            } else if (tbl.hasAll) {
                scale = tbl.allScale;
                found = true;
            }
        }
    }
    if (!found) {
        return baseDamage;
    }
    if (scale <= 0.0f) {
        return 0;
    }
    const double scaled = static_cast<double>(baseDamage) * static_cast<double>(scale);
    const int result = static_cast<int>(std::llround(scaled));
    return (result < 1) ? 1 : result;
}

bool HasActiveHitlocScales() {
    return g_activeHitlocCount.load(std::memory_order_acquire) != 0u;
}

std::uint32_t ActiveHitlocScaleCount() {
    return g_activeHitlocCount.load(std::memory_order_acquire);
}

// =========================================================================
// 2. Smooth Timescale Ramp & Baseline Auto-Revert State
// =========================================================================

bool StartTimescaleRamp(float currentScale, float targetScale,
                        std::uint32_t durationMs, std::uint64_t nowMs) {
    if (!std::isfinite(currentScale) || !std::isfinite(targetScale)) return false;
    if (targetScale <= 0.0f) return false;

    const float clampedCur = (std::max)(0.01f, (std::min)(10.0f, currentScale));
    const float clampedTarget = (std::max)(0.01f, (std::min)(10.0f, targetScale));

    std::lock_guard<std::mutex> lock(g_timescaleMutex);
    if (!g_timescale.hasBaseline) {
        g_timescale.hasBaseline = true;
        g_timescale.baselineScale = clampedCur;
    }
    g_timescale.startScale = clampedCur;
    g_timescale.targetScale = clampedTarget;
    g_timescale.startMs = nowMs;
    g_timescale.durationMs = durationMs;

    if (durationMs == 0u) {
        g_timescale.currentScale = clampedTarget;
        g_timescale.rampActive = false;
        g_timescaleRampActive.store(false, std::memory_order_release);
    } else {
        g_timescale.currentScale = clampedCur;
        g_timescale.rampActive = true;
        g_timescaleRampActive.store(true, std::memory_order_release);
    }
    g_timescaleHasOverride.store(true, std::memory_order_release);
    return true;
}

bool TickTimescale(std::uint64_t nowMs, float& outScale) {
    if (!g_timescaleRampActive.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_timescaleMutex);
    if (!g_timescale.rampActive) {
        g_timescaleRampActive.store(false, std::memory_order_release);
        return false;
    }

    if (nowMs <= g_timescale.startMs) {
        g_timescale.currentScale = g_timescale.startScale;
        outScale = g_timescale.currentScale;
        return true;
    }

    const std::uint64_t elapsed = nowMs - g_timescale.startMs;
    if (g_timescale.durationMs == 0u || elapsed >= static_cast<std::uint64_t>(g_timescale.durationMs)) {
        g_timescale.currentScale = g_timescale.targetScale;
        g_timescale.rampActive = false;
        g_timescaleRampActive.store(false, std::memory_order_release);
        outScale = g_timescale.currentScale;
        return true;
    }

    const float t = static_cast<float>(elapsed) / static_cast<float>(g_timescale.durationMs);
    g_timescale.currentScale =
        g_timescale.startScale + (g_timescale.targetScale - g_timescale.startScale) * t;
    outScale = g_timescale.currentScale;
    return true;
}

bool IsTimescaleRampActive() {
    return g_timescaleRampActive.load(std::memory_order_acquire);
}

bool HasTimescaleOverride() {
    return g_timescaleHasOverride.load(std::memory_order_acquire);
}

float GetTimescaleBaseline() {
    std::lock_guard<std::mutex> lock(g_timescaleMutex);
    return g_timescale.hasBaseline ? g_timescale.baselineScale : 1.0f;
}

float GetCurrentTimescale() {
    std::lock_guard<std::mutex> lock(g_timescaleMutex);
    return g_timescale.currentScale;
}

float ResetTimescale() {
    std::lock_guard<std::mutex> lock(g_timescaleMutex);
    const float baseline = g_timescale.hasBaseline ? g_timescale.baselineScale : 1.0f;
    g_timescale = TimescaleState{};
    g_timescale.currentScale = baseline;
    g_timescaleRampActive.store(false, std::memory_order_release);
    g_timescaleHasOverride.store(false, std::memory_order_release);
    return baseline;
}

// =========================================================================
// 3. Entity-Attached & Timed Dynamic Omni Lights
// =========================================================================

bool AttachDynamicLight(int entNum, std::string_view tagName,
                        float r, float g, float b, float radius, float intensity) {
    if (!IsValidEntNum(entNum)) return false;
    if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b) ||
        !std::isfinite(radius) || !std::isfinite(intensity)) {
        return false;
    }
    if (radius <= 0.0f || intensity < 0.0f) return false;

    const float clampedR = (std::max)(0.0f, (std::min)(10.0f, r));
    const float clampedG = (std::max)(0.0f, (std::min)(10.0f, g));
    const float clampedB = (std::max)(0.0f, (std::min)(10.0f, b));
    const float clampedRadius = (std::min)(4096.0f, radius);
    const float clampedIntensity = (std::min)(20.0f, intensity);

    std::lock_guard<std::mutex> lock(g_lightsMutex);
    for (auto& entry : g_attachedLights) {
        if (entry.entNum == entNum) {
            entry.tagName = std::string(tagName);
            entry.rgb[0] = clampedR;
            entry.rgb[1] = clampedG;
            entry.rgb[2] = clampedB;
            entry.radius = clampedRadius;
            entry.intensity = clampedIntensity;
            return true;
        }
    }
    if (g_attachedLights.size() >= kMaxAttachedLights) {
        return false;
    }
    AttachedDynamicLight item{};
    item.entNum = entNum;
    item.tagName = std::string(tagName);
    item.rgb[0] = clampedR;
    item.rgb[1] = clampedG;
    item.rgb[2] = clampedB;
    item.radius = clampedRadius;
    item.intensity = clampedIntensity;
    g_attachedLights.push_back(std::move(item));
    g_attachedLightCount.store(static_cast<std::uint32_t>(g_attachedLights.size()), std::memory_order_release);
    return true;
}

bool DetachDynamicLight(int entNum) {
    if (!IsValidEntNum(entNum)) return false;
    std::lock_guard<std::mutex> lock(g_lightsMutex);
    const auto it = std::remove_if(g_attachedLights.begin(), g_attachedLights.end(),
                                   [entNum](const AttachedDynamicLight& l) { return l.entNum == entNum; });
    if (it == g_attachedLights.end()) {
        return false;
    }
    g_attachedLights.erase(it, g_attachedLights.end());
    g_attachedLightCount.store(static_cast<std::uint32_t>(g_attachedLights.size()), std::memory_order_release);
    return true;
}

bool HasAttachedLights() {
    return g_attachedLightCount.load(std::memory_order_acquire) != 0u;
}

std::size_t AttachedLightCount() {
    return static_cast<std::size_t>(g_attachedLightCount.load(std::memory_order_acquire));
}

std::vector<AttachedDynamicLight> SnapshotAttachedLights() {
    if (g_attachedLightCount.load(std::memory_order_acquire) == 0u) {
        return {};
    }
    std::lock_guard<std::mutex> lock(g_lightsMutex);
    return g_attachedLights;
}

void ClearAttachedLights() {
    std::lock_guard<std::mutex> lock(g_lightsMutex);
    g_attachedLights.clear();
    g_attachedLightCount.store(0u, std::memory_order_release);
}

bool AddTimedDynamicLight(const float origin[3], const float rgb[3],
                          float radius, float intensity,
                          std::uint64_t nowMs, std::uint32_t durationMs) {
    if (!IsFiniteVec3(origin) || !IsFiniteVec3(rgb)) return false;
    if (!std::isfinite(radius) || !std::isfinite(intensity)) return false;
    if (radius <= 0.0f || intensity < 0.0f) return false;

    TimedDynamicLight item{};
    item.origin[0] = origin[0];
    item.origin[1] = origin[1];
    item.origin[2] = origin[2];
    item.rgb[0] = (std::max)(0.0f, (std::min)(10.0f, rgb[0]));
    item.rgb[1] = (std::max)(0.0f, (std::min)(10.0f, rgb[1]));
    item.rgb[2] = (std::max)(0.0f, (std::min)(10.0f, rgb[2]));
    item.radius = (std::min)(4096.0f, radius);
    item.intensity = (std::min)(20.0f, intensity);
    item.expireMs = (durationMs > 0u) ? (nowMs + static_cast<std::uint64_t>(durationMs)) : 0u;

    std::lock_guard<std::mutex> lock(g_lightsMutex);
    // Evict expired timed lights first.
    g_timedLights.erase(
        std::remove_if(g_timedLights.begin(), g_timedLights.end(),
                       [nowMs](const TimedDynamicLight& l) {
                           return l.expireMs != 0u && nowMs >= l.expireMs;
                       }),
        g_timedLights.end());

    if (g_timedLights.size() >= kMaxTimedLights) {
        g_timedLights.erase(g_timedLights.begin());
    }

    item.id = g_nextTimedLightId++;
    g_timedLights.push_back(item);
    g_timedLightCount.store(static_cast<std::uint32_t>(g_timedLights.size()), std::memory_order_release);
    return true;
}

std::size_t PruneExpiredTimedLights(std::uint64_t nowMs) {
    if (g_timedLightCount.load(std::memory_order_acquire) == 0u) {
        return 0u;
    }
    std::lock_guard<std::mutex> lock(g_lightsMutex);
    const std::size_t before = g_timedLights.size();
    g_timedLights.erase(
        std::remove_if(g_timedLights.begin(), g_timedLights.end(),
                       [nowMs](const TimedDynamicLight& l) {
                           return l.expireMs != 0u && nowMs >= l.expireMs;
                       }),
        g_timedLights.end());
    g_timedLightCount.store(static_cast<std::uint32_t>(g_timedLights.size()), std::memory_order_release);
    return before - g_timedLights.size();
}

bool HasTimedLights() {
    return g_timedLightCount.load(std::memory_order_acquire) != 0u;
}

std::size_t TimedLightCount() {
    return static_cast<std::size_t>(g_timedLightCount.load(std::memory_order_acquire));
}

std::vector<TimedDynamicLight> SnapshotTimedLights(std::uint64_t nowMs) {
    if (g_timedLightCount.load(std::memory_order_acquire) == 0u) {
        return {};
    }
    std::lock_guard<std::mutex> lock(g_lightsMutex);
    g_timedLights.erase(
        std::remove_if(g_timedLights.begin(), g_timedLights.end(),
                       [nowMs](const TimedDynamicLight& l) {
                           return l.expireMs != 0u && nowMs >= l.expireMs;
                       }),
        g_timedLights.end());
    g_timedLightCount.store(static_cast<std::uint32_t>(g_timedLights.size()), std::memory_order_release);
    return g_timedLights;
}

void ClearTimedLights() {
    std::lock_guard<std::mutex> lock(g_lightsMutex);
    g_timedLights.clear();
    g_timedLightCount.store(0u, std::memory_order_release);
}

// =========================================================================
// 4. Atmosphere Baseline Snapshot (Fog & Sun Auto-Revert)
// =========================================================================

void SetFogOverride(float startDist, float halfDist, const float rgb[3],
                    float maxOpacity, int transitionMs) {
    std::lock_guard<std::mutex> lock(g_atmoMutex);
    g_fogState.active = true;
    g_fogState.startDist = (std::max)(0.0f, startDist);
    g_fogState.halfDist = (std::max)(0.0f, halfDist);
    if (IsFiniteVec3(rgb)) {
        g_fogState.rgb[0] = (std::max)(0.0f, (std::min)(1.0f, rgb[0]));
        g_fogState.rgb[1] = (std::max)(0.0f, (std::min)(1.0f, rgb[1]));
        g_fogState.rgb[2] = (std::max)(0.0f, (std::min)(1.0f, rgb[2]));
    }
    g_fogState.maxOpacity = (std::max)(0.0f, (std::min)(1.0f, maxOpacity));
    g_fogState.transitionMs = (std::max)(0, transitionMs);
}

FogOverrideState GetFogOverride() {
    std::lock_guard<std::mutex> lock(g_atmoMutex);
    return g_fogState;
}

bool HasFogOverride() {
    std::lock_guard<std::mutex> lock(g_atmoMutex);
    return g_fogState.active;
}

void ClearFogOverride() {
    std::lock_guard<std::mutex> lock(g_atmoMutex);
    g_fogState = FogOverrideState{};
}

void CaptureSunBaselineIfNeeded(std::string_view colorStr,
                                std::string_view lightStr,
                                std::string_view dirStr) {
    std::lock_guard<std::mutex> lock(g_atmoMutex);
    if (g_sunState.hasBaseline) return;
    g_sunState.hasBaseline = true;
    g_sunState.origSunColor = std::string(colorStr);
    g_sunState.origSunLight = std::string(lightStr);
    g_sunState.origSunDirection = std::string(dirStr);
}

void SetSunColorOverride(const float rgb[3], float intensity) {
    std::lock_guard<std::mutex> lock(g_atmoMutex);
    g_sunState.active = true;
    if (IsFiniteVec3(rgb)) {
        g_sunState.curColor[0] = (std::max)(0.0f, (std::min)(4.0f, rgb[0]));
        g_sunState.curColor[1] = (std::max)(0.0f, (std::min)(4.0f, rgb[1]));
        g_sunState.curColor[2] = (std::max)(0.0f, (std::min)(4.0f, rgb[2]));
    }
    if (std::isfinite(intensity)) {
        g_sunState.curIntensity = (std::max)(0.0f, (std::min)(16.0f, intensity));
    }
}

void SetSunDirectionOverride(const float angles[3]) {
    std::lock_guard<std::mutex> lock(g_atmoMutex);
    g_sunState.active = true;
    if (IsFiniteVec3(angles)) {
        g_sunState.curDirection[0] = angles[0];
        g_sunState.curDirection[1] = angles[1];
        g_sunState.curDirection[2] = angles[2];
    }
}

SunOverrideState GetSunOverride() {
    std::lock_guard<std::mutex> lock(g_atmoMutex);
    return g_sunState;
}

bool HasSunOverride() {
    std::lock_guard<std::mutex> lock(g_atmoMutex);
    return g_sunState.active;
}

void ClearSunOverride() {
    std::lock_guard<std::mutex> lock(g_atmoMutex);
    g_sunState = SunOverrideState{};
}

// =========================================================================
// 5. Active Entity XAnim Rate / Time Override Tracking
// =========================================================================

bool SetEntityAnimState(int entNum, std::string_view animName,
                        unsigned int animIndex, float weight, float rate) {
    if (!IsValidEntNum(entNum)) return false;
    if (!std::isfinite(weight) || !std::isfinite(rate)) return false;
    std::lock_guard<std::mutex> lock(g_animMutex);
    auto& st = g_entityAnims[entNum];
    st.entNum = entNum;
    st.animName = std::string(animName);
    st.animIndex = animIndex;
    st.weight = (std::max)(0.0f, (std::min)(1.0f, weight));
    st.rate = (std::max)(0.0f, (std::min)(10.0f, rate));
    st.hasRateOverride = (std::fabs(st.rate - 1.0f) > 1e-4f);
    return true;
}

bool SetEntityAnimRate(int entNum, float rate) {
    if (!IsValidEntNum(entNum) || !std::isfinite(rate) || rate < 0.0f) return false;
    std::lock_guard<std::mutex> lock(g_animMutex);
    auto& st = g_entityAnims[entNum];
    st.entNum = entNum;
    st.rate = (std::min)(10.0f, rate);
    st.hasRateOverride = true;
    return true;
}

bool SetEntityAnimTime(int entNum, float timeFrac) {
    if (!IsValidEntNum(entNum) || !std::isfinite(timeFrac)) return false;
    std::lock_guard<std::mutex> lock(g_animMutex);
    auto& st = g_entityAnims[entNum];
    st.entNum = entNum;
    st.timeFrac = (std::max)(0.0f, (std::min)(1.0f, timeFrac));
    return true;
}

bool TryGetEntityAnimState(int entNum, EntityAnimOverride& outState) {
    if (!IsValidEntNum(entNum)) return false;
    std::lock_guard<std::mutex> lock(g_animMutex);
    const auto it = g_entityAnims.find(entNum);
    if (it == g_entityAnims.end()) return false;
    outState = it->second;
    return true;
}

void ClearEntityAnimState(int entNum) {
    if (!IsValidEntNum(entNum)) return;
    std::lock_guard<std::mutex> lock(g_animMutex);
    g_entityAnims.erase(entNum);
}

std::size_t ActiveEntityAnimOverrideCount() {
    std::lock_guard<std::mutex> lock(g_animMutex);
    return g_entityAnims.size();
}

// =========================================================================
// 6. Unified Map-Shutdown / Disconnect Reset
// =========================================================================

void ResetAll() {
    {
        std::lock_guard<std::mutex> lock(g_hitlocMutex);
        g_hitlocTables.clear();
        g_activeHitlocCount.store(0u, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(g_timescaleMutex);
        g_timescale = TimescaleState{};
        g_timescaleRampActive.store(false, std::memory_order_release);
        g_timescaleHasOverride.store(false, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(g_lightsMutex);
        g_attachedLights.clear();
        g_attachedLightCount.store(0u, std::memory_order_release);
        g_timedLights.clear();
        g_timedLightCount.store(0u, std::memory_order_release);
        g_nextTimedLightId = 1u;
    }
    {
        std::lock_guard<std::mutex> lock(g_atmoMutex);
        g_fogState = FogOverrideState{};
        g_sunState = SunOverrideState{};
    }
    {
        std::lock_guard<std::mutex> lock(g_animMutex);
        g_entityAnims.clear();
    }
}

} // namespace se::world
