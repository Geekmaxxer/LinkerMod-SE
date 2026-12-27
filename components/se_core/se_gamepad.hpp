#pragma once

#include "../../sdk/include/lmse/lmse_gamepad.h"

#include <cstdint>
#include <string_view>

namespace se::gamepad {

inline constexpr int kMaxGamepads = static_cast<int>(LMSE_MAX_GAMEPADS);
inline constexpr std::uint32_t kSonyVendorId = 0x054Cu;

inline constexpr float kDefaultInnerDeadzone = 0.15f;
inline constexpr float kDefaultOuterDeadzone = 0.95f;
inline constexpr float kDefaultTriggerDeadzone = 0.10f;
inline constexpr float kDefaultTriggerOuter = 0.98f;

inline constexpr std::uint32_t kMaxRumbleDurationMs = 30000u;
inline constexpr std::uint64_t kDisconnectedProbeIntervalMs = 500u;
inline constexpr std::uint64_t kHidRescanIntervalMs = 2000u;

struct DeadzoneConfig {
    float inner = kDefaultInnerDeadzone;
    float outer = kDefaultOuterDeadzone;
    float triggerInner = kDefaultTriggerDeadzone;
    float triggerOuter = kDefaultTriggerOuter;
};

struct RawPadSample {
    std::uint32_t buttonsMask = LMSE_GAMEPAD_BTN_NONE;
    float rawLx = 0.0f;
    float rawLy = 0.0f;
    float rawRx = 0.0f;
    float rawRy = 0.0f;
    float rawLt = 0.0f;
    float rawRt = 0.0f;
};

struct RumbleState {
    bool active = false;
    float left = 0.0f;
    float right = 0.0f;
    std::uint64_t endMs = 0u;
};

struct AimAssistConfig {
    bool enabled = false;
    float strength = 0.35f;
    float maxRange = 1500.0f;
    float coneAngleDeg = 12.0f;
    float maxPullDegPerStep = 2.0f;
    float slowdownFactor = 0.45f;
};

// =========================================================================
// Pure, Host-Testable Math & Lookup Helpers
// =========================================================================

// Radial stick deadzone normalization:
// Maps raw stick vector inside innerDeadzone to (0, 0), smoothly ramps across
// [innerDeadzone, outerDeadzone], and saturates unit magnitude at outerDeadzone.
void NormalizeRadialStick(float rawX, float rawY,
                          float innerDeadzone, float outerDeadzone,
                          float& outX, float& outY);

float NormalizeTrigger(float rawTrigger,
                       float innerDeadzone = kDefaultTriggerDeadzone,
                       float outerDeadzone = kDefaultTriggerOuter);

float RawThumbToFloat(std::int16_t raw);
float RawTriggerToFloat(std::uint8_t raw);

std::uint32_t ParseButtonName(std::string_view name);
const char* GetButtonName(std::uint32_t singleButtonBit);
const char* GetGlyphTypeName(LmseInputGlyphType glyph);

// Classifies an HID controller by USB Vendor ID / Product ID and HID usage.
// Sony VID (0x054C) gamepad/joystick reports LMSE_GLYPH_PLAYSTATION.
LmseInputGlyphType ClassifyHidGamepadVendor(std::uint32_t vendorId,
                                            std::uint32_t productId,
                                            std::uint16_t usagePage,
                                            std::uint16_t usage);

// Radial-wheel analog-stick slice selector for SE_UI_AddRadialWheel.
// +rx is right, +ry is up (12 o'clock). Slice 0 is centered at 12 o'clock,
// proceeding clockwise. Returns -1 if inside deadzone or sliceCount <= 0.
int ComputeRadialStickSlice(float rx, float ry, int sliceCount,
                            float deadzone = kDefaultInnerDeadzone);

// Rotational slowdown + subtle magnetic pull aim-assist math.
// Strictly disabled unless config.enabled && activeGlyph != LMSE_GLYPH_KEYBOARD_MOUSE.
// Vectors are 3D direction vectors (Z-up, +X forward, +Y left).
// Outputs angular deltas in degrees and optional look speed multiplier in (0, 1].
bool ComputeAimAssistDelta(const float aimDir[3],
                           const float targetDir[3],
                           float dist,
                           const AimAssistConfig& config,
                           LmseInputGlyphType activeGlyph,
                           float& outYawDelta,
                           float& outPitchDelta,
                           float* outLookScale = nullptr);

// Convenience overload using the current active glyph from GetActiveGlyphType().
bool ComputeAimAssistDelta(const float aimDir[3],
                           const float targetDir[3],
                           float dist,
                           const AimAssistConfig& config,
                           float& outYawDelta,
                           float& outPitchDelta,
                           float* outLookScale = nullptr);

// =========================================================================
// Lock-Free Atomic Fast-Path Queries
// =========================================================================

bool HasAnyConnectedGamepad();
bool HasActiveRumble();
bool IsFastPathIdle();
bool IsPadConnected(int padIndex);
int GetPrimaryConnectedPad();
LmseInputGlyphType GetActiveGlyphType();
const char* GetActiveGlyphTypeName();

// =========================================================================
// State, Polling, Auto-Glyph & Deadzone Configuration
// =========================================================================

void SetDeadzoneConfig(const DeadzoneConfig& cfg);
DeadzoneConfig GetDeadzoneConfig();

bool GetPadState(int padIndex, LmseGamepadState& outState);
float GetAxisValue(int padIndex, std::string_view axisName);
bool GetButtonState(int padIndex, std::string_view btnName);

void NotifyKeyboardMouseActivity(std::uint64_t nowMs);
void SetPadHardwareGlyph(int padIndex, LmseInputGlyphType padGlyph);
void ApplyRawPadSample(int padIndex, bool connected,
                       const RawPadSample& sample, std::uint64_t nowMs);
void PollAll(std::uint64_t nowMs);

// =========================================================================
// Timed Rumble Manager
// =========================================================================

bool SetRumble(int padIndex, float leftMotor, float rightMotor,
               std::uint32_t durationMs, std::uint64_t nowMs);
bool StopRumble(int padIndex);
void StopAllRumble();
void TickRumble(std::uint64_t nowMs);
RumbleState GetRumbleState(int padIndex);

// =========================================================================
// Aim-Assist Configuration & Lifecycle
// =========================================================================

bool SetAimAssistConfig(bool enabled, float strength, float maxRange);
AimAssistConfig GetAimAssistConfig();

using RumbleHardwareSink = void(*)(int padIndex, std::uint16_t leftWord, std::uint16_t rightWord);
void SetRumbleHardwareSinkForTest(RumbleHardwareSink sink);

void ResetForMapShutdown();
void ResetAllForTest();

} // namespace se::gamepad
