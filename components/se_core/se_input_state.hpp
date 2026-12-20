#pragma once

#include <cstdint>
#include <string_view>

namespace se::input {

constexpr std::uint32_t kConsumeNone     = 0u;
constexpr std::uint32_t kConsumeMove     = 1u << 0;
constexpr std::uint32_t kConsumeLook     = 1u << 1;
constexpr std::uint32_t kConsumeAttack   = 1u << 2;
constexpr std::uint32_t kConsumeAds      = 1u << 3;
constexpr std::uint32_t kConsumeJump     = 1u << 4;
constexpr std::uint32_t kConsumeCrouch   = 1u << 5;
constexpr std::uint32_t kConsumeProne    = 1u << 6;
constexpr std::uint32_t kConsumeSprint   = 1u << 7;
constexpr std::uint32_t kConsumeUse      = 1u << 8;
constexpr std::uint32_t kConsumeReload   = 1u << 9;
constexpr std::uint32_t kConsumeMelee    = 1u << 10;
constexpr std::uint32_t kConsumeFrag     = 1u << 11;
constexpr std::uint32_t kConsumeTactical = 1u << 12;
constexpr std::uint32_t kConsumeAll      = 0xFFFFFFFFu;

std::uint32_t ParseConsumeAction(std::string_view action);

void SetCursorMode(bool enabled);
bool GetCursorMode();

void OnMouseEvent(int clientX, int clientY, int dx, int dy);
void GetCursorPos(float& outX, float& outY);
void ConsumeMouseDelta(float& outDx, float& outDy);

void OnMouseScroll(int notches);
int ConsumeMouseScroll();

void OnKeyEvent(int key, bool down);
bool IsKeyDown(int key);

bool SetConsumeInput(std::string_view action, bool consumed);
bool IsInputConsumed(std::string_view action);
std::uint32_t GetConsumeMask();
void ResetConsumedInput();

void UpdateAxes(float lx, float ly, float rx, float ry, float lt, float rt);
float GetAxis(std::string_view axisName);

void SetLastInputDevice(bool isGamepad);
const char* GetLastInputDevice();

void ResetForMapShutdown();

} // namespace se::input
