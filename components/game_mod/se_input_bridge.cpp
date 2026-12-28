#include "stdafx.h"
#include "se_input_bridge.hpp"
#include "se_coop_bridge.hpp"
#include "../se_core/se_gamepad.hpp"
#include <chrono>
#include "se_script_vm.hpp"

#include "../se_core/se_input_state.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_script_registry.hpp"

#include <cmath>
#include <cstdint>
#include <limits>

namespace {

using IN_ShowCursor_t = int(__cdecl*)(BOOL bShow);
using CL_MouseEvent_t = int(__cdecl*)(int clientX, int clientY, int deltaX, int deltaY);
using CL_FinishMove_t = char(__thiscall*)(char* cmd);

int SafeFloatToInt(float v, int defVal) {
    if (!std::isfinite(v)) return defVal;
    const double d = static_cast<double>(v);
    constexpr double kMaxI = static_cast<double>((std::numeric_limits<int>::max)());
    constexpr double kMinI = static_cast<double>((std::numeric_limits<int>::min)());
    if (d >= kMaxI) return (std::numeric_limits<int>::max)();
    if (d <= kMinI) return (std::numeric_limits<int>::min)();
    return static_cast<int>(d);
}

bool ReadIntArgSafe(scriptInstance_t inst, unsigned int idx, int& outVal) {
    if (se::vm::GetNumParam(inst) <= idx) return false;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) {
        outVal = se::vm::GetInt(idx, inst);
        return true;
    }
    if (t == se::vm::kVarFloat) {
        const float f = se::vm::GetFloat(idx, inst);
        if (!std::isfinite(f)) return false;
        outVal = SafeFloatToInt(f, 0);
        return true;
    }
    return false;
}

const char* ReadStringArgSafe(scriptInstance_t inst, unsigned int idx) {
    if (se::vm::GetNumParam(inst) <= idx) return nullptr;
    const int t = se::vm::GetType(idx, inst);
    if (t != se::vm::kVarString && t != se::vm::kVarIString) return nullptr;
    return se::vm::GetString(idx, inst);
}

const auto kIN_ShowCursor = reinterpret_cast<IN_ShowCursor_t>(0x00683C50u);
constexpr std::uintptr_t kKeyCatchersAddr = 0x02910160u;

CL_MouseEvent_t CL_MouseEvent_o = nullptr;
CL_FinishMove_t CL_FinishMove_o = nullptr;
bool g_inputHooksInstalled = false;

// =========================================================================
// Dynamic XInput Loader (zero hard DLL dependency)
// =========================================================================

struct SE_XINPUT_GAMEPAD {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};

struct SE_XINPUT_STATE {
    DWORD dwPacketNumber;
    SE_XINPUT_GAMEPAD Gamepad;
};

using XInputGetState_t = DWORD(WINAPI*)(DWORD dwUserIndex, SE_XINPUT_STATE* pState);
XInputGetState_t g_pXInputGetState = nullptr;
bool g_xinputProbed = false;

void PollXInputAxes() {
    if (!g_xinputProbed) {
        g_xinputProbed = true;
        static constexpr const wchar_t* kDlls[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
        for (const wchar_t* dll : kDlls) {
            HMODULE mod = LoadLibraryW(dll);
            if (mod) {
                g_pXInputGetState = reinterpret_cast<XInputGetState_t>(GetProcAddress(mod, "XInputGetState"));
                if (g_pXInputGetState) break;
            }
        }
    }
    if (!g_pXInputGetState) {
        se::input::UpdateAxes(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    SE_XINPUT_STATE st{};
    if (g_pXInputGetState(0, &st) != ERROR_SUCCESS) {
        se::input::UpdateAxes(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    auto normStick = [](SHORT v, SHORT dz) -> float {
        const int iv = static_cast<int>(v);
        if (iv > -dz && iv < dz) return 0.0f;
        const float f = (iv > 0)
            ? (static_cast<float>(iv - dz) / static_cast<float>(32767 - dz))
            : (static_cast<float>(iv + dz) / static_cast<float>(32768 - dz));
        return (f < -1.0f) ? -1.0f : ((f > 1.0f) ? 1.0f : f);
    };
    auto normTrig = [](BYTE v) -> float {
        if (v < 30u) return 0.0f;
        return static_cast<float>(v - 30u) / 225.0f;
    };
    se::input::UpdateAxes(
        normStick(st.Gamepad.sThumbLX, 7849),
        normStick(st.Gamepad.sThumbLY, 7849),
        normStick(st.Gamepad.sThumbRX, 8689),
        normStick(st.Gamepad.sThumbRY, 8689),
        normTrig(st.Gamepad.bLeftTrigger),
        normTrig(st.Gamepad.bRightTrigger));
}

// =========================================================================
// Retail Hooks: CL_MouseEvent (0x0041EE50) & CL_FinishMove (0x00881540)
// =========================================================================

int __cdecl hk_CL_MouseEvent(int clientX, int clientY, int deltaX, int deltaY) {
    se::input::OnMouseEvent(clientX, clientY, deltaX, deltaY);

    // L5-03: Never swallow mouse events when stock UI/Pause Menu or console key catchers are active.
    if ((*reinterpret_cast<const std::uint32_t*>(kKeyCatchersAddr) & 0x50u) != 0u) {
        return CL_MouseEvent_o(clientX, clientY, deltaX, deltaY);
    }

    if (se::input::GetCursorMode()) {
        kIN_ShowCursor(TRUE);
        return 0; // Free cursor: prevent IN_MouseMove from re-centering mouse
    }

    const std::uint32_t mask = se::input::GetConsumeMask();
    if ((mask & se::input::kConsumeLook) != 0u) {
        return CL_MouseEvent_o(clientX, clientY, 0, 0);
    }

    return CL_MouseEvent_o(clientX, clientY, deltaX, deltaY);
}

char __fastcall hk_CL_FinishMove(char* cmd, void* /*edx*/) {
    SE_CoopTickClient();
    const char res = CL_FinishMove_o(cmd);

    const std::uint32_t mask = se::input::GetConsumeMask();
    const bool cursor = se::input::GetCursorMode();
    if (mask == se::input::kConsumeNone && !cursor) {
        return res;
    }

    if (!cmd) return res;

    auto* buttonsLo = reinterpret_cast<std::uint32_t*>(cmd + 0x04u);
    auto* buttonsHi = reinterpret_cast<std::uint32_t*>(cmd + 0x08u);

    if (mask == se::input::kConsumeAll) {
        *buttonsLo = 0u;
        *buttonsHi = 0u;
        cmd[0x1Bu] = 0;
        cmd[0x1Cu] = 0;
        return res;
    }

    if (cursor || (mask & se::input::kConsumeAttack) != 0u) {
        *buttonsLo &= ~0x80000000u;
    }
    if (cursor || (mask & se::input::kConsumeAds) != 0u) {
        *buttonsLo &= ~(0x00080000u | 0x00100000u | 0x00000800u);
    }
    if ((mask & se::input::kConsumeSprint) != 0u) {
        *buttonsLo &= ~0x40000000u;
    }
    if ((mask & se::input::kConsumeJump) != 0u) {
        *buttonsLo &= ~0x00200000u;
    }
    if ((mask & se::input::kConsumeCrouch) != 0u) {
        *buttonsLo &= ~0x00400000u;
    }
    if ((mask & se::input::kConsumeProne) != 0u) {
        *buttonsLo &= ~0x00800000u;
    }
    if ((mask & se::input::kConsumeMelee) != 0u) {
        *buttonsLo &= ~0x00040000u;
    }
    if ((mask & se::input::kConsumeFrag) != 0u) {
        *buttonsLo &= ~0x00020000u;
    }
    if ((mask & se::input::kConsumeTactical) != 0u) {
        *buttonsLo &= ~0x00010000u;
    }
    if ((mask & se::input::kConsumeUse) != 0u) {
        *buttonsLo &= ~(0x00000008u | 0x00000080u);
    }
    if ((mask & se::input::kConsumeReload) != 0u) {
        *buttonsLo &= ~(0x00000010u | 0x00000020u);
    }
    if ((mask & se::input::kConsumeMove) != 0u) {
        cmd[0x1Bu] = 0; // forwardmove
        cmd[0x1Cu] = 0; // rightmove
    }
    return res;
}

// =========================================================================
// GSC / CSC Input Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetCursorMode() {
    int rawEnable = 0;
    if (!ReadIntArgSafe(Inst, 0u, rawEnable)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const bool enable = rawEnable != 0;
    se::input::SetCursorMode(enable);
    if (enable) {
        kIN_ShowCursor(TRUE);
    } else {
        const std::uint32_t catchers = *reinterpret_cast<const std::uint32_t*>(kKeyCatchersAddr);
        if ((catchers & 0x50u) == 0u) {
            kIN_ShowCursor(FALSE);
        }
    }
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetCursorMode() {
    se::vm::AddInt(se::input::GetCursorMode() ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetCursorPos() {
    float x = 0.0f, y = 0.0f;
    se::input::GetCursorPos(x, y);
    const float v[3] = {x, y, 0.0f};
    se::vm::AddVector(v, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetMouseDelta() {
    float deltaX = 0.0f, deltaY = 0.0f;
    se::input::ConsumeMouseDelta(deltaX, deltaY);
    const float v[3] = {deltaX, deltaY, 0.0f};
    se::vm::AddVector(v, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetMouseScroll() {
    se::vm::AddInt(se::input::ConsumeMouseScroll(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetAxis() {
    const char* name = ReadStringArgSafe(Inst, 0u);
    if (!name || !*name) {
        se::vm::AddFloat(0.0f, Inst);
        return;
    }
    PollXInputAxes();
    se::vm::AddFloat(se::input::GetAxis(name), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ConsumeInput() {
    const char* action = ReadStringArgSafe(Inst, 0u);
    int rawConsumed = 0;
    if (!action || !*action || !ReadIntArgSafe(Inst, 1u, rawConsumed)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const bool consumed = rawConsumed != 0;
    se::vm::AddInt(se::input::SetConsumeInput(action, consumed) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_IsInputConsumed() {
    const char* action = ReadStringArgSafe(Inst, 0u);
    se::vm::AddInt((action && *action && se::input::IsInputConsumed(action)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ResetConsumedInput() {
    se::input::ResetConsumedInput();
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_IsKeyDown() {
    int key = 0;
    if (!ReadIntArgSafe(Inst, 0u, key)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::input::IsKeyDown(key) ? 1 : 0, Inst);
}

} // namespace

void SE_InstallInputHooks() {
    if (g_inputHooksInstalled) return;
    g_inputHooksInstalled = true;

    auto& guard = se::GlobalPatchGuard();

    static constexpr std::uint8_t kExpClMouseEvent[16] = {
        0xF6, 0x05, 0x60, 0x01, 0x91, 0x02, 0x50, 0x74,
        0x33, 0x6A, 0x00, 0xE8, 0x00, 0x5A, 0x0D, 0x00
    };
    static constexpr std::uint8_t kExpClFinishMove[16] = {
        0x0F, 0xB6, 0x05, 0x7C, 0x1D, 0x91, 0x02, 0x88,
        0x41, 0x18, 0x8A, 0x15, 0x84, 0x1D, 0x91, 0x02
    };

    const bool ok1 = guard.VerifyAndDetour("CL_MouseEvent", 0x0041EE50u,
        kExpClMouseEvent, sizeof(kExpClMouseEvent),
        reinterpret_cast<void*>(&hk_CL_MouseEvent), reinterpret_cast<void**>(&CL_MouseEvent_o));
    const bool ok2 = guard.VerifyAndDetour("CL_FinishMove", 0x00881540u,
        kExpClFinishMove, sizeof(kExpClFinishMove),
        reinterpret_cast<void*>(&hk_CL_FinishMove), reinterpret_cast<void**>(&CL_FinishMove_o));

    se::log::Info("input", "input hooks installed cl_mouse=%d cl_finishmove=%d",
                  ok1 ? 1 : 0, ok2 ? 1 : 0);
}

void SE_RegisterInputBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };

    regBoth("se_setcursormode",     (void*)&Builtin_SE_SetCursorMode<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_SetCursorMode<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getcursormode",     (void*)&Builtin_SE_GetCursorMode<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_GetCursorMode<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getcursorpos",      (void*)&Builtin_SE_GetCursorPos<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_GetCursorPos<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getmousedelta",     (void*)&Builtin_SE_GetMouseDelta<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_GetMouseDelta<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getmousescroll",    (void*)&Builtin_SE_GetMouseScroll<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_GetMouseScroll<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getaxis",           (void*)&Builtin_SE_GetAxis<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_SE_GetAxis<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_consumeinput",      (void*)&Builtin_SE_ConsumeInput<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_ConsumeInput<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_isinputconsumed",   (void*)&Builtin_SE_IsInputConsumed<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_IsInputConsumed<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_resetconsumedinput",(void*)&Builtin_SE_ResetConsumedInput<SCRIPTINSTANCE_SERVER>,(void*)&Builtin_SE_ResetConsumedInput<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_iskeydown",         (void*)&Builtin_SE_IsKeyDown<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_IsKeyDown<SCRIPTINSTANCE_CLIENT>);

    se::script_reg::RegisterFeature("custom_input");
    se::script_reg::RegisterFeature("cursor_mode");
}

void SE_OnInputKeyEvent(int key, bool down) {
    se::input::OnKeyEvent(key, down);
    if (down) {
        const auto nowMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        se::gamepad::NotifyKeyboardMouseActivity(nowMs);
    }
    if (down) {
        if (key == 206) { // K_MWHEELUP
            se::input::OnMouseScroll(+1);
        } else if (key == 205) { // K_MWHEELDOWN
            se::input::OnMouseScroll(-1);
        }
    }
}

void SE_ShutdownInput(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER) return;
    const bool wasCursor = se::input::GetCursorMode();
    se::input::ResetForMapShutdown();
    if (wasCursor) {
        const std::uint32_t catchers = *reinterpret_cast<const std::uint32_t*>(kKeyCatchersAddr);
        if ((catchers & 0x50u) == 0u) {
            kIN_ShowCursor(FALSE);
        }
    }
}
