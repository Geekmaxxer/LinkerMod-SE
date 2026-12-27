#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace se::proj_v2 {

inline constexpr std::size_t kMaxEntities = 1024u;
inline constexpr int kWorldEntNumThreshold = 1022;

inline constexpr float kDefaultBaseGravity = 800.0f;
inline constexpr float kMinGravityScale = -8.0f;
inline constexpr float kMaxGravityScale = 8.0f;
inline constexpr int kMaxBounceCount = 16;
inline constexpr float kMinRestitution = 0.0f;
inline constexpr float kMaxRestitution = 1.0f;
inline constexpr float kMaxHomingTurnRateDeg = 720.0f;
inline constexpr int kMaxPierceCount = 16;
inline constexpr float kMaxProxRadius = 512.0f;
inline constexpr float kMaxLightRadius = 1024.0f;

inline constexpr float kMinAiSpeedScale = 0.05f;
inline constexpr float kMaxAiSpeedScale = 4.0f;

// =========================================================================
// 1. Custom Projectile Behavior v2 (Gravity, Bounce, Homing, Pierce, Prox)
// =========================================================================

struct ProjectileBehaviorSpec {
    float gravityScale = 1.0f;
    int bounceCount = 0;
    float restitution = 0.75f;
    int homingTargetEnt = -1;
    float homingTurnRateDeg = 0.0f;
    int pierceCount = 0;
    float proxRadius = 0.0f;
    bool hasClusterCallback = false;
    unsigned int clusterCallbackHandle = 0u;
    int clusterCount = 0;
    std::string trailFx;
    float lightRgb[3]{0.0f, 0.0f, 0.0f};
    float lightRadius = 0.0f;
    float baseGravity = kDefaultBaseGravity;
};

struct ProjectileRecord {
    int entNum = -1;
    ProjectileBehaviorSpec spec{};
    int bouncesRemaining = 0;
    int piercesRemaining = 0;
    int bouncesPerformed = 0;
    int piercesPerformed = 0;
    std::vector<int> piercedEntities;
    bool detonated = false;
};

struct ProjectileTraceHit {
    bool hit = false;
    float fraction = 1.0f;
    float hitPos[3]{0.0f, 0.0f, 0.0f};
    float normal[3]{0.0f, 0.0f, 1.0f};
    int hitEntNum = -1;
    bool hitEntity = false;
};

using ProjectileTraceFn = std::function<ProjectileTraceHit(
    const float start[3], const float end[3], int ignoreEntNum)>;

struct StepResult {
    bool valid = false;
    float newPos[3]{0.0f, 0.0f, 0.0f};
    float newVel[3]{0.0f, 0.0f, 0.0f};
    bool bounced = false;
    bool pierced = false;
    bool proxTriggered = false;
    bool shouldExplode = false;
    bool triggerCluster = false;
    int hitEntNum = -1;
    float hitPos[3]{0.0f, 0.0f, 0.0f};
    float hitNormal[3]{0.0f, 0.0f, 1.0f};
    int bouncesRemaining = 0;
    int piercesRemaining = 0;
};

// Lock-free atomic fast-path checks
bool HasActiveProjectiles();
std::uint32_t ActiveProjectileCount();

// Sanitizes/clamps a ProjectileBehaviorSpec into safe domain bounds.
ProjectileBehaviorSpec SanitizeBehaviorSpec(const ProjectileBehaviorSpec& raw);

bool SetProjectileBehavior(int entNum, const ProjectileBehaviorSpec& spec);
bool TryGetProjectileBehavior(int entNum, ProjectileRecord& outRecord);
bool RemoveProjectile(int entNum);
std::vector<int> SnapshotActiveProjectileEntNums();
void ClearAllProjectiles();

// Pure physics step for a registered projectile entity:
// - Integrates custom gravity (baseGravity * gravityScale * dtSec)
// - Smoothly steers velocity toward targetPos at homingTurnRateDeg
// - Checks swept proximity trigger (distance <= proxRadius)
// - Sweeps TraceFn to handle entity pierce, surface bounce reflection
//   v' = restitution * (v - 2*dot(v,n)*n), or detonation on bounce exhaustion.
bool StepProjectile(int entNum,
                    const float pos[3],
                    const float vel[3],
                    bool targetPosValid,
                    const float targetPos[3],
                    float dtSec,
                    const ProjectileTraceFn& traceFn,
                    StepResult& out);

// =========================================================================
// 2. Cryo / Sprint AI Speed Scale Registry
// =========================================================================

bool HasActiveAiSpeedScales();
std::uint32_t ActiveAiSpeedScaleCount();

// Clamps scale to [0.05f, 4.0f]. Rejects non-finite scales or invalid entNum.
bool SetAiSpeedScale(int entNum, float scale, float* outClampedScale = nullptr);
float GetAiSpeedScale(int entNum);
bool ClearAiSpeedScale(int entNum);
std::vector<std::pair<int, float>> SnapshotAiSpeedScales();
void ClearAllAiSpeedScales();

// =========================================================================
// 3. Complete Weapon Lifecycle Event Bus Registry
// =========================================================================

enum class WeaponEventKind : std::uint8_t {
    WeaponFirePre = 0,
    BulletImpact  = 1,
    ReloadStart   = 2,
    ReloadEnd     = 3,
    AdsChanged    = 4,
    MeleeHit      = 5,
    WeaponSwitch  = 6,
    Count         = 7
};

struct WeaponEventListener {
    std::uint32_t handle = 0u;
    WeaponEventKind kind = WeaponEventKind::WeaponFirePre;
    unsigned int funcHandle = 0u;
    int scriptInstance = 0;
};

bool HasActiveWeaponLifecycleListeners();
bool HasWeaponLifecycleListeners(WeaponEventKind kind);

std::uint32_t AddListener(WeaponEventKind kind, unsigned int funcHandle, int scriptInstance = 0);
bool RemoveListener(std::uint32_t handle);
std::size_t Count(WeaponEventKind kind);
std::size_t TotalListenerCount();
std::vector<WeaponEventListener> SnapshotListeners(WeaponEventKind kind);
void ClearListenersForInstance(int scriptInstance);
void ClearAllListeners();

// =========================================================================
// 4. Unified Map-Shutdown / Disconnect Cleanup
// =========================================================================

void ResetAll();

} // namespace se::proj_v2
