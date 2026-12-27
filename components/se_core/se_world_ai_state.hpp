#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace se::world {

inline constexpr std::size_t kMaxWorldEntities = 1024u;
inline constexpr int kHitlocCount = 19;
inline constexpr int kHitlocAll = -1;
inline constexpr int kHitlocInvalid = -2;
inline constexpr std::size_t kMaxAttachedLights = 64u;
inline constexpr std::size_t kMaxTimedLights = 64u;

// =========================================================================
// 1. Per-Entity / Per-Hitloc Damage Multiplier Table
// =========================================================================

// Parses T5 hitloc names ("none".."gun", plus wildcard "all"), case-insensitive.
// Returns 0..18 for concrete T5 hitlocs, kHitlocAll (-1) for "all", or kHitlocInvalid (-2).
int ParseHitlocName(std::string_view hitlocName);
const char* HitlocIdToName(int hitLocId);

bool SetHitlocScale(int entNum, std::string_view hitlocName, float scale);
float GetHitlocScale(int entNum, std::string_view hitlocName);
bool ClearHitlocScales(int entNum);

// Lock-free atomic fast-path when no hitloc multipliers are active.
int ApplyHitlocDamageScale(int entNum, int hitLocId, int baseDamage);
bool HasActiveHitlocScales();
std::uint32_t ActiveHitlocScaleCount();

// =========================================================================
// 2. Smooth Timescale Ramp & Baseline Auto-Revert State
// =========================================================================

bool StartTimescaleRamp(float currentScale, float targetScale,
                        std::uint32_t durationMs, std::uint64_t nowMs);
bool TickTimescale(std::uint64_t nowMs, float& outScale);
bool IsTimescaleRampActive();
bool HasTimescaleOverride();
float GetTimescaleBaseline();
float GetCurrentTimescale();
float ResetTimescale();

// =========================================================================
// 3. Entity-Attached & Timed Dynamic Omni Lights
// =========================================================================

struct AttachedDynamicLight {
    int entNum = -1;
    std::string tagName;
    float rgb[3]{1.0f, 1.0f, 1.0f};
    float radius = 128.0f;
    float intensity = 1.0f;
};

struct TimedDynamicLight {
    std::uint32_t id = 0u;
    float origin[3]{0.0f, 0.0f, 0.0f};
    float rgb[3]{1.0f, 1.0f, 1.0f};
    float radius = 128.0f;
    float intensity = 1.0f;
    std::uint64_t expireMs = 0u; // 0 = persistent until cleared or map shutdown
};

bool AttachDynamicLight(int entNum, std::string_view tagName,
                        float r, float g, float b, float radius, float intensity);
bool DetachDynamicLight(int entNum);
bool HasAttachedLights();
std::size_t AttachedLightCount();
std::vector<AttachedDynamicLight> SnapshotAttachedLights();
void ClearAttachedLights();

bool AddTimedDynamicLight(const float origin[3], const float rgb[3],
                          float radius, float intensity,
                          std::uint64_t nowMs, std::uint32_t durationMs);
std::size_t PruneExpiredTimedLights(std::uint64_t nowMs);
bool HasTimedLights();
std::size_t TimedLightCount();
std::vector<TimedDynamicLight> SnapshotTimedLights(std::uint64_t nowMs);
void ClearTimedLights();

// =========================================================================
// 4. Atmosphere Baseline Snapshot (Fog & Sun Auto-Revert)
// =========================================================================

struct FogOverrideState {
    bool active = false;
    float startDist = 0.0f;
    float halfDist = 0.0f;
    float rgb[3]{0.0f, 0.0f, 0.0f};
    float maxOpacity = 1.0f;
    int transitionMs = 0;
};

struct SunOverrideState {
    bool active = false;
    bool hasBaseline = false;
    std::string origSunColor;
    std::string origSunLight;
    std::string origSunDirection;
    float curColor[3]{1.0f, 1.0f, 1.0f};
    float curIntensity = 1.0f;
    float curDirection[3]{0.0f, 0.0f, 0.0f};
};

void SetFogOverride(float startDist, float halfDist, const float rgb[3],
                    float maxOpacity, int transitionMs);
FogOverrideState GetFogOverride();
bool HasFogOverride();
void ClearFogOverride();

void CaptureSunBaselineIfNeeded(std::string_view colorStr,
                                std::string_view lightStr,
                                std::string_view dirStr);
void SetSunColorOverride(const float rgb[3], float intensity);
void SetSunDirectionOverride(const float angles[3]);
SunOverrideState GetSunOverride();
bool HasSunOverride();
void ClearSunOverride();

// =========================================================================
// 5. Active Entity XAnim Rate / Time Override Tracking
// =========================================================================

struct EntityAnimOverride {
    int entNum = -1;
    std::string animName;
    unsigned int animIndex = 0u;
    float weight = 1.0f;
    float rate = 1.0f;
    float timeFrac = -1.0f;
    bool hasRateOverride = false;
};

bool SetEntityAnimState(int entNum, std::string_view animName,
                        unsigned int animIndex, float weight, float rate);
bool SetEntityAnimRate(int entNum, float rate);
bool SetEntityAnimTime(int entNum, float timeFrac);
bool TryGetEntityAnimState(int entNum, EntityAnimOverride& outState);
void ClearEntityAnimState(int entNum);
std::size_t ActiveEntityAnimOverrideCount();

// =========================================================================
// 6. Unified Map-Shutdown / Disconnect Reset (Zero Leaks, Clean Revert)
// =========================================================================

void ResetAll();

} // namespace se::world
