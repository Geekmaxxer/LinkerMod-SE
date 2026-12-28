#include "se_ui_state.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <mutex>

namespace se::ui {

namespace {

constexpr float kTwoPi = 6.28318530717958647692f;

std::mutex g_mutex;
std::vector<Window> g_windows;
Theme g_theme{};
std::vector<UiEvent> g_eventQueue;
std::vector<PluginUiCallback> g_pluginCallbacks;
std::uint32_t g_nextPluginHandle = 1u;
std::uint32_t g_globalCallbackHandle[2]{0u, 0u};

std::atomic<std::uint32_t> g_activeUiCount{0u};
std::atomic<std::uint32_t> g_interactiveUiCount{0u};
std::atomic<std::uint32_t> g_renderPassCount{0u};
std::atomic<std::uint32_t> g_eventsDispatchedCount{0u};

float Clamp01(float v) {
    if (!std::isfinite(v) || v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

float ClampRange(float v, float lo, float hi) {
    if (!std::isfinite(lo)) lo = 0.0f;
    if (!std::isfinite(hi)) hi = 1.0f;
    if (hi < lo) std::swap(lo, hi);
    if (!std::isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

std::string ToLowerAlphaNum(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c)) {
            out.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return out;
}

void RecalculateActiveCountsLocked() {
    std::uint32_t active = 0u;
    std::uint32_t interactive = 0u;

    for (const auto& w : g_windows) {
        if (w.visible) {
            ++active;
            if (w.interactive) {
                ++interactive;
            }
        }
    }

    const std::uint32_t pluginCount = static_cast<std::uint32_t>(g_pluginCallbacks.size());
    active += pluginCount;
    interactive += pluginCount;

    g_activeUiCount.store(active, std::memory_order_release);
    g_interactiveUiCount.store(interactive, std::memory_order_release);
}

Window* FindWindowLocked(std::string_view id) {
    for (auto& w : g_windows) {
        if (w.id == id) return &w;
    }
    return nullptr;
}

Widget* FindWidgetLocked(Window& win, std::string_view elemId) {
    for (auto& widget : win.widgets) {
        if (widget.id == elemId) return &widget;
    }
    return nullptr;
}

bool UpsertWidgetLocked(std::string_view winId, const Widget& w) {
    if (winId.empty() || w.id.empty()) return false;
    Window* win = FindWindowLocked(winId);
    if (!win) return false;

    for (auto& existing : win->widgets) {
        if (existing.id == w.id) {
            existing = w;
            RecalculateActiveCountsLocked();
            return true;
        }
    }
    if (win->widgets.size() >= kMaxWidgetsPerWindow) {
        return false;
    }
    win->widgets.push_back(w);
    RecalculateActiveCountsLocked();
    return true;
}

} // namespace

std::uint32_t ParseWindowFlags(std::string_view flagsStr) {
    if (flagsStr.empty()) return kWinFlagNone;
    std::uint32_t mask = kWinFlagNone;
    std::size_t pos = 0u;
    while (pos < flagsStr.size()) {
        while (pos < flagsStr.size() &&
               (flagsStr[pos] == '|' || flagsStr[pos] == ',' || flagsStr[pos] == ';' ||
                flagsStr[pos] == ' ' || flagsStr[pos] == '\t')) {
            ++pos;
        }
        const std::size_t start = pos;
        while (pos < flagsStr.size() &&
               flagsStr[pos] != '|' && flagsStr[pos] != ',' && flagsStr[pos] != ';' &&
               flagsStr[pos] != ' ' && flagsStr[pos] != '\t') {
            ++pos;
        }
        if (pos > start) {
            const std::string tok = ToLowerAlphaNum(flagsStr.substr(start, pos - start));
            if (tok == "notitlebar") mask |= kWinFlagNoTitleBar;
            else if (tok == "noresize") mask |= kWinFlagNoResize;
            else if (tok == "nomove") mask |= kWinFlagNoMove;
            else if (tok == "nobackground") mask |= kWinFlagNoBackground;
            else if (tok == "autoresize") mask |= kWinFlagAutoResize;
            else if (tok == "noclose") mask |= kWinFlagNoClose;
        }
    }
    return mask;
}

int ComputeRadialSector(float dx, float dy, float innerDeadzone, int itemCount) {
    if (itemCount <= 0 || !std::isfinite(dx) || !std::isfinite(dy)) return -1;
    const float dz = (std::isfinite(innerDeadzone) && innerDeadzone > 0.0f) ? innerDeadzone : 0.0f;
    const float distSq = dx * dx + dy * dy;
    if (!std::isfinite(distSq) || distSq <= dz * dz || distSq <= 1e-6f) {
        return -1;
    }

    // 12 o'clock (-Y in screen coordinates) is 0 rad, clockwise is positive.
    float angle = std::atan2(dx, -dy);
    if (angle < 0.0f) {
        angle += kTwoPi;
    }

    const float step = kTwoPi / static_cast<float>(itemCount);
    float shifted = std::fmod(angle + step * 0.5f, kTwoPi);
    if (shifted < 0.0f) {
        shifted += kTwoPi;
    }

    int idx = static_cast<int>(shifted / step);
    if (idx < 0) idx = 0;
    if (idx >= itemCount) idx = itemCount - 1;
    return idx;
}

bool HasAnyActiveUi() {
    return g_activeUiCount.load(std::memory_order_acquire) != 0u;
}

bool HasAnyInteractiveUi() {
    return g_interactiveUiCount.load(std::memory_order_acquire) != 0u;
}

bool CreateUiWindow(std::string_view id, std::string_view title,
                    float x, float y, float w, float h,
                    std::uint32_t flags, bool visible, bool interactive,
                    int ownerInst) {
    if (id.empty() || !std::isfinite(x) || !std::isfinite(y) ||
        !std::isfinite(w) || !std::isfinite(h)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mutex);

    if (Window* existing = FindWindowLocked(id)) {
        existing->title.assign(title);
        existing->x = x;
        existing->y = y;
        existing->w = (w > 0.0f) ? w : existing->w;
        existing->h = (h > 0.0f) ? h : existing->h;
        existing->flags = flags;
        existing->visible = visible;
        existing->interactive = interactive;
        existing->rect_dirty = true;
        existing->owner_inst = ownerInst;
        RecalculateActiveCountsLocked();
        return true;
    }

    if (g_windows.size() >= kMaxWindows) return false;

    Window win{};
    win.id.assign(id);
    win.title = title.empty() ? std::string(id) : std::string(title);
    win.x = x;
    win.y = y;
    win.w = (w > 0.0f) ? w : 320.0f;
    win.h = (h > 0.0f) ? h : 240.0f;
    win.flags = flags;
    win.visible = visible;
    win.interactive = interactive;
    win.rect_dirty = true;
    win.owner_inst = ownerInst;
    g_windows.push_back(std::move(win));
    RecalculateActiveCountsLocked();
    return true;
}

bool DestroyUiWindow(std::string_view id) {
    if (id.empty()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto it = g_windows.begin(); it != g_windows.end(); ++it) {
        if (it->id == id) {
            g_windows.erase(it);
            RecalculateActiveCountsLocked();
            return true;
        }
    }
    return false;
}

bool SetWindowVisible(std::string_view id, bool visible) {
    if (id.empty()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(id);
    if (!win) return false;
    win->visible = visible;
    RecalculateActiveCountsLocked();
    return true;
}

bool SetWindowTitle(std::string_view id, std::string_view title) {
    if (id.empty()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(id);
    if (!win) return false;
    win->title.assign(title);
    return true;
}

bool SetWindowRect(std::string_view id, float x, float y, float w, float h) {
    if (id.empty() || !std::isfinite(x) || !std::isfinite(y) ||
        !std::isfinite(w) || !std::isfinite(h)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(id);
    if (!win) return false;
    win->x = x;
    win->y = y;
    if (w > 0.0f) win->w = w;
    if (h > 0.0f) win->h = h;
    win->rect_dirty = true;
    return true;
}

bool SetWindowEventCallback(std::string_view id, std::uint32_t funcHandle, int inst) {
    if (id.empty()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(id);
    if (!win) return false;
    win->event_callback_handle = funcHandle;
    win->event_callback_inst = inst;
    return true;
}

bool SetGlobalEventCallback(int inst, std::uint32_t funcHandle) {
    if (inst < 0 || inst > 1) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_globalCallbackHandle[inst] = funcHandle;
    return true;
}

bool HasWindow(std::string_view id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return FindWindowLocked(id) != nullptr;
}

std::size_t WindowCount() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_windows.size();
}

std::size_t VisibleWindowCount() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::size_t count = 0u;
    for (const auto& w : g_windows) {
        if (w.visible) ++count;
    }
    return count;
}

std::vector<Window> SnapshotVisibleWindows() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<Window> out;
    out.reserve(g_windows.size());
    for (const auto& w : g_windows) {
        if (w.visible) {
            out.push_back(w);
        }
    }
    return out;
}

void ClearWindowRectDirty(std::string_view id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (Window* win = FindWindowLocked(id)) {
        win->rect_dirty = false;
    }
}

bool AddText(std::string_view winId, std::string_view elemId, std::string_view text,
             const float rgba[4], std::string_view parentTabId) {
    Widget w{};
    w.id.assign(elemId);
    w.kind = WidgetKind::Text;
    w.label.assign(text);
    w.parent_tab_id.assign(parentTabId);
    if (rgba) {
        for (int i = 0; i < 4; ++i) w.color[i] = Clamp01(rgba[i]);
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    return UpsertWidgetLocked(winId, w);
}

bool AddButton(std::string_view winId, std::string_view elemId, std::string_view label,
               float width, float height, std::string_view parentTabId) {
    if (!std::isfinite(width) || !std::isfinite(height)) return false;
    Widget w{};
    w.id.assign(elemId);
    w.kind = WidgetKind::Button;
    w.label.assign(label);
    w.w = (width >= 0.0f) ? width : 0.0f;
    w.h = (height >= 0.0f) ? height : 0.0f;
    w.parent_tab_id.assign(parentTabId);
    std::lock_guard<std::mutex> lock(g_mutex);
    return UpsertWidgetLocked(winId, w);
}

bool AddSlider(std::string_view winId, std::string_view elemId, std::string_view label,
               float minVal, float maxVal, float value, std::string_view parentTabId) {
    if (!std::isfinite(minVal) || !std::isfinite(maxVal) || !std::isfinite(value)) return false;
    if (maxVal < minVal) std::swap(minVal, maxVal);
    Widget w{};
    w.id.assign(elemId);
    w.kind = WidgetKind::Slider;
    w.label.assign(label);
    w.min_val = minVal;
    w.max_val = maxVal;
    w.float_val = ClampRange(value, minVal, maxVal);
    w.parent_tab_id.assign(parentTabId);
    std::lock_guard<std::mutex> lock(g_mutex);
    return UpsertWidgetLocked(winId, w);
}

bool AddCheckbox(std::string_view winId, std::string_view elemId, std::string_view label,
                 bool checked, std::string_view parentTabId) {
    Widget w{};
    w.id.assign(elemId);
    w.kind = WidgetKind::Checkbox;
    w.label.assign(label);
    w.bool_val = checked;
    w.int_val = checked ? 1 : 0;
    w.parent_tab_id.assign(parentTabId);
    std::lock_guard<std::mutex> lock(g_mutex);
    return UpsertWidgetLocked(winId, w);
}

bool AddCombo(std::string_view winId, std::string_view elemId, std::string_view label,
              const std::vector<std::string>& items, int selectedIdx,
              std::string_view parentTabId) {
    Widget w{};
    w.id.assign(elemId);
    w.kind = WidgetKind::Combo;
    w.label.assign(label);
    w.items = items;
    if (w.items.empty()) {
        w.int_val = -1;
    } else {
        if (selectedIdx < 0) selectedIdx = 0;
        if (selectedIdx >= static_cast<int>(w.items.size())) {
            selectedIdx = static_cast<int>(w.items.size()) - 1;
        }
        w.int_val = selectedIdx;
    }
    w.parent_tab_id.assign(parentTabId);
    std::lock_guard<std::mutex> lock(g_mutex);
    return UpsertWidgetLocked(winId, w);
}

bool AddProgressBar(std::string_view winId, std::string_view elemId, float fraction,
                    std::string_view label, const float rgb[3],
                    std::string_view parentTabId) {
    if (!std::isfinite(fraction)) return false;
    Widget w{};
    w.id.assign(elemId);
    w.kind = WidgetKind::ProgressBar;
    w.float_val = Clamp01(fraction);
    w.label.assign(label);
    if (rgb) {
        w.color[0] = Clamp01(rgb[0]);
        w.color[1] = Clamp01(rgb[1]);
        w.color[2] = Clamp01(rgb[2]);
        w.color[3] = 1.0f;
    } else {
        w.color[0] = 0.20f;
        w.color[1] = 0.75f;
        w.color[2] = 0.35f;
        w.color[3] = 1.0f;
    }
    w.parent_tab_id.assign(parentTabId);
    std::lock_guard<std::mutex> lock(g_mutex);
    return UpsertWidgetLocked(winId, w);
}

bool AddImage(std::string_view winId, std::string_view elemId, std::string_view relPath,
              const std::filesystem::path& absPath, float width, float height,
              std::string_view parentTabId) {
    if (relPath.empty() || !std::isfinite(width) || !std::isfinite(height) ||
        width <= 0.0f || height <= 0.0f) {
        return false;
    }
    Widget w{};
    w.id.assign(elemId);
    w.kind = WidgetKind::Image;
    w.rel_path.assign(relPath);
    w.image_abs_path = absPath;
    w.w = width;
    w.h = height;
    w.parent_tab_id.assign(parentTabId);
    std::lock_guard<std::mutex> lock(g_mutex);
    return UpsertWidgetLocked(winId, w);
}

bool AddSeparator(std::string_view winId, std::string_view elemId,
                  std::string_view parentTabId) {
    Widget w{};
    w.id.assign(elemId);
    w.kind = WidgetKind::Separator;
    w.parent_tab_id.assign(parentTabId);
    std::lock_guard<std::mutex> lock(g_mutex);
    return UpsertWidgetLocked(winId, w);
}

bool AddTabBar(std::string_view winId, std::string_view elemId) {
    Widget w{};
    w.id.assign(elemId);
    w.kind = WidgetKind::TabBar;
    std::lock_guard<std::mutex> lock(g_mutex);
    return UpsertWidgetLocked(winId, w);
}

bool AddTab(std::string_view winId, std::string_view tabBarId, std::string_view tabId,
            std::string_view label, bool active) {
    if (tabBarId.empty() || tabId.empty()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(winId);
    if (!win) return false;

    bool hasActiveTabInBar = false;
    for (auto& existing : win->widgets) {
        if (existing.kind == WidgetKind::Tab && existing.parent_tab_bar_id == tabBarId) {
            if (active && existing.id != tabId) {
                existing.bool_val = false;
                existing.int_val = 0;
            }
            if (existing.bool_val && existing.id != tabId) {
                hasActiveTabInBar = true;
            }
        }
    }

    Widget w{};
    w.id.assign(tabId);
    w.kind = WidgetKind::Tab;
    w.parent_tab_bar_id.assign(tabBarId);
    w.label.assign(label);
    w.bool_val = active || !hasActiveTabInBar;
    w.int_val = w.bool_val ? 1 : 0;
    return UpsertWidgetLocked(winId, w);
}

bool AddRadialWheel(std::string_view winId, std::string_view elemId,
                    const std::vector<std::string>& items, float radius,
                    int selectedIdx, bool open) {
    if (items.empty() || !std::isfinite(radius)) return false;
    Widget w{};
    w.id.assign(elemId);
    w.kind = WidgetKind::RadialWheel;
    w.items = items;
    w.radius = (radius > 24.0f) ? radius : 120.0f;
    if (selectedIdx >= static_cast<int>(items.size())) {
        selectedIdx = static_cast<int>(items.size()) - 1;
    }
    if (selectedIdx < -1) selectedIdx = -1;
    w.int_val = selectedIdx;
    w.bool_val = open;
    std::lock_guard<std::mutex> lock(g_mutex);
    return UpsertWidgetLocked(winId, w);
}

bool SetWidgetText(std::string_view winId, std::string_view elemId, std::string_view text) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(winId);
    if (!win) return false;
    Widget* w = FindWidgetLocked(*win, elemId);
    if (!w) return false;
    w->label.assign(text);
    return true;
}

bool SetWidgetFloatValue(std::string_view winId, std::string_view elemId, float value) {
    if (!std::isfinite(value)) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(winId);
    if (!win) return false;
    Widget* w = FindWidgetLocked(*win, elemId);
    if (!w) return false;

    switch (w->kind) {
    case WidgetKind::Slider:
        w->float_val = ClampRange(value, w->min_val, w->max_val);
        return true;
    case WidgetKind::ProgressBar:
        w->float_val = Clamp01(value);
        return true;
    case WidgetKind::Checkbox:
        w->bool_val = (value != 0.0f);
        w->int_val = w->bool_val ? 1 : 0;
        return true;
    case WidgetKind::Combo: {
        int idx = static_cast<int>(value);
        if (w->items.empty()) {
            w->int_val = -1;
        } else {
            if (idx < 0) idx = 0;
            if (idx >= static_cast<int>(w->items.size())) idx = static_cast<int>(w->items.size()) - 1;
            w->int_val = idx;
        }
        return true;
    }
    case WidgetKind::RadialWheel: {
        int idx = static_cast<int>(value);
        if (idx < -1) idx = -1;
        if (idx >= static_cast<int>(w->items.size())) idx = static_cast<int>(w->items.size()) - 1;
        w->int_val = idx;
        return true;
    }
    default:
        w->float_val = value;
        return true;
    }
}

bool SetWidgetIntValue(std::string_view winId, std::string_view elemId, int value) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(winId);
    if (!win) return false;
    Widget* w = FindWidgetLocked(*win, elemId);
    if (!w) return false;

    switch (w->kind) {
    case WidgetKind::Slider:
        w->float_val = ClampRange(static_cast<float>(value), w->min_val, w->max_val);
        return true;
    case WidgetKind::ProgressBar:
        w->float_val = Clamp01(static_cast<float>(value));
        return true;
    case WidgetKind::Checkbox:
        w->bool_val = (value != 0);
        w->int_val = w->bool_val ? 1 : 0;
        return true;
    case WidgetKind::Combo: {
        if (w->items.empty()) {
            w->int_val = -1;
        } else {
            if (value < 0) value = 0;
            if (value >= static_cast<int>(w->items.size())) value = static_cast<int>(w->items.size()) - 1;
            w->int_val = value;
        }
        return true;
    }
    case WidgetKind::RadialWheel: {
        if (value < -1) value = -1;
        if (value >= static_cast<int>(w->items.size())) value = static_cast<int>(w->items.size()) - 1;
        w->int_val = value;
        return true;
    }
    case WidgetKind::Tab: {
        const bool active = (value != 0);
        if (active) {
            for (auto& sibling : win->widgets) {
                if (sibling.kind == WidgetKind::Tab && sibling.parent_tab_bar_id == w->parent_tab_bar_id) {
                    sibling.bool_val = (sibling.id == w->id);
                    sibling.int_val = sibling.bool_val ? 1 : 0;
                }
            }
        } else {
            w->bool_val = false;
            w->int_val = 0;
        }
        return true;
    }
    default:
        w->int_val = value;
        return true;
    }
}

bool SetWidgetBoolValue(std::string_view winId, std::string_view elemId, bool value) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(winId);
    if (!win) return false;
    Widget* w = FindWidgetLocked(*win, elemId);
    if (!w) return false;
    w->bool_val = value;
    if (w->kind == WidgetKind::Checkbox || w->kind == WidgetKind::Tab) {
        w->int_val = value ? 1 : 0;
    }
    return true;
}

bool GetWidgetValue(std::string_view winId, std::string_view elemId, WidgetValueResult& outVal) {
    outVal = WidgetValueResult{};
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(winId);
    if (!win) return false;
    Widget* w = FindWidgetLocked(*win, elemId);
    if (!w) return false;

    outVal.found = true;
    outVal.widget_kind = w->kind;
    outVal.float_val = w->float_val;
    outVal.int_val = w->int_val;
    outVal.bool_val = w->bool_val;
    outVal.string_val = w->label;

    switch (w->kind) {
    case WidgetKind::Slider:
    case WidgetKind::ProgressBar:
        outVal.value_kind = ValueKind::Float;
        break;
    case WidgetKind::Checkbox:
    case WidgetKind::Tab:
        outVal.value_kind = ValueKind::Bool;
        outVal.int_val = w->bool_val ? 1 : 0;
        break;
    case WidgetKind::Combo:
    case WidgetKind::RadialWheel:
        outVal.value_kind = ValueKind::Int;
        if (w->int_val >= 0 && w->int_val < static_cast<int>(w->items.size())) {
            outVal.string_val = w->items[static_cast<std::size_t>(w->int_val)];
        }
        break;
    case WidgetKind::Image:
        outVal.value_kind = ValueKind::String;
        outVal.string_val = w->rel_path;
        break;
    default:
        outVal.value_kind = ValueKind::String;
        break;
    }
    return true;
}

bool RemoveWidget(std::string_view winId, std::string_view elemId) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(winId);
    if (!win) return false;
    for (auto it = win->widgets.begin(); it != win->widgets.end(); ++it) {
        if (it->id == elemId) {
            win->widgets.erase(it);
            RecalculateActiveCountsLocked();
            return true;
        }
    }
    return false;
}

bool SetActiveTab(std::string_view winId, std::string_view tabBarId, std::string_view tabId) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(winId);
    if (!win) return false;
    bool found = false;
    for (auto& w : win->widgets) {
        if (w.kind == WidgetKind::Tab && w.parent_tab_bar_id == tabBarId) {
            const bool isTarget = (w.id == tabId);
            if (isTarget) found = true;
            w.bool_val = isTarget;
            w.int_val = isTarget ? 1 : 0;
        }
    }
    return found;
}

bool SyncWidgetFromRender(std::string_view winId, std::string_view elemId,
                          float floatVal, int intVal, bool boolVal) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Window* win = FindWindowLocked(winId);
    if (!win) return false;
    Widget* w = FindWidgetLocked(*win, elemId);
    if (!w) return false;

    switch (w->kind) {
    case WidgetKind::Slider:
        w->float_val = ClampRange(floatVal, w->min_val, w->max_val);
        break;
    case WidgetKind::ProgressBar:
        w->float_val = Clamp01(floatVal);
        break;
    case WidgetKind::Checkbox:
        w->bool_val = boolVal;
        w->int_val = boolVal ? 1 : 0;
        break;
    case WidgetKind::Combo:
        if (!w->items.empty()) {
            if (intVal < 0) intVal = 0;
            if (intVal >= static_cast<int>(w->items.size())) intVal = static_cast<int>(w->items.size()) - 1;
            w->int_val = intVal;
        }
        break;
    case WidgetKind::RadialWheel:
        if (intVal >= -1 && intVal < static_cast<int>(w->items.size())) {
            w->int_val = intVal;
        }
        w->bool_val = boolVal;
        break;
    default:
        if (std::isfinite(floatVal)) {
            w->float_val = floatVal;
        }
        w->int_val = intVal;
        w->bool_val = boolVal;
        break;
    }
    return true;
}

void SetTheme(const Theme& theme) {
    std::lock_guard<std::mutex> lock(g_mutex);
    Theme sanitized = theme;
    for (int i = 0; i < 4; ++i) {
        sanitized.accent[i] = Clamp01(sanitized.accent[i]);
        sanitized.bg[i] = Clamp01(sanitized.bg[i]);
        sanitized.border[i] = Clamp01(sanitized.border[i]);
        sanitized.text[i] = Clamp01(sanitized.text[i]);
    }
    sanitized.rounding = std::isfinite(sanitized.rounding)
        ? ClampRange(sanitized.rounding, 0.0f, 24.0f)
        : 6.0f;
    sanitized.font_scale = std::isfinite(sanitized.font_scale)
        ? ClampRange(sanitized.font_scale, 0.5f, 3.0f)
        : 1.0f;
    sanitized.custom_active = true;
    g_theme = sanitized;
}

void ResetTheme() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_theme = Theme{};
}

Theme GetTheme() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_theme;
}

bool PushEvent(UiEvent ev) {
    if (ev.win_id.empty() || ev.event_type.empty()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_eventQueue.size() >= kMaxQueuedEvents) {
        return false;
    }

    if (ev.callback_handle == 0u) {
        if (const Window* win = FindWindowLocked(ev.win_id)) {
            if (win->event_callback_handle != 0u) {
                ev.callback_handle = win->event_callback_handle;
                ev.callback_inst = win->event_callback_inst;
            } else if (win->owner_inst >= 0 && win->owner_inst <= 1 &&
                       g_globalCallbackHandle[win->owner_inst] != 0u) {
                ev.callback_handle = g_globalCallbackHandle[win->owner_inst];
                ev.callback_inst = win->owner_inst;
            }
        }
    }

    g_eventQueue.push_back(std::move(ev));
    return true;
}

std::vector<UiEvent> DrainEvents() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<UiEvent> out;
    out.swap(g_eventQueue);
    return out;
}

std::size_t PendingEventCount() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_eventQueue.size();
}

std::uint32_t RegisterPluginCallback(LmseUiDrawCb cb, void* userData, std::uint32_t pluginId) {
    if (!cb) return 0u;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_pluginCallbacks.size() >= kMaxPluginCallbacks) return 0u;
    const std::uint32_t handle = g_nextPluginHandle++;
    if (g_nextPluginHandle == 0u) g_nextPluginHandle = 1u;
    g_pluginCallbacks.push_back(PluginUiCallback{handle, cb, userData, pluginId});
    RecalculateActiveCountsLocked();
    return handle;
}

bool UnregisterPluginCallback(std::uint32_t handle) {
    if (handle == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto it = g_pluginCallbacks.begin(); it != g_pluginCallbacks.end(); ++it) {
        if (it->handle == handle) {
            g_pluginCallbacks.erase(it);
            RecalculateActiveCountsLocked();
            return true;
        }
    }
    return false;
}

void RemovePluginCallbacksForPlugin(std::uint32_t pluginId) {
    if (pluginId == 0u) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::size_t prevSize = g_pluginCallbacks.size();
    g_pluginCallbacks.erase(
        std::remove_if(g_pluginCallbacks.begin(), g_pluginCallbacks.end(),
                       [pluginId](const PluginUiCallback& cb) {
                           return cb.pluginId == pluginId;
                       }),
        g_pluginCallbacks.end());
    if (g_pluginCallbacks.size() != prevSize) {
        RecalculateActiveCountsLocked();
    }
}

std::vector<PluginUiCallback> SnapshotPluginCallbacks() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_pluginCallbacks;
}

std::size_t PluginCallbackCount() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_pluginCallbacks.size();
}

void ClearPluginCallbacks() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pluginCallbacks.clear();
    RecalculateActiveCountsLocked();
}

void RecordUiRenderPass() {
    g_renderPassCount.fetch_add(1u, std::memory_order_relaxed);
}

std::uint32_t GetUiRenderPassCount() {
    return g_renderPassCount.load(std::memory_order_relaxed);
}

void RecordEventDispatched() {
    g_eventsDispatchedCount.fetch_add(1u, std::memory_order_relaxed);
}

std::uint32_t GetEventsDispatchedCount() {
    return g_eventsDispatchedCount.load(std::memory_order_relaxed);
}

void ClearInstance(int inst) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_windows.erase(
        std::remove_if(g_windows.begin(), g_windows.end(),
                       [inst](const Window& w) { return w.owner_inst == inst; }),
        g_windows.end());

    g_eventQueue.erase(
        std::remove_if(g_eventQueue.begin(), g_eventQueue.end(),
                       [inst](const UiEvent& ev) { return ev.callback_inst == inst; }),
        g_eventQueue.end());

    if (inst >= 0 && inst <= 1) {
        g_globalCallbackHandle[inst] = 0u;
    }

    if (g_windows.empty()) {
        g_theme = Theme{};
    }

    RecalculateActiveCountsLocked();
}

void ClearAll() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_windows.clear();
    g_eventQueue.clear();
    g_theme = Theme{};
    g_globalCallbackHandle[0] = 0u;
    g_globalCallbackHandle[1] = 0u;
    RecalculateActiveCountsLocked();
}

} // namespace se::ui
