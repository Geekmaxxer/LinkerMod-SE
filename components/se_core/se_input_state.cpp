#include "se_input_state.hpp"

#include <array>
#include <atomic>
#include <cctype>
#include <mutex>
#include <string>

namespace se::input {
namespace {

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

float ClampRange(float v, float lo, float hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

std::atomic<bool> g_cursorMode{false};
std::atomic<std::uint32_t> g_consumeMask{kConsumeNone};
std::atomic<bool> g_lastGamepad{false};

std::mutex g_inputMutex;
float g_cursorX = 0.0f;
float g_cursorY = 0.0f;
float g_mouseDx = 0.0f;
float g_mouseDy = 0.0f;
int g_scrollDelta = 0;
std::array<bool, 256> g_keyDown{};
std::array<float, 6> g_axes{}; // lx, ly, rx, ry, lt, rt

} // namespace

std::uint32_t ParseConsumeAction(std::string_view action) {
    const std::string low = ToLowerAscii(action);
    if (low == "all") return kConsumeAll;
    if (low == "move" || low == "movement") return kConsumeMove;
    if (low == "look" || low == "mouse") return kConsumeLook;
    if (low == "attack" || low == "fire") return kConsumeAttack;
    if (low == "ads" || low == "aim") return kConsumeAds;
    if (low == "jump") return kConsumeJump;
    if (low == "crouch") return kConsumeCrouch;
    if (low == "prone") return kConsumeProne;
    if (low == "sprint") return kConsumeSprint;
    if (low == "use" || low == "interact") return kConsumeUse;
    if (low == "reload") return kConsumeReload;
    if (low == "melee") return kConsumeMelee;
    if (low == "frag" || low == "lethal") return kConsumeFrag;
    if (low == "tactical" || low == "smoke") return kConsumeTactical;
    return kConsumeNone;
}

void SetCursorMode(bool enabled) {
    g_cursorMode.store(enabled, std::memory_order_release);
}

bool GetCursorMode() {
    return g_cursorMode.load(std::memory_order_acquire);
}

void OnMouseEvent(int clientX, int clientY, int dx, int dy) {
    if (dx != 0 || dy != 0) {
        g_lastGamepad.store(false, std::memory_order_release);
    }
    std::lock_guard<std::mutex> lock(g_inputMutex);
    g_cursorX = static_cast<float>(clientX);
    g_cursorY = static_cast<float>(clientY);
    g_mouseDx += static_cast<float>(dx);
    g_mouseDy += static_cast<float>(dy);
}

void GetCursorPos(float& outX, float& outY) {
    std::lock_guard<std::mutex> lock(g_inputMutex);
    outX = g_cursorX;
    outY = g_cursorY;
}

void ConsumeMouseDelta(float& outDx, float& outDy) {
    std::lock_guard<std::mutex> lock(g_inputMutex);
    outDx = g_mouseDx;
    outDy = g_mouseDy;
    g_mouseDx = 0.0f;
    g_mouseDy = 0.0f;
}

void OnMouseScroll(int notches) {
    std::lock_guard<std::mutex> lock(g_inputMutex);
    g_scrollDelta += notches;
}

int ConsumeMouseScroll() {
    std::lock_guard<std::mutex> lock(g_inputMutex);
    const int d = g_scrollDelta;
    g_scrollDelta = 0;
    return d;
}

void OnKeyEvent(int key, bool down) {
    if (key < 0 || key >= 256) return;
    if (down) {
        g_lastGamepad.store(false, std::memory_order_release);
    }
    std::lock_guard<std::mutex> lock(g_inputMutex);
    g_keyDown[static_cast<std::size_t>(key)] = down;
}

bool IsKeyDown(int key) {
    if (key < 0 || key >= 256) return false;
    std::lock_guard<std::mutex> lock(g_inputMutex);
    return g_keyDown[static_cast<std::size_t>(key)];
}

bool SetConsumeInput(std::string_view action, bool consumed) {
    const std::uint32_t bits = ParseConsumeAction(action);
    if (bits == kConsumeNone) return false;
    if (consumed) {
        g_consumeMask.fetch_or(bits, std::memory_order_acq_rel);
    } else {
        g_consumeMask.fetch_and(~bits, std::memory_order_acq_rel);
    }
    return true;
}

bool IsInputConsumed(std::string_view action) {
    const std::uint32_t bits = ParseConsumeAction(action);
    if (bits == kConsumeNone) return false;
    const std::uint32_t cur = g_consumeMask.load(std::memory_order_acquire);
    return (cur & bits) == bits;
}

std::uint32_t GetConsumeMask() {
    return g_consumeMask.load(std::memory_order_acquire);
}

void ResetConsumedInput() {
    g_consumeMask.store(kConsumeNone, std::memory_order_release);
}

void UpdateAxes(float lx, float ly, float rx, float ry, float lt, float rt) {
    if (lx != 0.0f || ly != 0.0f || rx != 0.0f || ry != 0.0f || lt > 0.05f || rt > 0.05f) {
        g_lastGamepad.store(true, std::memory_order_release);
    }
    std::lock_guard<std::mutex> lock(g_inputMutex);
    g_axes[0] = ClampRange(lx, -1.0f, 1.0f);
    g_axes[1] = ClampRange(ly, -1.0f, 1.0f);
    g_axes[2] = ClampRange(rx, -1.0f, 1.0f);
    g_axes[3] = ClampRange(ry, -1.0f, 1.0f);
    g_axes[4] = ClampRange(lt, 0.0f, 1.0f);
    g_axes[5] = ClampRange(rt, 0.0f, 1.0f);
}

float GetAxis(std::string_view axisName) {
    const std::string low = ToLowerAscii(axisName);
    std::lock_guard<std::mutex> lock(g_inputMutex);
    if (low == "lx" || low == "left_x") return g_axes[0];
    if (low == "ly" || low == "left_y") return g_axes[1];
    if (low == "rx" || low == "right_x") return g_axes[2];
    if (low == "ry" || low == "right_y") return g_axes[3];
    if (low == "lt" || low == "left_trigger") return g_axes[4];
    if (low == "rt" || low == "right_trigger") return g_axes[5];
    return 0.0f;
}

void SetLastInputDevice(bool isGamepad) {
    g_lastGamepad.store(isGamepad, std::memory_order_release);
}

const char* GetLastInputDevice() {
    return g_lastGamepad.load(std::memory_order_acquire) ? "gamepad" : "keyboard_mouse";
}

void ResetForMapShutdown() {
    g_cursorMode.store(false, std::memory_order_release);
    g_consumeMask.store(kConsumeNone, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_inputMutex);
    g_mouseDx = 0.0f;
    g_mouseDy = 0.0f;
    g_scrollDelta = 0;
    g_keyDown.fill(false);
    g_axes.fill(0.0f);
}

} // namespace se::input
