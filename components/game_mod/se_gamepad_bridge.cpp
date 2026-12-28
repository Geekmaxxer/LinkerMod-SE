#include "stdafx.h"
#include "se_gamepad_bridge.hpp"
#include "se_script_vm.hpp"

#include "../se_core/se_gamepad.hpp"
#include "../se_core/se_input_state.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_script_registry.hpp"

#include "../shared/imgui/imgui.h"

#include <cmath>
#include <cstdint>
#include <limits>

namespace {

int SafeFloatToInt(float v, int fallback) noexcept {
    if (!std::isfinite(v)) return fallback;
    const double d = static_cast<double>(v);
    if (d >= static_cast<double>((std::numeric_limits<int>::max)())) {
        return (std::numeric_limits<int>::max)();
    }
    if (d <= static_cast<double>((std::numeric_limits<int>::min)())) {
        return (std::numeric_limits<int>::min)();
    }
    return static_cast<int>(d);
}

bool TryReadFiniteFloatArg(scriptInstance_t inst, unsigned int index, float& outVal) {
    if (se::vm::GetNumParam(inst) <= index) return false;
    const int ty = se::vm::GetType(index, inst);
    if (ty == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(index, inst);
        if (!std::isfinite(v)) return false;
        outVal = v;
        return true;
    }
    if (ty == se::vm::kVarInteger) {
        outVal = static_cast<float>(se::vm::GetInt(index, inst));
        return true;
    }
    return false;
}

bool ReadOptionalFiniteFloatArg(scriptInstance_t inst, unsigned int index, float fallback, float& outVal) {
    if (se::vm::GetNumParam(inst) <= index || se::vm::GetType(index, inst) == se::vm::kVarUndefined) {
        outVal = fallback;
        return true;
    }
    return TryReadFiniteFloatArg(inst, index, outVal);
}

int ReadIntArg(scriptInstance_t inst, unsigned int index, int fallback) {
    if (se::vm::GetNumParam(inst) <= index) return fallback;
    const int ty = se::vm::GetType(index, inst);
    if (ty == se::vm::kVarInteger) {
        return se::vm::GetInt(index, inst);
    }
    if (ty == se::vm::kVarFloat) {
        return SafeFloatToInt(se::vm::GetFloat(index, inst), fallback);
    }
    return fallback;
}

const char* ReadStringArg(scriptInstance_t inst, unsigned int index) {
    if (se::vm::GetNumParam(inst) <= index) return nullptr;
    const int ty = se::vm::GetType(index, inst);
    if (ty != se::vm::kVarString && ty != se::vm::kVarIString) {
        return nullptr;
    }
    return se::vm::GetString(index, inst);
}

std::uint64_t CurrentClockMs() {
    return static_cast<std::uint64_t>(GetTickCount64());
}

// =========================================================================
// GSC / CSC Gamepad Builtins
// =========================================================================

// SE_GetGamepadConnected([padIndex]) -> bool
template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetGamepadConnected() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    const int padIndex = (n >= 1u) ? ReadIntArg(Inst, 0u, 0) : 0;
    se::vm::AddInt(se::gamepad::IsPadConnected(padIndex) ? 1 : 0, Inst);
}

// SE_GetGamepadType() -> string ("keyboard_mouse", "xbox", "playstation")
template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetGamepadType() {
    se::vm::AddString(se::gamepad::GetActiveGlyphTypeName(), Inst);
}

// SE_GetGamepadAxis(axisName[, padIndex]) -> float
template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetGamepadAxis() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n < 1u) {
        se::vm::AddFloat(0.0f, Inst);
        return;
    }
    const char* axisName = ReadStringArg(Inst, 0u);
    const int padIndex = (n >= 2u) ? ReadIntArg(Inst, 1u, 0) : 0;
    const float val = axisName ? se::gamepad::GetAxisValue(padIndex, axisName) : 0.0f;
    se::vm::AddFloat(val, Inst);
}

// SE_GetGamepadButton(btnName[, padIndex]) -> bool
template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetGamepadButton() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n < 1u) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* btnName = ReadStringArg(Inst, 0u);
    const int padIndex = (n >= 2u) ? ReadIntArg(Inst, 1u, 0) : 0;
    const bool down = btnName && se::gamepad::GetButtonState(padIndex, btnName);
    se::vm::AddInt(down ? 1 : 0, Inst);
}

// SE_SetRumble(left, right, durationMs[, padIndex]) -> bool
template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetRumble() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n < 3u) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float left = 0.0f;
    float right = 0.0f;
    if (!TryReadFiniteFloatArg(Inst, 0u, left) || !TryReadFiniteFloatArg(Inst, 1u, right)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int durRaw = ReadIntArg(Inst, 2u, 0);
    const std::uint32_t durationMs = (durRaw > 0) ? static_cast<std::uint32_t>(durRaw) : 0u;
    const int padIndex = (n >= 4u) ? ReadIntArg(Inst, 3u, 0) : 0;
    const bool ok = se::gamepad::SetRumble(padIndex, left, right, durationMs, CurrentClockMs());
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

// SE_StopRumble([padIndex]) -> bool
template <scriptInstance_t Inst>
void __cdecl Builtin_SE_StopRumble() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    const int padIndex = (n >= 1u) ? ReadIntArg(Inst, 0u, 0) : 0;
    const bool ok = se::gamepad::StopRumble(padIndex);
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

// SE_SetGamepadAimAssist(enabled[, strength, maxRange]) -> bool
template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetGamepadAimAssist() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n < 1u) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const bool enabled = ReadIntArg(Inst, 0u, 0) != 0;
    const se::gamepad::AimAssistConfig cur = se::gamepad::GetAimAssistConfig();
    float strength = cur.strength;
    float maxRange = cur.maxRange;
    if (!ReadOptionalFiniteFloatArg(Inst, 1u, cur.strength, strength) ||
        !ReadOptionalFiniteFloatArg(Inst, 2u, cur.maxRange, maxRange)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const bool ok = se::gamepad::SetAimAssistConfig(enabled, strength, maxRange);
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

// =========================================================================
// LmseGamepadApi Implementation (Native C11/C++20 Plugin SDK)
// =========================================================================

int LMSE_CALL Api_GetState(int padIndex, LmseGamepadState* outState) {
    if (!outState) return 0;
    if (outState->structSize != 0u && outState->structSize < sizeof(LmseGamepadState)) {
        return 0;
    }
    return se::gamepad::GetPadState(padIndex, *outState) ? 1 : 0;
}

int LMSE_CALL Api_GetActiveGlyphType() {
    return static_cast<int>(se::gamepad::GetActiveGlyphType());
}

int LMSE_CALL Api_SetRumble(int padIndex, float leftMotor, float rightMotor, uint32_t durationMs) {
    return se::gamepad::SetRumble(padIndex, leftMotor, rightMotor, durationMs, CurrentClockMs()) ? 1 : 0;
}

void LMSE_CALL Api_StopRumble(int padIndex) {
    se::gamepad::StopRumble(padIndex);
}

int LMSE_CALL Api_SetAimAssist(int enabled, float strength, float maxRange) {
    return se::gamepad::SetAimAssistConfig(enabled != 0, strength, maxRange) ? 1 : 0;
}

const LmseGamepadApi g_gamepadApi = {
    sizeof(LmseGamepadApi),
    &Api_GetState,
    &Api_GetActiveGlyphType,
    &Api_SetRumble,
    &Api_StopRumble,
    &Api_SetAimAssist,
};

} // namespace

// =========================================================================
// Public Coordinator Entry Points
// =========================================================================

void SE_RegisterGamepadBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };

    regBoth("se_getgamepadconnected",
            (void*)&Builtin_SE_GetGamepadConnected<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_GetGamepadConnected<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getgamepadtype",
            (void*)&Builtin_SE_GetGamepadType<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_GetGamepadType<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getgamepadaxis",
            (void*)&Builtin_SE_GetGamepadAxis<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_GetGamepadAxis<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getgamepadbutton",
            (void*)&Builtin_SE_GetGamepadButton<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_GetGamepadButton<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setrumble",
            (void*)&Builtin_SE_SetRumble<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_SetRumble<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_stoprumble",
            (void*)&Builtin_SE_StopRumble<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_StopRumble<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setgamepadaimassist",
            (void*)&Builtin_SE_SetGamepadAimAssist<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_SetGamepadAimAssist<SCRIPTINSTANCE_CLIENT>);

    se::script_reg::RegisterFeature("gamepad");
    se::script_reg::RegisterFeature("gamepad_rumble");
    se::log::Info("gamepad", "registered 7 SE_Gamepad/Rumble GSC/CSC builtins");
}

void SE_GamepadPollFrame(std::uint64_t nowMs) {
    se::gamepad::PollAll(nowMs);

    // Zero-overhead fast-path when no gamepad is connected
    const int primaryPad = se::gamepad::GetPrimaryConnectedPad();
    if (primaryPad < 0) {
        return;
    }

    if (se::gamepad::GetActiveGlyphType() != LMSE_GLYPH_KEYBOARD_MOUSE) {
        LmseGamepadState st{};
        if (se::gamepad::GetPadState(primaryPad, st) && st.connected) {
            se::input::UpdateAxes(st.lx, st.ly, st.rx, st.ry, st.lt, st.rt);
        }
    }
}

void SE_GamepadFeedImGui(void* imguiIoPtr) {
    if (!imguiIoPtr) return;

    auto* io = static_cast<ImGuiIO*>(imguiIoPtr);
    const int primaryPad = se::gamepad::GetPrimaryConnectedPad();
    if (primaryPad < 0) {
        io->BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
        io->ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
        return;
    }

    LmseGamepadState st{};
    if (!se::gamepad::GetPadState(primaryPad, st) || !st.connected) {
        io->BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
        io->ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
        return;
    }

    io->BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io->ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;

    const std::uint32_t btns = st.buttonsMask;
    auto feedBtn = [io, btns](ImGuiKey key, std::uint32_t mask) {
        io->AddKeyEvent(key, (btns & mask) != 0u);
    };
    auto feedAnalog = [io](ImGuiKey key, float val) {
        const float clamped = (val < 0.0f) ? 0.0f : ((val > 1.0f) ? 1.0f : val);
        io->AddKeyAnalogEvent(key, clamped > 0.05f, clamped);
    };

    feedBtn(ImGuiKey_GamepadStart,     LMSE_GAMEPAD_BTN_START);
    feedBtn(ImGuiKey_GamepadBack,      LMSE_GAMEPAD_BTN_BACK);
    feedBtn(ImGuiKey_GamepadFaceDown,  LMSE_GAMEPAD_BTN_A);
    feedBtn(ImGuiKey_GamepadFaceRight, LMSE_GAMEPAD_BTN_B);
    feedBtn(ImGuiKey_GamepadFaceLeft,  LMSE_GAMEPAD_BTN_X);
    feedBtn(ImGuiKey_GamepadFaceUp,    LMSE_GAMEPAD_BTN_Y);
    feedBtn(ImGuiKey_GamepadDpadLeft,  LMSE_GAMEPAD_BTN_DPAD_LEFT);
    feedBtn(ImGuiKey_GamepadDpadRight, LMSE_GAMEPAD_BTN_DPAD_RIGHT);
    feedBtn(ImGuiKey_GamepadDpadUp,    LMSE_GAMEPAD_BTN_DPAD_UP);
    feedBtn(ImGuiKey_GamepadDpadDown,  LMSE_GAMEPAD_BTN_DPAD_DOWN);
    feedBtn(ImGuiKey_GamepadL1,        LMSE_GAMEPAD_BTN_LB);
    feedBtn(ImGuiKey_GamepadR1,        LMSE_GAMEPAD_BTN_RB);
    feedBtn(ImGuiKey_GamepadL3,        LMSE_GAMEPAD_BTN_LS);
    feedBtn(ImGuiKey_GamepadR3,        LMSE_GAMEPAD_BTN_RS);

    feedAnalog(ImGuiKey_GamepadL2, st.lt);
    feedAnalog(ImGuiKey_GamepadR2, st.rt);

    feedAnalog(ImGuiKey_GamepadLStickLeft,  (st.lx < 0.0f) ? -st.lx : 0.0f);
    feedAnalog(ImGuiKey_GamepadLStickRight, (st.lx > 0.0f) ?  st.lx : 0.0f);
    feedAnalog(ImGuiKey_GamepadLStickUp,    (st.ly > 0.0f) ?  st.ly : 0.0f);
    feedAnalog(ImGuiKey_GamepadLStickDown,  (st.ly < 0.0f) ? -st.ly : 0.0f);

    feedAnalog(ImGuiKey_GamepadRStickLeft,  (st.rx < 0.0f) ? -st.rx : 0.0f);
    feedAnalog(ImGuiKey_GamepadRStickRight, (st.rx > 0.0f) ?  st.rx : 0.0f);
    feedAnalog(ImGuiKey_GamepadRStickUp,    (st.ry > 0.0f) ?  st.ry : 0.0f);
    feedAnalog(ImGuiKey_GamepadRStickDown,  (st.ry < 0.0f) ? -st.ry : 0.0f);
}

void SE_ShutdownGamepad() {
    se::gamepad::ResetForMapShutdown();
    se::log::Info("gamepad", "gamepad subsystem reset for map shutdown");
}

const LmseGamepadApi* SE_GetGamepadApi() {
    return &g_gamepadApi;
}
