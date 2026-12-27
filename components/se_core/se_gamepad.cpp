#include "se_gamepad.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace se::gamepad {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kRadToDeg = 180.0f / kPi;

struct PadSlot {
    LmseGamepadState state{};
    LmseInputGlyphType hardwareGlyph = LMSE_GLYPH_XBOX;
    RumbleState rumble{};
    std::uint64_t lastProbeMs = 0u;
    bool everProbed = false;
};

std::mutex g_mutex;
std::array<PadSlot, static_cast<std::size_t>(kMaxGamepads)> g_pads{};
DeadzoneConfig g_deadzone{};
AimAssistConfig g_aimAssist{};
std::uint64_t g_lastKbmActivityMs = 0u;
std::uint64_t g_lastGamepadActivityMs = 0u;
std::uint64_t g_lastHidScanMs = 0u;
bool g_hidScanDone = false;
bool g_sonyHidDetected = false;
RumbleHardwareSink g_testRumbleSink = nullptr;

// Lock-free atomic fast-path state
std::atomic<std::uint32_t> g_connectedMask{0u};
std::atomic<std::uint32_t> g_activeRumbleMask{0u};
std::atomic<int> g_activeGlyph{LMSE_GLYPH_KEYBOARD_MOUSE};
std::atomic<bool> g_aimAssistEnabled{false};

float SanitizeFinite(float v, float fallback = 0.0f) {
    return std::isfinite(v) ? v : fallback;
}

float ClampRange(float v, float lo, float hi) {
    const float f = SanitizeFinite(v, lo);
    if (f < lo) return lo;
    if (f > hi) return hi;
    return f;
}

float Clamp01(float v) {
    return ClampRange(v, 0.0f, 1.0f);
}

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

float WrapAngle180(float deg) {
    float a = std::fmod(deg + 180.0f, 360.0f);
    if (a < 0.0f) {
        a += 360.0f;
    }
    return a - 180.0f;
}

std::uint16_t MotorFloatToWord(float v) {
    const float clamped = Clamp01(v);
    const long scaled = std::lround(static_cast<double>(clamped) * 65535.0);
    if (scaled <= 0L) return 0u;
    if (scaled >= 65535L) return 65535u;
    return static_cast<std::uint16_t>(scaled);
}

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)

struct SeXInputGamepad {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};

struct SeXInputState {
    DWORD dwPacketNumber;
    SeXInputGamepad Gamepad;
};

struct SeXInputVibration {
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
};

using XInputGetStateFn = DWORD(WINAPI*)(DWORD dwUserIndex, SeXInputState* pState);
using XInputSetStateFn = DWORD(WINAPI*)(DWORD dwUserIndex, SeXInputVibration* pVibration);

std::atomic<bool> g_xinputLoaded{false};
HMODULE g_xinputModule = nullptr;
XInputGetStateFn g_pXInputGetState = nullptr;
XInputSetStateFn g_pXInputSetState = nullptr;

void EnsureXInputLoaded() {
    if (g_xinputLoaded.load(std::memory_order_acquire)) {
        return;
    }
    static std::mutex s_loadMutex;
    std::lock_guard<std::mutex> lock(s_loadMutex);
    if (g_xinputLoaded.load(std::memory_order_relaxed)) {
        return;
    }

    static constexpr const wchar_t* kDllChain[] = {
        L"xinput1_4.dll",
        L"xinput1_3.dll",
        L"xinput9_1_0.dll",
    };

    for (const wchar_t* dllName : kDllChain) {
        HMODULE mod = LoadLibraryW(dllName);
        if (!mod) continue;

        auto getFn = reinterpret_cast<XInputGetStateFn>(GetProcAddress(mod, "XInputGetState"));
        auto setFn = reinterpret_cast<XInputSetStateFn>(GetProcAddress(mod, "XInputSetState"));
        if (getFn) {
            g_xinputModule = mod;
            g_pXInputGetState = getFn;
            g_pXInputSetState = setFn;
            break;
        }
        FreeLibrary(mod);
    }

    g_xinputLoaded.store(true, std::memory_order_release);
}

bool ProbeRawInputSonyController() {
    UINT numDevices = 0u;
    if (GetRawInputDeviceList(nullptr, &numDevices, sizeof(RAWINPUTDEVICELIST)) != 0u || numDevices == 0u) {
        return false;
    }

    std::vector<RAWINPUTDEVICELIST> list(numDevices);
    const UINT copied = GetRawInputDeviceList(list.data(), &numDevices, sizeof(RAWINPUTDEVICELIST));
    if (copied == static_cast<UINT>(-1)) {
        return false;
    }

    for (UINT i = 0u; i < copied; ++i) {
        if (list[i].dwType != RIM_TYPEHID) continue;
        RID_DEVICE_INFO info{};
        info.cbSize = sizeof(RID_DEVICE_INFO);
        UINT cbSize = sizeof(RID_DEVICE_INFO);
        if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICEINFO, &info, &cbSize) == static_cast<UINT>(-1)) {
            continue;
        }
        const LmseInputGlyphType glyph = ClassifyHidGamepadVendor(
            static_cast<std::uint32_t>(info.hid.dwVendorId),
            static_cast<std::uint32_t>(info.hid.dwProductId),
            static_cast<std::uint16_t>(info.hid.usUsagePage),
            static_cast<std::uint16_t>(info.hid.usUsage));
        if (glyph == LMSE_GLYPH_PLAYSTATION) {
            return true;
        }
    }
    return false;
}

#endif // defined(_WIN32) && !defined(LMSE_HOST_TEST)

void WriteHardwareRumble(int padIndex, std::uint16_t leftWord, std::uint16_t rightWord,
                         RumbleHardwareSink sinkCopy) {
    if (padIndex < 0 || padIndex >= kMaxGamepads) return;
    if (sinkCopy) {
        sinkCopy(padIndex, leftWord, rightWord);
        return;
    }
#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
    EnsureXInputLoaded();
    if (g_pXInputSetState) {
        SeXInputVibration vib{};
        vib.wLeftMotorSpeed = static_cast<WORD>(leftWord);
        vib.wRightMotorSpeed = static_cast<WORD>(rightWord);
        g_pXInputSetState(static_cast<DWORD>(padIndex), &vib);
    }
#else
    (void)leftWord;
    (void)rightWord;
#endif
}

} // namespace

// =========================================================================
// Pure, Host-Testable Math & Lookup Helpers
// =========================================================================

void NormalizeRadialStick(float rawX, float rawY,
                          float innerDeadzone, float outerDeadzone,
                          float& outX, float& outY) {
    if (!std::isfinite(rawX) || !std::isfinite(rawY)) {
        outX = 0.0f;
        outY = 0.0f;
        return;
    }

    const float inner = ClampRange(innerDeadzone, 0.0f, 0.98f);
    const float outer = ClampRange(outerDeadzone, inner + 0.01f, 1.0f);

    const float mag = std::hypot(rawX, rawY);
    if (mag <= inner || mag <= 1e-6f) {
        outX = 0.0f;
        outY = 0.0f;
        return;
    }

    const float nx = rawX / mag;
    const float ny = rawY / mag;
    const float normMag = Clamp01((mag - inner) / (outer - inner));
    outX = nx * normMag;
    outY = ny * normMag;
}

float NormalizeTrigger(float rawTrigger, float innerDeadzone, float outerDeadzone) {
    if (!std::isfinite(rawTrigger)) return 0.0f;
    const float inner = ClampRange(innerDeadzone, 0.0f, 0.98f);
    const float outer = ClampRange(outerDeadzone, inner + 0.01f, 1.0f);
    if (rawTrigger <= inner) return 0.0f;
    return Clamp01((rawTrigger - inner) / (outer - inner));
}

float RawThumbToFloat(std::int16_t raw) {
    const float scaled = static_cast<float>(raw) / 32767.0f;
    return ClampRange(scaled, -1.0f, 1.0f);
}

float RawTriggerToFloat(std::uint8_t raw) {
    return Clamp01(static_cast<float>(raw) / 255.0f);
}

std::uint32_t ParseButtonName(std::string_view name) {
    if (name.empty()) return LMSE_GAMEPAD_BTN_NONE;
    const std::string low = ToLowerAscii(name);
    if (low == "a" || low == "cross") return LMSE_GAMEPAD_BTN_A;
    if (low == "b" || low == "circle") return LMSE_GAMEPAD_BTN_B;
    if (low == "x" || low == "square") return LMSE_GAMEPAD_BTN_X;
    if (low == "y" || low == "triangle") return LMSE_GAMEPAD_BTN_Y;
    if (low == "lb" || low == "l1" || low == "left_shoulder") return LMSE_GAMEPAD_BTN_LB;
    if (low == "rb" || low == "r1" || low == "right_shoulder") return LMSE_GAMEPAD_BTN_RB;
    if (low == "start" || low == "options" || low == "menu") return LMSE_GAMEPAD_BTN_START;
    if (low == "back" || low == "select" || low == "share" || low == "view") return LMSE_GAMEPAD_BTN_BACK;
    if (low == "ls" || low == "l3" || low == "left_thumb") return LMSE_GAMEPAD_BTN_LS;
    if (low == "rs" || low == "r3" || low == "right_thumb") return LMSE_GAMEPAD_BTN_RS;
    if (low == "dpad_up" || low == "up") return LMSE_GAMEPAD_BTN_DPAD_UP;
    if (low == "dpad_down" || low == "down") return LMSE_GAMEPAD_BTN_DPAD_DOWN;
    if (low == "dpad_left" || low == "left") return LMSE_GAMEPAD_BTN_DPAD_LEFT;
    if (low == "dpad_right" || low == "right") return LMSE_GAMEPAD_BTN_DPAD_RIGHT;
    return LMSE_GAMEPAD_BTN_NONE;
}

const char* GetButtonName(std::uint32_t singleButtonBit) {
    switch (singleButtonBit) {
    case LMSE_GAMEPAD_BTN_A:          return "a";
    case LMSE_GAMEPAD_BTN_B:          return "b";
    case LMSE_GAMEPAD_BTN_X:          return "x";
    case LMSE_GAMEPAD_BTN_Y:          return "y";
    case LMSE_GAMEPAD_BTN_LB:         return "lb";
    case LMSE_GAMEPAD_BTN_RB:         return "rb";
    case LMSE_GAMEPAD_BTN_START:      return "start";
    case LMSE_GAMEPAD_BTN_BACK:       return "back";
    case LMSE_GAMEPAD_BTN_LS:         return "ls";
    case LMSE_GAMEPAD_BTN_RS:         return "rs";
    case LMSE_GAMEPAD_BTN_DPAD_UP:    return "dpad_up";
    case LMSE_GAMEPAD_BTN_DPAD_DOWN:  return "dpad_down";
    case LMSE_GAMEPAD_BTN_DPAD_LEFT:  return "dpad_left";
    case LMSE_GAMEPAD_BTN_DPAD_RIGHT: return "dpad_right";
    default:                          return "";
    }
}

const char* GetGlyphTypeName(LmseInputGlyphType glyph) {
    switch (glyph) {
    case LMSE_GLYPH_XBOX:        return "xbox";
    case LMSE_GLYPH_PLAYSTATION: return "playstation";
    case LMSE_GLYPH_KEYBOARD_MOUSE:
    default:                     return "keyboard_mouse";
    }
}

LmseInputGlyphType ClassifyHidGamepadVendor(std::uint32_t vendorId,
                                            std::uint32_t productId,
                                            std::uint16_t usagePage,
                                            std::uint16_t usage) {
    // Generic Desktop Controls (0x01): Joystick (0x04) or Gamepad (0x05)
    const bool isGamepadUsage = (usagePage == 0x01u) && (usage == 0x04u || usage == 0x05u);
    if (!isGamepadUsage) {
        return LMSE_GLYPH_KEYBOARD_MOUSE;
    }

    if (vendorId == kSonyVendorId) {
        // Sony Interactive Entertainment (DualShock 4 v1/v2, DS4 dongle, DualSense, DualSense Edge)
        (void)productId;
        return LMSE_GLYPH_PLAYSTATION;
    }

    return LMSE_GLYPH_XBOX;
}

int ComputeRadialStickSlice(float rx, float ry, int sliceCount, float deadzone) {
    if (sliceCount <= 0 || !std::isfinite(rx) || !std::isfinite(ry)) {
        return -1;
    }
    const float dz = (std::isfinite(deadzone) && deadzone > 0.0f) ? deadzone : 0.0f;
    const float magSq = rx * rx + ry * ry;
    if (magSq <= dz * dz || magSq <= 1e-6f) {
        return -1;
    }

    // Stick space: +rx is right, +ry is up (12 o'clock).
    // Angle 0 is 12 o'clock (+ry), increasing clockwise toward +rx.
    float angle = std::atan2(rx, ry);
    if (angle < 0.0f) {
        angle += kTwoPi;
    }

    const float step = kTwoPi / static_cast<float>(sliceCount);
    float shifted = std::fmod(angle + step * 0.5f, kTwoPi);
    if (shifted < 0.0f) {
        shifted += kTwoPi;
    }

    int idx = static_cast<int>(shifted / step);
    if (idx < 0) idx = 0;
    if (idx >= sliceCount) idx = sliceCount - 1;
    return idx;
}

bool ComputeAimAssistDelta(const float aimDir[3],
                           const float targetDir[3],
                           float dist,
                           const AimAssistConfig& config,
                           LmseInputGlyphType activeGlyph,
                           float& outYawDelta,
                           float& outPitchDelta,
                           float* outLookScale) {
    outYawDelta = 0.0f;
    outPitchDelta = 0.0f;
    if (outLookScale) {
        *outLookScale = 1.0f;
    }

    // Strict guard: disabled unless opted in AND active glyph is a gamepad (never KB+M).
    if (!config.enabled || activeGlyph == LMSE_GLYPH_KEYBOARD_MOUSE) {
        return false;
    }
    if (!aimDir || !targetDir) {
        return false;
    }

    const float strength = Clamp01(config.strength);
    if (strength <= 0.0f) {
        return false;
    }
    if (!std::isfinite(dist) || !std::isfinite(config.maxRange) ||
        config.maxRange <= 0.0f || dist <= 0.0f || dist > config.maxRange) {
        return false;
    }

    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(aimDir[i]) || !std::isfinite(targetDir[i])) {
            return false;
        }
    }

    const float aimLen = std::sqrt(aimDir[0] * aimDir[0] + aimDir[1] * aimDir[1] + aimDir[2] * aimDir[2]);
    const float tgtLen = std::sqrt(targetDir[0] * targetDir[0] + targetDir[1] * targetDir[1] + targetDir[2] * targetDir[2]);
    if (aimLen <= 1e-6f || tgtLen <= 1e-6f) {
        return false;
    }

    const float ax = aimDir[0] / aimLen;
    const float ay = aimDir[1] / aimLen;
    const float az = aimDir[2] / aimLen;
    const float tx = targetDir[0] / tgtLen;
    const float ty = targetDir[1] / tgtLen;
    const float tz = targetDir[2] / tgtLen;

    const float dotVal = ClampRange(ax * tx + ay * ty + az * tz, -1.0f, 1.0f);
    const float angleDeg = std::acos(dotVal) * kRadToDeg;
    const float coneDeg = ClampRange(config.coneAngleDeg, 0.5f, 45.0f);
    if (angleDeg > coneDeg) {
        return false;
    }

    const float distFactor = Clamp01(1.0f - 0.5f * (dist / config.maxRange));
    const float angleFactor = Clamp01(1.0f - (angleDeg / coneDeg));

    // Rotational slowdown smoothly slows look turn rate inside the target cone
    const float slowdown = ClampRange(config.slowdownFactor, 0.0f, 0.9f);
    const float lookScale = ClampRange(1.0f - (slowdown * strength * angleFactor * distFactor), 0.1f, 1.0f);
    if (outLookScale) {
        *outLookScale = lookScale;
    }

    // Subtle magnetic pull toward target in Z-up (+X forward, +Y left, +Z up) space
    const float aimYaw = std::atan2(ay, ax) * kRadToDeg;
    const float tgtYaw = std::atan2(ty, tx) * kRadToDeg;
    const float yawErr = WrapAngle180(tgtYaw - aimYaw);

    const float aimPitch = std::asin(ClampRange(az, -1.0f, 1.0f)) * kRadToDeg;
    const float tgtPitch = std::asin(ClampRange(tz, -1.0f, 1.0f)) * kRadToDeg;
    const float pitchErr = tgtPitch - aimPitch;

    const float pullFactor = Clamp01(strength * distFactor * (0.25f + 0.75f * angleFactor));
    float dyaw = yawErr * pullFactor;
    float dpitch = pitchErr * pullFactor;

    const float maxPull = (std::max)(0.0f, SanitizeFinite(config.maxPullDegPerStep, 2.0f)) * strength;
    const float pullMag = std::hypot(dyaw, dpitch);
    if (pullMag > maxPull && pullMag > 1e-6f) {
        const float scale = maxPull / pullMag;
        dyaw *= scale;
        dpitch *= scale;
    }

    outYawDelta = dyaw;
    outPitchDelta = dpitch;
    return true;
}

bool ComputeAimAssistDelta(const float aimDir[3],
                           const float targetDir[3],
                           float dist,
                           const AimAssistConfig& config,
                           float& outYawDelta,
                           float& outPitchDelta,
                           float* outLookScale) {
    return ComputeAimAssistDelta(aimDir, targetDir, dist, config,
                                 GetActiveGlyphType(),
                                 outYawDelta, outPitchDelta, outLookScale);
}

// =========================================================================
// Lock-Free Atomic Fast-Path Queries
// =========================================================================

bool HasAnyConnectedGamepad() {
    return g_connectedMask.load(std::memory_order_acquire) != 0u;
}

bool HasActiveRumble() {
    return g_activeRumbleMask.load(std::memory_order_acquire) != 0u;
}

bool IsFastPathIdle() {
    return (g_connectedMask.load(std::memory_order_acquire) == 0u) &&
           (g_activeRumbleMask.load(std::memory_order_acquire) == 0u);
}

bool IsPadConnected(int padIndex) {
    if (padIndex < 0 || padIndex >= kMaxGamepads) return false;
    const std::uint32_t bit = 1u << static_cast<std::uint32_t>(padIndex);
    return (g_connectedMask.load(std::memory_order_acquire) & bit) != 0u;
}

int GetPrimaryConnectedPad() {
    const std::uint32_t mask = g_connectedMask.load(std::memory_order_acquire);
    if (mask == 0u) return -1;
    for (int i = 0; i < kMaxGamepads; ++i) {
        if ((mask & (1u << static_cast<std::uint32_t>(i))) != 0u) {
            return i;
        }
    }
    return -1;
}

LmseInputGlyphType GetActiveGlyphType() {
    const int val = g_activeGlyph.load(std::memory_order_acquire);
    if (val == LMSE_GLYPH_XBOX) return LMSE_GLYPH_XBOX;
    if (val == LMSE_GLYPH_PLAYSTATION) return LMSE_GLYPH_PLAYSTATION;
    return LMSE_GLYPH_KEYBOARD_MOUSE;
}

const char* GetActiveGlyphTypeName() {
    return GetGlyphTypeName(GetActiveGlyphType());
}

// =========================================================================
// State, Polling, Auto-Glyph & Deadzone Configuration
// =========================================================================

void SetDeadzoneConfig(const DeadzoneConfig& cfg) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_deadzone.inner = ClampRange(cfg.inner, 0.0f, 0.98f);
    g_deadzone.outer = ClampRange(cfg.outer, g_deadzone.inner + 0.01f, 1.0f);
    g_deadzone.triggerInner = ClampRange(cfg.triggerInner, 0.0f, 0.98f);
    g_deadzone.triggerOuter = ClampRange(cfg.triggerOuter, g_deadzone.triggerInner + 0.01f, 1.0f);
}

DeadzoneConfig GetDeadzoneConfig() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_deadzone;
}

bool GetPadState(int padIndex, LmseGamepadState& outState) {
    outState = LmseGamepadState{};
    outState.structSize = sizeof(LmseGamepadState);
    if (padIndex < 0 || padIndex >= kMaxGamepads) {
        return false;
    }

    // Lock-free fast-path when disconnected
    if (!IsPadConnected(padIndex)) {
        outState.connected = 0;
        outState.glyphType = static_cast<int>(GetActiveGlyphType());
        return true;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    outState = g_pads[static_cast<std::size_t>(padIndex)].state;
    outState.structSize = sizeof(LmseGamepadState);
    return true;
}

float GetAxisValue(int padIndex, std::string_view axisName) {
    if (padIndex < 0 || padIndex >= kMaxGamepads || axisName.empty()) {
        return 0.0f;
    }
    if (!IsPadConnected(padIndex)) {
        return 0.0f;
    }

    const std::string low = ToLowerAscii(axisName);
    std::lock_guard<std::mutex> lock(g_mutex);
    const LmseGamepadState& st = g_pads[static_cast<std::size_t>(padIndex)].state;
    if (low == "lx" || low == "left_x") return st.lx;
    if (low == "ly" || low == "left_y") return st.ly;
    if (low == "rx" || low == "right_x") return st.rx;
    if (low == "ry" || low == "right_y") return st.ry;
    if (low == "lt" || low == "left_trigger") return st.lt;
    if (low == "rt" || low == "right_trigger") return st.rt;
    return 0.0f;
}

bool GetButtonState(int padIndex, std::string_view btnName) {
    if (padIndex < 0 || padIndex >= kMaxGamepads || btnName.empty()) {
        return false;
    }
    if (!IsPadConnected(padIndex)) {
        return false;
    }

    const std::uint32_t bit = ParseButtonName(btnName);
    if (bit == LMSE_GAMEPAD_BTN_NONE) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    const LmseGamepadState& st = g_pads[static_cast<std::size_t>(padIndex)].state;
    return (st.buttonsMask & bit) != 0u;
}

void NotifyKeyboardMouseActivity(std::uint64_t nowMs) {
    g_activeGlyph.store(LMSE_GLYPH_KEYBOARD_MOUSE, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_lastKbmActivityMs = nowMs;
}

void SetPadHardwareGlyph(int padIndex, LmseInputGlyphType padGlyph) {
    if (padIndex < 0 || padIndex >= kMaxGamepads) return;
    const LmseInputGlyphType resolved =
        (padGlyph == LMSE_GLYPH_PLAYSTATION) ? LMSE_GLYPH_PLAYSTATION : LMSE_GLYPH_XBOX;

    std::lock_guard<std::mutex> lock(g_mutex);
    PadSlot& slot = g_pads[static_cast<std::size_t>(padIndex)];
    slot.hardwareGlyph = resolved;
    slot.state.glyphType = static_cast<int>(resolved);
}

void ApplyRawPadSample(int padIndex, bool connected,
                       const RawPadSample& sample, std::uint64_t nowMs) {
    if (padIndex < 0 || padIndex >= kMaxGamepads) return;

    const std::uint32_t bit = 1u << static_cast<std::uint32_t>(padIndex);
    bool shouldZeroRumble = false;
    RumbleHardwareSink sinkCopy = nullptr;

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        PadSlot& slot = g_pads[static_cast<std::size_t>(padIndex)];
        slot.lastProbeMs = nowMs;
        slot.everProbed = true;

        if (!connected) {
            slot.state = LmseGamepadState{};
            slot.state.structSize = sizeof(LmseGamepadState);
            slot.state.connected = 0;
            slot.state.glyphType = static_cast<int>(slot.hardwareGlyph);
            g_connectedMask.fetch_and(~bit, std::memory_order_acq_rel);

            if (slot.rumble.active) {
                slot.rumble = RumbleState{};
                g_activeRumbleMask.fetch_and(~bit, std::memory_order_acq_rel);
                shouldZeroRumble = true;
                sinkCopy = g_testRumbleSink;
            }
        } else {
            float lx = 0.0f;
            float ly = 0.0f;
            float rx = 0.0f;
            float ry = 0.0f;
            NormalizeRadialStick(sample.rawLx, sample.rawLy, g_deadzone.inner, g_deadzone.outer, lx, ly);
            NormalizeRadialStick(sample.rawRx, sample.rawRy, g_deadzone.inner, g_deadzone.outer, rx, ry);
            const float lt = NormalizeTrigger(sample.rawLt, g_deadzone.triggerInner, g_deadzone.triggerOuter);
            const float rt = NormalizeTrigger(sample.rawRt, g_deadzone.triggerInner, g_deadzone.triggerOuter);
            const std::uint32_t buttons = sample.buttonsMask & LMSE_GAMEPAD_BTN_ALL;

            slot.state.structSize = sizeof(LmseGamepadState);
            slot.state.connected = 1;
            slot.state.glyphType = static_cast<int>(slot.hardwareGlyph);
            slot.state.lx = lx;
            slot.state.ly = ly;
            slot.state.rx = rx;
            slot.state.ry = ry;
            slot.state.lt = lt;
            slot.state.rt = rt;
            slot.state.buttonsMask = buttons;

            g_connectedMask.fetch_or(bit, std::memory_order_acq_rel);

            const bool hasActivity =
                (buttons != 0u) ||
                (lx != 0.0f) || (ly != 0.0f) ||
                (rx != 0.0f) || (ry != 0.0f) ||
                (lt > 0.0f) || (rt > 0.0f);

            if (hasActivity) {
                g_lastGamepadActivityMs = nowMs;
                const LmseInputGlyphType padGlyph =
                    (slot.hardwareGlyph == LMSE_GLYPH_PLAYSTATION)
                        ? LMSE_GLYPH_PLAYSTATION
                        : LMSE_GLYPH_XBOX;
                g_activeGlyph.store(static_cast<int>(padGlyph), std::memory_order_release);
            }
        }
    }

    if (shouldZeroRumble) {
        WriteHardwareRumble(padIndex, 0u, 0u, sinkCopy);
    }
}

void PollAll(std::uint64_t nowMs) {
    // Always tick active timed rumble (lock-free fast-path when no rumble active)
    TickRumble(nowMs);

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
    EnsureXInputLoaded();
    if (!g_pXInputGetState) {
        return;
    }

    const std::uint32_t prevConnected = g_connectedMask.load(std::memory_order_acquire);
    bool needHidRescan = false;

    for (int i = 0; i < kMaxGamepads; ++i) {
        const std::uint32_t bit = 1u << static_cast<std::uint32_t>(i);
        const bool wasConnected = (prevConnected & bit) != 0u;

        if (!wasConnected) {
            std::uint64_t lastProbe = 0u;
            bool everProbed = false;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                lastProbe = g_pads[static_cast<std::size_t>(i)].lastProbeMs;
                everProbed = g_pads[static_cast<std::size_t>(i)].everProbed;
            }
            if (everProbed && nowMs >= lastProbe && (nowMs - lastProbe) < kDisconnectedProbeIntervalMs) {
                continue;
            }
        }

        SeXInputState xst{};
        const DWORD rc = g_pXInputGetState(static_cast<DWORD>(i), &xst);
        if (rc != ERROR_SUCCESS) {
            ApplyRawPadSample(i, false, RawPadSample{}, nowMs);
            continue;
        }

        if (!wasConnected) {
            needHidRescan = true;
        }

        RawPadSample sample{};
        sample.buttonsMask = static_cast<std::uint32_t>(xst.Gamepad.wButtons) & LMSE_GAMEPAD_BTN_ALL;
        sample.rawLx = RawThumbToFloat(static_cast<std::int16_t>(xst.Gamepad.sThumbLX));
        sample.rawLy = RawThumbToFloat(static_cast<std::int16_t>(xst.Gamepad.sThumbLY));
        sample.rawRx = RawThumbToFloat(static_cast<std::int16_t>(xst.Gamepad.sThumbRX));
        sample.rawRy = RawThumbToFloat(static_cast<std::int16_t>(xst.Gamepad.sThumbRY));
        sample.rawLt = RawTriggerToFloat(static_cast<std::uint8_t>(xst.Gamepad.bLeftTrigger));
        sample.rawRt = RawTriggerToFloat(static_cast<std::uint8_t>(xst.Gamepad.bRightTrigger));
        ApplyRawPadSample(i, true, sample, nowMs);
    }

    if (HasAnyConnectedGamepad()) {
        bool doScan = needHidRescan;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!g_hidScanDone || (nowMs >= g_lastHidScanMs && (nowMs - g_lastHidScanMs) >= kHidRescanIntervalMs)) {
                doScan = true;
            }
        }
        if (doScan) {
            const bool hasSony = ProbeRawInputSonyController();
            const LmseInputGlyphType detectedGlyph = hasSony ? LMSE_GLYPH_PLAYSTATION : LMSE_GLYPH_XBOX;
            std::lock_guard<std::mutex> lock(g_mutex);
            g_hidScanDone = true;
            g_lastHidScanMs = nowMs;
            g_sonyHidDetected = hasSony;
            for (int i = 0; i < kMaxGamepads; ++i) {
                g_pads[static_cast<std::size_t>(i)].hardwareGlyph = detectedGlyph;
                g_pads[static_cast<std::size_t>(i)].state.glyphType = static_cast<int>(detectedGlyph);
            }
        }
    }
#endif
}

// =========================================================================
// Timed Rumble Manager
// =========================================================================

bool SetRumble(int padIndex, float leftMotor, float rightMotor,
               std::uint32_t durationMs, std::uint64_t nowMs) {
    if (padIndex < 0 || padIndex >= kMaxGamepads) {
        return false;
    }

    const float left = Clamp01(leftMotor);
    const float right = Clamp01(rightMotor);
    if (durationMs == 0u || (left <= 0.0f && right <= 0.0f)) {
        return StopRumble(padIndex);
    }

    const std::uint32_t clampedDur = (durationMs > kMaxRumbleDurationMs) ? kMaxRumbleDurationMs : durationMs;
    const std::uint16_t leftWord = MotorFloatToWord(left);
    const std::uint16_t rightWord = MotorFloatToWord(right);
    const std::uint32_t bit = 1u << static_cast<std::uint32_t>(padIndex);

    RumbleHardwareSink sinkCopy = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        PadSlot& slot = g_pads[static_cast<std::size_t>(padIndex)];
        slot.rumble.active = true;
        slot.rumble.left = left;
        slot.rumble.right = right;
        slot.rumble.endMs = nowMs + static_cast<std::uint64_t>(clampedDur);
        sinkCopy = g_testRumbleSink;
        g_activeRumbleMask.fetch_or(bit, std::memory_order_acq_rel);
    }

    WriteHardwareRumble(padIndex, leftWord, rightWord, sinkCopy);
    return true;
}

bool StopRumble(int padIndex) {
    if (padIndex == -1) {
        StopAllRumble();
        return true;
    }
    if (padIndex < 0 || padIndex >= kMaxGamepads) {
        return false;
    }

    const std::uint32_t bit = 1u << static_cast<std::uint32_t>(padIndex);
    RumbleHardwareSink sinkCopy = nullptr;
    bool wasActive = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        PadSlot& slot = g_pads[static_cast<std::size_t>(padIndex)];
        wasActive = slot.rumble.active;
        slot.rumble = RumbleState{};
        sinkCopy = g_testRumbleSink;
        g_activeRumbleMask.fetch_and(~bit, std::memory_order_acq_rel);
    }

    if (wasActive || IsPadConnected(padIndex)) {
        WriteHardwareRumble(padIndex, 0u, 0u, sinkCopy);
    }
    return true;
}

void StopAllRumble() {
    std::array<bool, static_cast<std::size_t>(kMaxGamepads)> needsWrite{};
    RumbleHardwareSink sinkCopy = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        sinkCopy = g_testRumbleSink;
        for (int i = 0; i < kMaxGamepads; ++i) {
            PadSlot& slot = g_pads[static_cast<std::size_t>(i)];
            if (slot.rumble.active) {
                needsWrite[static_cast<std::size_t>(i)] = true;
                slot.rumble = RumbleState{};
            }
        }
        g_activeRumbleMask.store(0u, std::memory_order_release);
    }

    for (int i = 0; i < kMaxGamepads; ++i) {
        if (needsWrite[static_cast<std::size_t>(i)]) {
            WriteHardwareRumble(i, 0u, 0u, sinkCopy);
        }
    }
}

void TickRumble(std::uint64_t nowMs) {
    // Lock-free atomic fast-path when no rumble is active
    if (g_activeRumbleMask.load(std::memory_order_acquire) == 0u) {
        return;
    }

    std::array<bool, static_cast<std::size_t>(kMaxGamepads)> expired{};
    RumbleHardwareSink sinkCopy = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        sinkCopy = g_testRumbleSink;
        std::uint32_t remainingMask = 0u;
        for (int i = 0; i < kMaxGamepads; ++i) {
            PadSlot& slot = g_pads[static_cast<std::size_t>(i)];
            if (!slot.rumble.active) continue;
            if (nowMs >= slot.rumble.endMs) {
                slot.rumble = RumbleState{};
                expired[static_cast<std::size_t>(i)] = true;
            } else {
                remainingMask |= (1u << static_cast<std::uint32_t>(i));
            }
        }
        g_activeRumbleMask.store(remainingMask, std::memory_order_release);
    }

    for (int i = 0; i < kMaxGamepads; ++i) {
        if (expired[static_cast<std::size_t>(i)]) {
            WriteHardwareRumble(i, 0u, 0u, sinkCopy);
        }
    }
}

RumbleState GetRumbleState(int padIndex) {
    if (padIndex < 0 || padIndex >= kMaxGamepads) {
        return RumbleState{};
    }
    if ((g_activeRumbleMask.load(std::memory_order_acquire) &
         (1u << static_cast<std::uint32_t>(padIndex))) == 0u) {
        return RumbleState{};
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_pads[static_cast<std::size_t>(padIndex)].rumble;
}

// =========================================================================
// Aim-Assist Configuration & Lifecycle
// =========================================================================

bool SetAimAssistConfig(bool enabled, float strength, float maxRange) {
    const float clampedStrength = Clamp01(strength);
    const float clampedRange = ClampRange(maxRange, 0.0f, 16384.0f);

    std::lock_guard<std::mutex> lock(g_mutex);
    g_aimAssist.enabled = enabled;
    g_aimAssist.strength = clampedStrength;
    g_aimAssist.maxRange = clampedRange;
    g_aimAssistEnabled.store(enabled, std::memory_order_release);
    return true;
}

AimAssistConfig GetAimAssistConfig() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_aimAssist;
}

void SetRumbleHardwareSinkForTest(RumbleHardwareSink sink) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_testRumbleSink = sink;
}

void ResetForMapShutdown() {
    StopAllRumble();
    std::lock_guard<std::mutex> lock(g_mutex);
    g_aimAssist = AimAssistConfig{};
    g_aimAssistEnabled.store(false, std::memory_order_release);
    for (auto& slot : g_pads) {
        slot.state.lx = 0.0f;
        slot.state.ly = 0.0f;
        slot.state.rx = 0.0f;
        slot.state.ry = 0.0f;
        slot.state.lt = 0.0f;
        slot.state.rt = 0.0f;
        slot.state.buttonsMask = LMSE_GAMEPAD_BTN_NONE;
    }
}

void ResetAllForTest() {
    StopAllRumble();
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& slot : g_pads) {
        slot = PadSlot{};
        slot.state.structSize = sizeof(LmseGamepadState);
    }
    g_deadzone = DeadzoneConfig{};
    g_aimAssist = AimAssistConfig{};
    g_lastKbmActivityMs = 0u;
    g_lastGamepadActivityMs = 0u;
    g_lastHidScanMs = 0u;
    g_hidScanDone = false;
    g_sonyHidDetected = false;
    g_testRumbleSink = nullptr;
    g_connectedMask.store(0u, std::memory_order_release);
    g_activeRumbleMask.store(0u, std::memory_order_release);
    g_activeGlyph.store(LMSE_GLYPH_KEYBOARD_MOUSE, std::memory_order_release);
    g_aimAssistEnabled.store(false, std::memory_order_release);
}

} // namespace se::gamepad
