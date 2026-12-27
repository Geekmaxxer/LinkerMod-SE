#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace se::pmove_v2 {

constexpr std::size_t kMaxClients = 4u;
constexpr std::size_t kMaxPhysicsZones = 64u;
constexpr float kWallrunTraceDist = 32.0f;
constexpr float kWallrunTraceHeightOffset = 36.0f;
constexpr float kWallrunMaxDownVel = -60.0f;
constexpr float kGrappleStopRadius = 48.0f;

struct WallrunConfig {
    bool enabled = false;
    float speed = 340.0f;
    float gravityScale = 0.25f;
    int maxDurationMs = 2200;
    float tiltDeg = 14.0f;
    float wallJumpKickSpeed = 280.0f;
    float wallJumpUpSpeed = 260.0f;
};

struct JetpackConfig {
    bool enabled = false;
    float thrustAccel = 1200.0f;
    float maxFuel = 100.0f;
    float burnRatePerSec = 40.0f;
    float rechargeRatePerSec = 30.0f;
};

struct PhysicsZone {
    int id = 0;
    std::array<float, 3> mins{0.0f, 0.0f, 0.0f};
    std::array<float, 3> maxs{0.0f, 0.0f, 0.0f};
    float gravityScale = 1.0f;
    float frictionScale = 1.0f;
    float speedScale = 1.0f;
    std::array<float, 3> launchVec{0.0f, 0.0f, 0.0f};
    bool continuousLaunch = false;
};

struct WallTraceResult {
    bool hit = false;
    float fraction = 1.0f;
    float normal[3]{0.0f, 0.0f, 0.0f};
};

using WallTraceFn = WallTraceResult (*)(void* userData,
                                        const float start[3],
                                        const float end[3]);

struct PmoveV2Input {
    float origin[3]{0.0f, 0.0f, 0.0f};
    float velocity[3]{0.0f, 0.0f, 0.0f};
    float prevVelocity[3]{0.0f, 0.0f, 0.0f};
    bool hasPrevVelocity = false;
    float viewangles[3]{0.0f, 0.0f, 0.0f}; // pitch, yaw, roll (degrees)
    float frametime = 0.0f;                // seconds
    int msec = 0;                          // milliseconds
    int serverTimeMs = 0;
    float gravity = 800.0f;
    float speed = 190.0f;
    bool onGround = false;
    bool jumpHeld = false;
    bool forwardHeld = false;
    std::int8_t forwardMove = 0;
    std::int8_t rightMove = 0;
    std::uint32_t pmFlags = 0u;
    WallTraceFn traceFn = nullptr;
    void* traceUserData = nullptr;
};

struct PmoveV2Events {
    bool wallrunStarted = false;
    bool wallrunEnded = false;
    bool wallrunning = false;
    int wallSide = 0; // -1 = left wall, +1 = right wall, 0 = none
    float wallNormal[3]{0.0f, 0.0f, 0.0f};
    float desiredRollDeg = 0.0f;
    bool wallJumped = false;
    bool grappleActive = false;
    bool grappleStopped = false;
    bool dashActive = false;
    bool impulseApplied = false;
    bool jetpackThrusting = false;
    float jetpackFuel = 0.0f;
    bool inPhysicsZone = false;
    int physicsZoneId = 0;
    float effectiveGravityScale = 1.0f;
    float effectiveFrictionScale = 1.0f;
    float effectiveSpeedScale = 1.0f;
};

struct PmoveV2Stats {
    std::uint32_t wallrun_starts = 0u;
    std::uint32_t grapple_ticks = 0u;
    std::uint32_t dash_ticks = 0u;
    std::uint32_t impulse_applied = 0u;
    std::uint32_t jetpack_ticks = 0u;
    std::uint32_t zone_ticks = 0u;
};

struct WallrunListener {
    std::uint32_t id = 0u;
    int inst = 0;
    std::uint32_t funcHandle = 0u;
};

// Lock-free atomic fast-path (zero overhead on vanilla/legacy mods)
bool IsAnyFeatureActive() noexcept;

// Property-based configuration (for SE_SetMoveV2Config / SE_GetMoveV2Config)
bool SetConfigProp(std::string_view prop, float value);
float GetConfigProp(std::string_view prop, bool* outValid = nullptr);

// Typed config accessors
void SetWallrunConfig(const WallrunConfig& cfg);
WallrunConfig GetWallrunConfig();

void SetJetpackConfig(bool enabled, float thrustAccel, float maxFuel,
                      float burnRatePerSec, float rechargeRatePerSec);
JetpackConfig GetJetpackConfig();

// Per-client kinematic triggers (replicated across server + client prediction domains)
bool StartGrapple(int clientNum, const float targetOrigin[3], float speed, int maxTimeMs = 3000);
bool StopGrapple(int clientNum);
bool IsGrappleActive(bool isClient, int clientNum);

bool ApplyDash(int clientNum, const float dir[3], float speed, int durationMs = 200);
bool ApplyImpulse(int clientNum, const float vec[3]);

// Physics AABB volumes (max 64 zones)
bool AddPhysicsZone(const PhysicsZone& zone);
bool AddPhysicsZone(int id, const float mins[3], const float maxs[3],
                    float gravityScale, float frictionScale, float speedScale,
                    const float launchVec[3] = nullptr, bool continuousLaunch = false);
bool RemovePhysicsZone(int id);
void ClearPhysicsZones();
std::size_t GetPhysicsZoneCount();

// Pure deterministic per-domain kinematic step
void StepPmoveV2(bool isClient, int clientNum, PmoveV2Input& io, PmoveV2Events& outEvents);

// Per-domain timing helper for post-PmoveSingle callers
int ComputeStepMsec(bool isClient, int clientNum, int cmdServerTime, int oldCmdServerTime);

// Telemetry (authoritative server counts)
PmoveV2Stats GetStats() noexcept;

// Wallrun event listener registry (self-contained; zero edits to se_event_registry.hpp)
std::uint32_t AddWallrunListener(bool isStart, int inst, std::uint32_t funcHandle);
bool RemoveWallrunListener(std::uint32_t id);
bool HasWallrunListeners(bool isStart) noexcept;
std::vector<WallrunListener> SnapshotWallrunListeners(bool isStart);
void ClearWallrunListenersForInstance(int inst);

// Complete automatic reset on map shutdown / map_restart / disconnect
void ResetAll();

} // namespace se::pmove_v2
