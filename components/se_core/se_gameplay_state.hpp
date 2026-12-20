#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace se::gameplay {

constexpr std::size_t kMaxClients = 18u;
constexpr std::size_t kMaxActors = 1024u;
constexpr std::size_t kMaxSprayOffsets = 128u;
constexpr std::size_t kMaxViewmodelAttachments = 16u;
constexpr std::size_t kMaxCustomPerks = 256u;

// =========================================================================
// 1. Movement Physics & Dynamic Ledge-Mantling (BG_Pmove)
// =========================================================================

struct MovePhysicsProfile {
    bool enabled = false;
    float airAccel = 0.0f;           // 0 = stock; e.g. 10..150 for Quake/Source air-strafe/surf
    float airSpeedCap = 30.0f;       // Wishspeed projection cap in air (Quake/Source = 30.0)
    float groundFrictionScale = 1.0f;// 1.0 = stock
    float stopSpeed = -1.0f;         // < 0 = stock
    bool jumpSlowdownDisable = false;
    bool autoBhop = false;
    bool surfEnabled = false;
    bool crouchSlideEnabled = false;
    float slideBoostSpeed = 320.0f;
    float slideFrictionScale = 0.25f;
    float slideMinSpeed = 120.0f;
    int slideDurationMs = 750;
    int doubleJumpMax = 0;           // Extra jumps allowed while airborne
    float doubleJumpVelocity = 270.0f;
    float gravityScale = 1.0f;
    bool hasGravityVec = false;
    std::array<float, 3> gravityVec{0.0f, 0.0f, -800.0f};
    float moveSpeedScale = 1.0f;
    bool dynamicMantle = false;
    float mantleMaxHeight = 64.0f;
    float mantleMinHeight = 18.0f;
    float mantleRange = 44.0f;
    float mantleSpeed = 220.0f;
};

struct PlayerMoveRuntime {
    int airJumpsUsed = 0;
    bool prevJumpHeld = false;
    bool prevCrouchHeld = false;
    bool sliding = false;
    int slideEndTimeMs = 0;
    bool mantling = false;
    std::array<float, 3> mantleStart{};
    std::array<float, 3> mantleApex{};
    std::array<float, 3> mantleEnd{};
    int mantleStartTimeMs = 0;
    int mantleDurationMs = 0;
};

bool SetGlobalMoveProp(std::string_view prop, float value);
bool SetGlobalMoveGravityVec(float x, float y, float z);
float GetGlobalMoveProp(std::string_view prop, bool* outValid = nullptr);
bool SetPlayerMoveProp(int clientNum, std::string_view prop, float value);
bool SetPlayerMoveGravityVec(int clientNum, float x, float y, float z);
void ClearPlayerMoveProps(int clientNum);
void ResetMovePhysics();
bool HasActiveMoveMods();
MovePhysicsProfile GetEffectiveMoveProfile(int clientNum);
PlayerMoveRuntime GetPlayerMoveRuntime(int clientNum, bool isClientPrediction);
void SetPlayerMoveRuntime(int clientNum, bool isClientPrediction, const PlayerMoveRuntime& rt);

// Pure deterministic physics helpers (shared by host tests & live PmoveSingle)
void ApplySourceAirAccelerate(float velocity[3], const float wishDir[3], float wishSpeed,
                              float airSpeedCap, float airAccel, float frametime);
bool TryTriggerDoubleJump(PlayerMoveRuntime& rt, const MovePhysicsProfile& prof,
                          bool onGround, bool jumpHeld, float velocity[3]);
bool UpdateCrouchSlide(PlayerMoveRuntime& rt, const MovePhysicsProfile& prof,
                       int serverTimeMs, bool onGround, bool crouchHeld,
                       const float forwardXY[2], float velocity[3]);
bool StepDynamicMantleLerp(PlayerMoveRuntime& rt, int serverTimeMs,
                           float outOrigin[3], float outVelocity[3], bool& outFinished);

// =========================================================================
// 2. Deterministic Recoil Spray Patterns & Ballistics
// =========================================================================

struct SprayPattern {
    std::vector<std::pair<float, float>> offsets; // (pitchDeg, yawDeg) per shot
    float recoveryRate = 8.0f;                    // shots recovered per second
    bool loopLast = false;
};

struct WeaponBallisticsMod {
    bool active = false;
    float damageScale = 1.0f;
    float spreadScale = 1.0f;
    float hipSpreadScale = 1.0f;
    float adsSpreadScale = 1.0f;
    float recoilScale = 1.0f;
    float rangeScale = 1.0f;
    int penetrationOverride = -1; // -1 = stock, 0..3 = PENETRATE_TYPE_*
    int ricochetCount = 0;        // 0..4
    int explosiveOverride = -1;   // -1 = stock, 0 = off, 1 = on
    int pelletCountOverride = -1; // -1 = stock, 1..32
};

bool SetWeaponSprayPattern(std::uint32_t weaponIndex,
                           const std::vector<std::pair<float, float>>& offsets,
                           float recoveryRate = 8.0f,
                           bool loopLast = false);
void ClearWeaponSprayPattern(std::uint32_t weaponIndex);
bool HasWeaponSprayPattern(std::uint32_t weaponIndex);
bool HasAnySprayPatterns();
bool SampleSprayOffset(int clientNum, std::uint32_t weaponIndex, std::uint64_t nowMs,
                       float& outPitch, float& outYaw, bool isClient = false);

bool SetWeaponBallisticsProp(std::uint32_t weaponIndex, std::string_view prop, float value);
float GetWeaponBallisticsProp(std::uint32_t weaponIndex, std::string_view prop, bool* outValid = nullptr);
void ClearWeaponBallistics(std::uint32_t weaponIndex);
bool HasAnyBallisticsMods();
WeaponBallisticsMod GetWeaponBallistics(std::uint32_t weaponIndex);

// =========================================================================
// 3. Co-op-Safe Per-Player Weapon Stat & Camo Overrides
// =========================================================================

struct PerPlayerWeaponMod {
    bool active = false;
    float damageScale = 1.0f;
    float fireRateScale = 1.0f;
    float reloadScale = 1.0f;
    float adsScale = 1.0f;
    float switchScale = 1.0f;
    float sprintRecoveryScale = 1.0f;
    float meleeScale = 1.0f;
    float offhandScale = 1.0f;
    float maxAmmoScale = 1.0f;
    float clipSizeScale = 1.0f;
    float spreadScale = 1.0f;
    float recoilScale = 1.0f;
    float moveSpeedScale = 1.0f;
    std::string camoRelPath;
};

bool SetPlayerWeaponModProp(int clientNum, std::uint32_t weaponIndex, std::string_view prop, float value);
float GetPlayerWeaponModProp(int clientNum, std::uint32_t weaponIndex, std::string_view prop, bool* outValid = nullptr);
void ClearPlayerWeaponMod(int clientNum, std::uint32_t weaponIndex);
void ClearAllPlayerWeaponMods(int clientNum);
bool HasAnyPlayerWeaponMods();
PerPlayerWeaponMod GetPlayerWeaponMod(int clientNum, std::uint32_t weaponIndex);

bool SetPlayerWeaponCamo(int clientNum, std::uint32_t weaponIndex, std::string_view relImagePath);
std::string GetPlayerWeaponCamo(int clientNum, std::uint32_t weaponIndex);
void ClearPlayerWeaponCamo(int clientNum, std::uint32_t weaponIndex);
void ClearAllPlayerWeaponCamos(int clientNum);
bool HasAnyWeaponCamos();

// =========================================================================
// 4. Frame-Rate Native Camera & Viewmodel Rig + Smooth Lerp Curves
// =========================================================================

enum class EasingMode : std::uint8_t {
    Linear = 0,
    EaseIn = 1,
    EaseOut = 2,
    EaseInOut = 3,
    SmoothStep = 4,
    CubicOut = 5,
    ExpoOut = 6
};

EasingMode ParseEasingMode(std::string_view name);
float EvalEasing(EasingMode mode, float t);

struct CameraSample {
    bool active = false;
    std::array<float, 3> offset{0.0f, 0.0f, 0.0f};
    bool offsetLocal = true;
    std::array<float, 3> anglesOffset{0.0f, 0.0f, 0.0f}; // pitch, yaw, roll
    float fov = 0.0f; // <= 0 means stock FOV
};

struct ViewmodelAttachment {
    std::string modelName;
    std::string tagName;
    std::array<float, 3> offset{0.0f, 0.0f, 0.0f};
    std::array<float, 3> angles{0.0f, 0.0f, 0.0f};
};

struct ViewmodelSample {
    bool active = false;
    std::array<float, 3> offset{0.0f, 0.0f, 0.0f};
    std::array<float, 3> angles{0.0f, 0.0f, 0.0f};
    float fov = 0.0f;      // <= 0 means stock
    float bobScale = 1.0f; // 1.0 = stock
    std::vector<std::string> hiddenParts;
    std::vector<ViewmodelAttachment> attachments;
};

void SetCameraOffset(float x, float y, float z, bool localSpace = true);
void SetCameraAnglesOffset(float pitch, float yaw, float roll);
void SetCameraRoll(float rollDeg);
void SetCameraFOV(float fovDeg);
void LerpCamera(const float targetOffset[3], const float targetAngles[3], float targetRoll,
                float targetFov, std::uint32_t durationMs, EasingMode easing, std::uint64_t nowMs);
void ResetCamera();
bool IsCameraRigActive();
CameraSample SampleCamera(std::uint64_t nowMs);

void SetViewmodelOffset(float x, float y, float z);
void SetViewmodelAngles(float pitch, float yaw, float roll);
void SetViewmodelFOV(float fovDeg);
void SetViewmodelBobScale(float scale);
void LerpViewmodel(const float targetOffset[3], const float targetAngles[3], float targetFov,
                   std::uint32_t durationMs, EasingMode easing, std::uint64_t nowMs);
void ResetViewmodel();
bool HideViewmodelPart(std::string_view tagName);
bool ShowViewmodelPart(std::string_view tagName);
bool AttachViewmodelModel(std::string_view modelName, std::string_view tagName,
                          const float offset[3], const float angles[3]);
bool DetachViewmodelModel(std::string_view modelOrTag);
bool IsViewmodelRigActive();
ViewmodelSample SampleViewmodel(std::uint64_t nowMs);

// =========================================================================
// 5. Unlimited Script-Registered Custom Perks
// =========================================================================

struct PerkModifiers {
    float fireRateScale = 1.0f;
    float reloadScale = 1.0f;
    float switchScale = 1.0f;
    float adsScale = 1.0f;
    float sprintScale = 1.0f;
    float sprintRecoveryScale = 1.0f;
    float meleeScale = 1.0f;
    float offhandScale = 1.0f;
    float moveSpeedScale = 1.0f;
    float maxAmmoScale = 1.0f;
    float explosiveDamageScale = 1.0f;
    float spreadScale = 1.0f;
    float bulletDamageScale = 1.0f;
};

bool IsStockPerkName(std::string_view name);
bool RegisterCustomPerk(std::string_view name);
bool SetCustomPerkModifier(std::string_view name, std::string_view prop, float value);
float GetCustomPerkModifier(std::string_view name, std::string_view prop, bool* outValid = nullptr);
bool IsCustomPerkRegistered(std::string_view name);

bool SetPlayerCustomPerk(int clientNum, std::string_view name);
bool UnsetPlayerCustomPerk(int clientNum, std::string_view name);
bool HasPlayerCustomPerk(int clientNum, std::string_view name);
std::vector<std::string> GetPlayerCustomPerks(int clientNum);
void ClearPlayerCustomPerks(int clientNum);
bool HasAnyActiveCustomPerks();
PerkModifiers GetCombinedCustomPerkModifiers(int clientNum);

// =========================================================================
// 6. Per-Actor Freeze Gate
// =========================================================================

bool SetActorFrozen(int entnum, bool frozen);
bool IsActorFrozen(int entnum);
std::uint32_t FrozenActorCount();
void ClearAllFrozenActors();

// =========================================================================
// 7. Live Engine Telemetry (Read-Only Diagnostics)
// =========================================================================

struct GameplayTelemetry {
    std::uint32_t pmoveActiveTicks = 0u;
    std::uint32_t doubleJumpTriggers = 0u;
    std::uint32_t crouchSlideTriggers = 0u;
    std::uint32_t airAccelTicks = 0u;
    std::uint32_t mantleStarts = 0u;
    std::uint32_t mantleEnds = 0u;
    std::uint32_t recoilSprayShots = 0u;
    std::uint32_t recoilScaledShots = 0u;
    float lastRecoilPitch = 0.0f;
    float lastRecoilYaw = 0.0f;
    std::uint32_t spreadScaledCalls = 0u;
    float lastSpreadMin = 0.0f;
    float lastSpreadMax = 0.0f;
    std::uint32_t bulletScaledShots = 0u;
    float lastBulletDamageScale = 1.0f;
    std::uint32_t calcViewOverrideFrames = 0u;
};

void RecordPmoveActiveTick();
void RecordDoubleJumpTrigger();
void RecordCrouchSlideTrigger();
void RecordAirAccelTick();
void RecordMantleStart();
void RecordMantleEnd();
void RecordRecoilSprayShot(float pitch, float yaw);
void RecordRecoilScaledShot(float pitchDelta, float yawDelta);
void RecordSpreadScaledCall(float minSpread, float maxSpread);
void RecordBulletScaledShot(float damageScale);
void RecordCalcViewOverrideFrame();
GameplayTelemetry GetGameplayTelemetry();

// =========================================================================
// 8. Unified Map-Shutdown / Disconnect Reset (Zero Vanilla Drift)
// =========================================================================

void ResetForMapShutdown();

} // namespace se::gameplay
