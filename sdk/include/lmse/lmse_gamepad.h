#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(__has_include)
#  if __has_include("lmse_plugin.h")
#    include "lmse_plugin.h"
#  else
#    include "lmse/lmse_plugin.h"
#  endif
#else
#  include "lmse_plugin.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define LMSE_MAX_GAMEPADS 4u

/* Normalized gamepad button bitmask (1:1 with XInput wButtons layout) */
#define LMSE_GAMEPAD_BTN_NONE       0x0000u
#define LMSE_GAMEPAD_BTN_DPAD_UP    0x0001u
#define LMSE_GAMEPAD_BTN_DPAD_DOWN  0x0002u
#define LMSE_GAMEPAD_BTN_DPAD_LEFT  0x0004u
#define LMSE_GAMEPAD_BTN_DPAD_RIGHT 0x0008u
#define LMSE_GAMEPAD_BTN_START      0x0010u
#define LMSE_GAMEPAD_BTN_BACK       0x0020u
#define LMSE_GAMEPAD_BTN_LS         0x0040u
#define LMSE_GAMEPAD_BTN_RS         0x0080u
#define LMSE_GAMEPAD_BTN_LB         0x0100u
#define LMSE_GAMEPAD_BTN_RB         0x0200u
#define LMSE_GAMEPAD_BTN_A          0x1000u
#define LMSE_GAMEPAD_BTN_B          0x2000u
#define LMSE_GAMEPAD_BTN_X          0x4000u
#define LMSE_GAMEPAD_BTN_Y          0x8000u
#define LMSE_GAMEPAD_BTN_ALL        0xF3FFu

typedef enum LmseInputGlyphType {
    LMSE_GLYPH_KEYBOARD_MOUSE = 0,
    LMSE_GLYPH_XBOX = 1,
    LMSE_GLYPH_PLAYSTATION = 2
} LmseInputGlyphType;

typedef struct LmseGamepadState {
    uint32_t structSize;
    int connected;
    int glyphType;
    float lx;
    float ly;
    float rx;
    float ry;
    float lt;
    float rt;
    uint32_t buttonsMask;
} LmseGamepadState;

typedef struct LmseGamepadApi {
    uint32_t structSize;
    int  (LMSE_CALL* GetState)(int padIndex, LmseGamepadState* outState);
    int  (LMSE_CALL* GetActiveGlyphType)(void);
    int  (LMSE_CALL* SetRumble)(int padIndex, float leftMotor, float rightMotor, uint32_t durationMs);
    void (LMSE_CALL* StopRumble)(int padIndex);
    int  (LMSE_CALL* SetAimAssist)(int enabled, float strength, float maxRange);
} LmseGamepadApi;

#ifdef __cplusplus
}
#endif
