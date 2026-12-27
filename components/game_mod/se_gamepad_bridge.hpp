#pragma once

#include "cscr_main.h"
#include "../../sdk/include/lmse/lmse_gamepad.h"

#include <cstdint>

void SE_RegisterGamepadBuiltins();
void SE_GamepadPollFrame(std::uint64_t nowMs);
void SE_GamepadFeedImGui(void* imguiIoPtr);
void SE_ShutdownGamepad();
const LmseGamepadApi* SE_GetGamepadApi();
