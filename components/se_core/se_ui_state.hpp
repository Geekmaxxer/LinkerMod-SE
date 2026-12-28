#pragma once

#include "../../sdk/include/lmse/lmse_ui.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace se::ui {

inline constexpr std::size_t kMaxWindows = 128u;
inline constexpr std::size_t kMaxWidgetsPerWindow = 256u;
inline constexpr std::size_t kMaxQueuedEvents = 512u;
inline constexpr std::size_t kMaxPluginCallbacks = 64u;

// Window flags bitmask
inline constexpr std::uint32_t kWinFlagNone         = 0u;
inline constexpr std::uint32_t kWinFlagNoTitleBar   = 1u << 0;
inline constexpr std::uint32_t kWinFlagNoResize     = 1u << 1;
inline constexpr std::uint32_t kWinFlagNoMove       = 1u << 2;
inline constexpr std::uint32_t kWinFlagNoBackground = 1u << 3;
inline constexpr std::uint32_t kWinFlagAutoResize   = 1u << 4;
inline constexpr std::uint32_t kWinFlagNoClose      = 1u << 5;

enum class WidgetKind : std::uint8_t {
    Text = 0,
    Button = 1,
    Slider = 2,
    Checkbox = 3,
    Combo = 4,
    ProgressBar = 5,
    Image = 6,
    Separator = 7,
    TabBar = 8,
    Tab = 9,
    RadialWheel = 10,
};

enum class ValueKind : std::uint8_t {
    None = 0,
    Float = 1,
    Int = 2,
    Bool = 3,
    String = 4,
};

struct Widget {
    std::string id;
    WidgetKind kind = WidgetKind::Text;
    std::string label;
    std::string parent_tab_bar_id;
    std::string parent_tab_id;
    float color[4]{1.0f, 1.0f, 1.0f, 1.0f};
    float w = 0.0f;
    float h = 0.0f;
    float min_val = 0.0f;
    float max_val = 1.0f;
    float float_val = 0.0f;
    int int_val = 0;
    bool bool_val = false;
    float radius = 120.0f;
    std::vector<std::string> items;
    std::string rel_path;
    std::filesystem::path image_abs_path;
    bool visible = true;
};

struct Window {
    std::string id;
    std::string title;
    float x = 50.0f;
    float y = 50.0f;
    float w = 320.0f;
    float h = 240.0f;
    std::uint32_t flags = kWinFlagNone;
    bool visible = true;
    bool interactive = true;
    bool rect_dirty = true;
    int owner_inst = 0; // 0 = server, 1 = client
    std::uint32_t event_callback_handle = 0u;
    int event_callback_inst = 0;
    std::vector<Widget> widgets;
};

struct Theme {
    float accent[4]{0.20f, 0.65f, 0.95f, 1.0f};
    float bg[4]{0.08f, 0.09f, 0.12f, 0.92f};
    float border[4]{0.28f, 0.34f, 0.44f, 0.85f};
    float text[4]{0.95f, 0.97f, 1.00f, 1.0f};
    float rounding = 6.0f;
    float font_scale = 1.0f;
    bool custom_active = false;
};

struct UiEvent {
    std::string win_id;
    std::string elem_id;
    std::string event_type; // "click", "change", "radial_select", "close"
    float float_value = 0.0f;
    int int_value = 0;
    std::string string_value;
    ValueKind value_kind = ValueKind::None;
    std::uint32_t callback_handle = 0u;
    int callback_inst = 0;
};

struct WidgetValueResult {
    bool found = false;
    WidgetKind widget_kind = WidgetKind::Text;
    ValueKind value_kind = ValueKind::None;
    float float_val = 0.0f;
    int int_val = 0;
    bool bool_val = false;
    std::string string_val;
};

struct PluginUiCallback {
    std::uint32_t handle = 0u;
    LmseUiDrawCb fn = nullptr;
    void* user_data = nullptr;
    std::uint32_t pluginId = 0u;
};

// Pure helpers (100% host-testable)
std::uint32_t ParseWindowFlags(std::string_view flagsStr);

// Radial wheel sector selection:
// Screen-space delta (dx, dy) from wheel center (+X right, +Y down, -Y up).
// Sector 0 is centered at 12 o'clock (-Y), proceeding clockwise.
// Returns -1 if inside innerDeadzone or if itemCount <= 0.
int ComputeRadialSector(float dx, float dy, float innerDeadzone, int itemCount);

// Lock-free fast-path queries for D3D9 render hook & WndProc
bool HasAnyActiveUi();
bool HasAnyInteractiveUi();

// Window lifecycle
bool CreateUiWindow(std::string_view id, std::string_view title,
                    float x, float y, float w, float h,
                    std::uint32_t flags, bool visible, bool interactive,
                    int ownerInst);
bool DestroyUiWindow(std::string_view id);
bool SetWindowVisible(std::string_view id, bool visible);
bool SetWindowTitle(std::string_view id, std::string_view title);
bool SetWindowRect(std::string_view id, float x, float y, float w, float h);
bool SetWindowEventCallback(std::string_view id, std::uint32_t funcHandle, int inst);
bool SetGlobalEventCallback(int inst, std::uint32_t funcHandle);
bool HasWindow(std::string_view id);
std::size_t WindowCount();
std::size_t VisibleWindowCount();
std::vector<Window> SnapshotVisibleWindows();
void ClearWindowRectDirty(std::string_view id);

// Widget creation & updates
bool AddText(std::string_view winId, std::string_view elemId, std::string_view text,
             const float rgba[4], std::string_view parentTabId = {});
bool AddButton(std::string_view winId, std::string_view elemId, std::string_view label,
               float w, float h, std::string_view parentTabId = {});
bool AddSlider(std::string_view winId, std::string_view elemId, std::string_view label,
               float minVal, float maxVal, float value, std::string_view parentTabId = {});
bool AddCheckbox(std::string_view winId, std::string_view elemId, std::string_view label,
                 bool checked, std::string_view parentTabId = {});
bool AddCombo(std::string_view winId, std::string_view elemId, std::string_view label,
              const std::vector<std::string>& items, int selectedIdx,
              std::string_view parentTabId = {});
bool AddProgressBar(std::string_view winId, std::string_view elemId, float fraction,
                    std::string_view label, const float rgb[3],
                    std::string_view parentTabId = {});
bool AddImage(std::string_view winId, std::string_view elemId, std::string_view relPath,
              const std::filesystem::path& absPath, float w, float h,
              std::string_view parentTabId = {});
bool AddSeparator(std::string_view winId, std::string_view elemId,
                  std::string_view parentTabId = {});
bool AddTabBar(std::string_view winId, std::string_view elemId);
bool AddTab(std::string_view winId, std::string_view tabBarId, std::string_view tabId,
            std::string_view label, bool active = false);
bool AddRadialWheel(std::string_view winId, std::string_view elemId,
                    const std::vector<std::string>& items, float radius,
                    int selectedIdx = -1, bool open = true);

bool SetWidgetText(std::string_view winId, std::string_view elemId, std::string_view text);
bool SetWidgetFloatValue(std::string_view winId, std::string_view elemId, float value);
bool SetWidgetIntValue(std::string_view winId, std::string_view elemId, int value);
bool SetWidgetBoolValue(std::string_view winId, std::string_view elemId, bool value);
bool GetWidgetValue(std::string_view winId, std::string_view elemId, WidgetValueResult& outVal);
bool RemoveWidget(std::string_view winId, std::string_view elemId);
bool SetActiveTab(std::string_view winId, std::string_view tabBarId, std::string_view tabId);
bool SyncWidgetFromRender(std::string_view winId, std::string_view elemId,
                          float floatVal, int intVal, bool boolVal);

// Theme
void SetTheme(const Theme& theme);
void ResetTheme();
Theme GetTheme();

// Event queue (pushed on render thread, drained on main/script thread)
bool PushEvent(UiEvent ev);
std::vector<UiEvent> DrainEvents();
std::size_t PendingEventCount();

// Plugin UI draw callback registry
std::uint32_t RegisterPluginCallback(LmseUiDrawCb cb, void* userData,
                                     std::uint32_t pluginId = 0u);
bool UnregisterPluginCallback(std::uint32_t handle);
void RemovePluginCallbacksForPlugin(std::uint32_t pluginId);
std::vector<PluginUiCallback> SnapshotPluginCallbacks();
std::size_t PluginCallbackCount();
void ClearPluginCallbacks();

// Telemetry counters
void RecordUiRenderPass();
std::uint32_t GetUiRenderPassCount();
void RecordEventDispatched();
std::uint32_t GetEventsDispatchedCount();

// Teardown on map shutdown / map_restart / disconnect
void ClearInstance(int inst);
void ClearAll();

} // namespace se::ui
