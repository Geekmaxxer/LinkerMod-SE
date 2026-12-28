#include "stdafx.h"
#include "se_ui_bridge.hpp"
#include "se_gamepad_bridge.hpp"
#include "se_plugin_bridge.hpp"
#include "se_prof_snap_bridge.hpp"
#include "se_render_bridge.hpp"
#include "../se_core/se_gamepad.hpp"
#include "se_script_vm.hpp"
#include "se_stdlib_bridge.hpp"
#include "se_vm_provenance.hpp"

#include "../se_core/se_audio_engine.hpp"
#include "../se_core/se_event_registry.hpp"
#include "../se_core/se_input_state.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_overlay_state.hpp"
#include "../se_core/se_plugin_host.hpp"
#include "../se_core/se_pools.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_detours.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../se_core/se_ui_state.hpp"
#include "../se_core/se_version.hpp"

#include "../shared/imgui/imgui.h"
#include "../shared/imgui/backends/imgui_impl_dx9.h"
#include "../shared/imgui/backends/imgui_impl_win32.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

// =========================================================================
// Verified Retail Addresses (BlackOps.exe 0x00400000)
// =========================================================================

using IN_ShowCursor_t = int(__cdecl*)(BOOL bShow);
using Sys_EnterCriticalSection_t = void(__cdecl*)(int critSect);
using Sys_LeaveCriticalSection_t = void(__cdecl*)(int critSect);
using DB_GetAllXAssetOfType_t = int(__cdecl*)(int type, void* assets);
using SL_ConvertToString_t = const char*(__cdecl*)(unsigned int stringValue, int inst);

const auto kIN_ShowCursor = reinterpret_cast<IN_ShowCursor_t>(0x00683C50u);
const auto kSys_EnterCriticalSection = reinterpret_cast<Sys_EnterCriticalSection_t>(0x005FEA60u);
const auto kSys_LeaveCriticalSection = reinterpret_cast<Sys_LeaveCriticalSection_t>(0x0056D400u);
const auto kDB_GetAllXAssetOfType = reinterpret_cast<DB_GetAllXAssetOfType_t>(0x0055F740u);
const auto kSL_ConvertToString = reinterpret_cast<SL_ConvertToString_t>(0x00687530u);

constexpr int kCritSect_DB = 0x46;
constexpr std::uintptr_t kClientKeyCatchersAddr = 0x02910160u;
constexpr std::uintptr_t kClientConnStateAddr = 0x02910164u;
constexpr std::uintptr_t kSvStateAddr = 0x027F7688u;
constexpr std::uintptr_t kLevelNumEntitiesAddr = 0x01C0314Cu;
constexpr std::uintptr_t kGEntitiesBaseAddr = 0x01A796F8u;
constexpr std::size_t kGEntityStride = 0x34Cu;
constexpr std::uintptr_t kEntryPoolUsedAddr = 0x010C7064u;
constexpr std::uintptr_t kEntryPoolPeakAddr = 0x010C7060u;
constexpr std::uintptr_t kScrVarGlobAddr = 0x032C8580u;

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

// =========================================================================
// ImGui Runtime State & Render-Thread Resources
// =========================================================================

dvar_s* g_seDevOverlayDvar = nullptr;
std::recursive_mutex g_imguiMutex;
ImGuiContext* g_imguiCtx = nullptr;
IDirect3DDevice9* g_boundDevice = nullptr;
IDirect3DStateBlock9* g_uiStateBlock = nullptr;
HWND g_hwnd = nullptr;
WNDPROC g_origWndProc = nullptr;
bool g_wndProcHooked = false;
bool g_imguiInitialized = false;
bool g_uiHooksInstalled = false;
bool g_pluginCursorRequested = false;

std::atomic<bool> g_imguiReady{false};
std::atomic<bool> g_capturingMouse{false};
std::atomic<bool> g_capturingKeyboard{false};
std::atomic<bool> g_pendingTexturePurge{false};

std::unordered_map<std::string, IDirect3DTexture9*> g_uiTextures;

std::chrono::steady_clock::time_point g_uiStartTime = std::chrono::steady_clock::now();
std::chrono::steady_clock::time_point g_uiLastFrameTime = std::chrono::steady_clock::now();
float g_uiSmoothedFps = 60.0f;
std::array<float, 120> g_fpsHistory{};
std::size_t g_fpsHistoryCursor = 0u;

// =========================================================================
// Helper Utilities
// =========================================================================

bool IsReadableRange(const void* ptr, std::size_t bytes) {
    if (!ptr || bytes == 0u) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(ptr, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
    const auto end = base + mbi.RegionSize;
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    return (addr >= base) && (addr + bytes >= addr) && (addr + bytes <= end);
}

void EnsureDevOverlayDvar() {
    if (!g_seDevOverlayDvar) {
        g_seDevOverlayDvar = Dvar_FindVar("se_devoverlay");
        if (!g_seDevOverlayDvar) {
            g_seDevOverlayDvar = Dvar_RegisterBool(
                "se_devoverlay", false, DVAR_EXTERNAL,
                "Toggle LinkerMod-SE live developer inspector overlay");
        }
    }
}

bool IsDevOverlayEnabled() {
    EnsureDevOverlayDvar();
    return g_seDevOverlayDvar && g_seDevOverlayDvar->current.enabled;
}

void ReleaseCachedUiTextures() {
    for (auto& kv : g_uiTextures) {
        if (kv.second) {
            kv.second->Release();
        }
    }
    g_uiTextures.clear();
}

IDirect3DTexture9* GetOrCreateUiTexture(IDirect3DDevice9* device, const std::filesystem::path& absPath) {
    if (!device || absPath.empty()) return nullptr;
    const std::string key = absPath.string();
    auto it = g_uiTextures.find(key);
    if (it != g_uiTextures.end()) {
        return it->second;
    }

    std::ifstream ifs(absPath, std::ios::binary);
    if (!ifs.is_open()) return nullptr;
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(ifs)),
                                    std::istreambuf_iterator<char>());
    if (bytes.empty() || bytes.size() > se::sfs::kMaxFileBytes) return nullptr;

    const DWORD usage = IsD3D9ExAvailable() ? D3DUSAGE_DYNAMIC : 0u;
    const D3DPOOL pool = IsD3D9ExAvailable() ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED;
    D3DXIMAGE_INFO info{};
    IDirect3DTexture9* tex = nullptr;
    const HRESULT hr = D3DXCreateTextureFromFileInMemoryEx(
        device, bytes.data(), static_cast<UINT>(bytes.size()),
        D3DX_DEFAULT_NONPOW2, D3DX_DEFAULT_NONPOW2, 1,
        usage, D3DFMT_A8R8G8B8, pool,
        D3DX_FILTER_LINEAR, D3DX_FILTER_NONE, 0, &info, nullptr, &tex);
    if (FAILED(hr) || !tex) {
        return nullptr;
    }
    g_uiTextures.emplace(key, tex);
    return tex;
}

void ApplyDefaultLmseStyle() {
    ImGui::StyleColorsDark();
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 6.0f;
    st.FrameRounding = 4.0f;
    st.GrabRounding = 4.0f;
    st.TabRounding = 4.0f;
    st.ScrollbarRounding = 4.0f;
    st.WindowBorderSize = 1.0f;
    st.FrameBorderSize = 0.0f;
    st.WindowPadding = ImVec2(10.0f, 10.0f);
    st.ItemSpacing = ImVec2(8.0f, 6.0f);

    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.08f, 0.10f, 0.14f, 0.93f);
    c[ImGuiCol_Border]           = ImVec4(0.24f, 0.36f, 0.50f, 0.75f);
    c[ImGuiCol_TitleBg]          = ImVec4(0.06f, 0.09f, 0.13f, 0.95f);
    c[ImGuiCol_TitleBgActive]    = ImVec4(0.11f, 0.24f, 0.38f, 0.98f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.13f, 0.17f, 0.24f, 0.85f);
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.19f, 0.28f, 0.39f, 0.90f);
    c[ImGuiCol_FrameBgActive]    = ImVec4(0.22f, 0.38f, 0.56f, 0.95f);
    c[ImGuiCol_Button]           = ImVec4(0.16f, 0.44f, 0.72f, 0.85f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.22f, 0.56f, 0.88f, 0.95f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.12f, 0.36f, 0.62f, 1.00f);
    c[ImGuiCol_Header]           = ImVec4(0.16f, 0.44f, 0.72f, 0.70f);
    c[ImGuiCol_HeaderHovered]    = ImVec4(0.22f, 0.56f, 0.88f, 0.85f);
    c[ImGuiCol_HeaderActive]     = ImVec4(0.26f, 0.62f, 0.94f, 1.00f);
    c[ImGuiCol_SliderGrab]       = ImVec4(0.25f, 0.68f, 0.98f, 1.00f);
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.40f, 0.80f, 1.00f, 1.00f);
    c[ImGuiCol_CheckMark]        = ImVec4(0.30f, 0.82f, 1.00f, 1.00f);
    c[ImGuiCol_Tab]              = ImVec4(0.11f, 0.16f, 0.23f, 0.90f);
    c[ImGuiCol_TabHovered]       = ImVec4(0.22f, 0.52f, 0.82f, 0.92f);
    c[ImGuiCol_TabActive]        = ImVec4(0.18f, 0.46f, 0.74f, 1.00f);
    c[ImGuiCol_Text]             = ImVec4(0.95f, 0.97f, 1.00f, 1.00f);
}

void ApplyThemeForFrame(const se::ui::Theme& theme) {
    ImGuiIO& io = ImGui::GetIO();
    if (!theme.custom_active) {
        ApplyDefaultLmseStyle();
        io.FontGlobalScale = 1.0f;
        return;
    }

    ApplyDefaultLmseStyle();
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = theme.rounding;
    st.FrameRounding = (std::max)(0.0f, theme.rounding * 0.75f);
    st.GrabRounding = (std::max)(0.0f, theme.rounding * 0.75f);
    st.TabRounding = (std::max)(0.0f, theme.rounding * 0.75f);

    const ImVec4 accent(theme.accent[0], theme.accent[1], theme.accent[2], theme.accent[3]);
    const ImVec4 accentHover(
        (std::min)(1.0f, theme.accent[0] * 1.18f),
        (std::min)(1.0f, theme.accent[1] * 1.18f),
        (std::min)(1.0f, theme.accent[2] * 1.18f),
        theme.accent[3]);
    const ImVec4 accentActive(
        theme.accent[0] * 0.82f,
        theme.accent[1] * 0.82f,
        theme.accent[2] * 0.82f,
        theme.accent[3]);

    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(theme.bg[0], theme.bg[1], theme.bg[2], theme.bg[3]);
    c[ImGuiCol_Border]           = ImVec4(theme.border[0], theme.border[1], theme.border[2], theme.border[3]);
    c[ImGuiCol_Text]             = ImVec4(theme.text[0], theme.text[1], theme.text[2], theme.text[3]);
    c[ImGuiCol_TitleBgActive]    = accentActive;
    c[ImGuiCol_Button]           = accent;
    c[ImGuiCol_ButtonHovered]    = accentHover;
    c[ImGuiCol_ButtonActive]     = accentActive;
    c[ImGuiCol_Header]           = ImVec4(accent.x, accent.y, accent.z, accent.w * 0.75f);
    c[ImGuiCol_HeaderHovered]    = accentHover;
    c[ImGuiCol_HeaderActive]     = accent;
    c[ImGuiCol_SliderGrab]       = accent;
    c[ImGuiCol_SliderGrabActive] = accentHover;
    c[ImGuiCol_CheckMark]        = accentHover;
    c[ImGuiCol_TabHovered]       = accentHover;
    c[ImGuiCol_TabActive]        = accent;
    c[ImGuiCol_PlotHistogram]    = accent;

    io.FontGlobalScale = theme.font_scale;
}

// =========================================================================
// Win32 Subclass WndProc (Zero-Overhead Fast-Path, Never Traps ESC)
// =========================================================================

void UnhookWndProcIfNeeded();

LRESULT CALLBACK SE_UiSubclassWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCDESTROY) {
        WNDPROC orig = g_origWndProc;
        g_capturingMouse.store(false, std::memory_order_release);
        g_capturingKeyboard.store(false, std::memory_order_release);
        UnhookWndProcIfNeeded();
        g_hwnd = nullptr;
        if (orig) {
            return CallWindowProcA(orig, hwnd, msg, wParam, lParam);
        }
        return DefWindowProcA(hwnd, msg, wParam, lParam);
    }

    LRESULT handledRes = 0;
    if (SE_UiHandleWndProc(hwnd, msg, wParam, lParam, &handledRes)) {
        return handledRes;
    }
    if (g_origWndProc) {
        return CallWindowProcA(g_origWndProc, hwnd, msg, wParam, lParam);
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

void UnhookWndProcIfNeeded() {
    if (g_wndProcHooked && g_hwnd && IsWindow(g_hwnd) && g_origWndProc) {
        const LONG_PTR current = GetWindowLongPtrA(g_hwnd, GWLP_WNDPROC);
        if (current == reinterpret_cast<LONG_PTR>(&SE_UiSubclassWndProc)) {
            SetWindowLongPtrA(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        }
    }
    g_wndProcHooked = false;
    g_origWndProc = nullptr;
}

void HookWndProcForHwnd(HWND targetHwnd) {
    if (!targetHwnd || !IsWindow(targetHwnd)) return;
    if (g_wndProcHooked && g_hwnd == targetHwnd) return;
    UnhookWndProcIfNeeded();
    g_hwnd = targetHwnd;
    g_origWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrA(targetHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&SE_UiSubclassWndProc)));
    if (g_origWndProc) {
        g_wndProcHooked = true;
        se::log::Info("ui", "WndProc subclassed hwnd=0x%p", static_cast<void*>(targetHwnd));
    }
}

bool EnsureImGuiInitialized(IDirect3DDevice9* device) {
    if (!device) return false;

    D3DDEVICE_CREATION_PARAMETERS cp{};
    HWND targetHwnd = nullptr;
    if (SUCCEEDED(device->GetCreationParameters(&cp)) && cp.hFocusWindow) {
        targetHwnd = cp.hFocusWindow;
    }
    if (!targetHwnd) {
        targetHwnd = GetActiveWindow();
    }
    if (!targetHwnd) return false;

    if (g_imguiInitialized && g_boundDevice == device && g_hwnd == targetHwnd) {
        return true;
    }

    if (g_imguiInitialized) {
        // Device or HWND changed (e.g. vid_restart)
        ReleaseCachedUiTextures();
        if (g_uiStateBlock) {
            g_uiStateBlock->Release();
            g_uiStateBlock = nullptr;
        }
        ImGui_ImplDX9_Shutdown();
        if (g_hwnd != targetHwnd) {
            UnhookWndProcIfNeeded();
            ImGui_ImplWin32_Shutdown();
            ImGui_ImplWin32_Init(targetHwnd);
            HookWndProcForHwnd(targetHwnd);
        }
        ImGui_ImplDX9_Init(device);
        g_boundDevice = device;
        se::log::Info("ui", "ImGui re-bound to device=0x%p hwnd=0x%p",
                      static_cast<void*>(device), static_cast<void*>(targetHwnd));
        return true;
    }

    IMGUI_CHECKVERSION();
    g_imguiCtx = ImGui::CreateContext();
    if (!g_imguiCtx) return false;

    ImGui::SetCurrentContext(g_imguiCtx);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ApplyDefaultLmseStyle();

    if (!ImGui_ImplWin32_Init(targetHwnd)) {
        ImGui::DestroyContext(g_imguiCtx);
        g_imguiCtx = nullptr;
        return false;
    }
    if (!ImGui_ImplDX9_Init(device)) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext(g_imguiCtx);
        g_imguiCtx = nullptr;
        return false;
    }

    HookWndProcForHwnd(targetHwnd);
    g_boundDevice = device;
    g_imguiInitialized = true;
    g_imguiReady.store(true, std::memory_order_release);
    se::log::Info("ui", "ImGui v%s lazy-initialized device=0x%p hwnd=0x%p",
                  IMGUI_VERSION, static_cast<void*>(device), static_cast<void*>(targetHwnd));
    return true;
}

// =========================================================================
// SEH Wrapper for Native Plugin UI Draw Callbacks
// =========================================================================

static DWORD FilterPluginUiException(EXCEPTION_POINTERS* ep, DWORD* outExcCode, const void** outExcAddr) {
    if (ep && ep->ExceptionRecord) {
        if (outExcCode) *outExcCode = ep->ExceptionRecord->ExceptionCode;
        if (outExcAddr) *outExcAddr = ep->ExceptionRecord->ExceptionAddress;
    } else {
        if (outExcCode) *outExcCode = 0u;
        if (outExcAddr) *outExcAddr = nullptr;
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

bool SehInvokePluginUiCb(LmseUiDrawCb cb, void* imguiCtx, const LmseRenderDrawInfo* info,
                         void* userData, DWORD* outExcCode, const void** outExcAddr) {
    if (outExcCode) *outExcCode = 0u;
    if (outExcAddr) *outExcAddr = nullptr;
    __try {
        cb(imguiCtx, info, userData);
        return true;
    } __except (FilterPluginUiException(GetExceptionInformation(), outExcCode, outExcAddr)) {
        return false;
    }
}

// =========================================================================
// Declarative SE_UI_* Rendering (Windows, Widgets, Tabs, Radial Wheels)
// =========================================================================

void RenderRadialWheelWidget(const se::ui::Window& win, const se::ui::Widget& w,
                             float vpW, float vpH, const se::ui::Theme& theme) {
    // L5-11: Hide radial wheel during Pause Menu / non-gameplay states.
    if (!w.bool_val || w.items.empty() || !SE_IsActiveGameplayForOverlays()) return;

    const int count = static_cast<int>(w.items.size());
    const float cx = vpW * 0.5f;
    const float cy = vpH * 0.5f;
    const float outerR = (w.radius > 32.0f) ? w.radius : 120.0f;
    const float innerR = outerR * 0.28f;

    ImGuiIO& io = ImGui::GetIO();
    float deltaX = io.MousePos.x - cx;
    float deltaY = io.MousePos.y - cy;
    const int primaryPad = se::gamepad::GetPrimaryConnectedPad();
    if (primaryPad >= 0 && se::gamepad::GetActiveGlyphType() != LMSE_GLYPH_KEYBOARD_MOUSE) {
        LmseGamepadState padSt{};
        if (se::gamepad::GetPadState(primaryPad, padSt) && padSt.connected) {
            const float sx = (std::fabs(padSt.rx) > 0.25f || std::fabs(padSt.ry) > 0.25f) ? padSt.rx : padSt.lx;
            const float sy = (std::fabs(padSt.rx) > 0.25f || std::fabs(padSt.ry) > 0.25f) ? padSt.ry : padSt.ly;
            if (std::fabs(sx) > 0.25f || std::fabs(sy) > 0.25f) {
                deltaX = sx * outerR;
                deltaY = -sy * outerR;
            }
        }
    }
    const int hovered = se::ui::ComputeRadialSector(deltaX, deltaY, innerR, count);

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (!dl) return;

    const ImU32 bgCol = IM_COL32(16, 20, 28, 205);
    const ImU32 innerCol = IM_COL32(10, 14, 20, 235);
    const ImU32 lineCol = IM_COL32(90, 120, 160, 180);
    const ImU32 hoverCol = ImGui::ColorConvertFloat4ToU32(
        ImVec4(theme.accent[0], theme.accent[1], theme.accent[2], 0.65f));
    const ImU32 selectedCol = ImGui::ColorConvertFloat4ToU32(
        ImVec4(theme.accent[0], theme.accent[1], theme.accent[2], 0.35f));
    const ImU32 textCol = IM_COL32(240, 246, 255, 255);

    dl->AddCircleFilled(ImVec2(cx, cy), outerR, bgCol, 48);

    const float step = kTwoPi / static_cast<float>(count);
    for (int i = 0; i < count; ++i) {
        const float aCenter = -kPi * 0.5f + static_cast<float>(i) * step;
        const float aStart = aCenter - step * 0.5f;
        const float aEnd = aCenter + step * 0.5f;

        if (i == hovered || i == w.int_val) {
            const ImU32 fillCol = (i == hovered) ? hoverCol : selectedCol;
            constexpr int kArcSteps = 12;
            for (int s = 0; s < kArcSteps; ++s) {
                const float t0 = aStart + (aEnd - aStart) * (static_cast<float>(s) / static_cast<float>(kArcSteps));
                const float t1 = aStart + (aEnd - aStart) * (static_cast<float>(s + 1) / static_cast<float>(kArcSteps));
                const ImVec2 p0(cx + std::cos(t0) * innerR, cy + std::sin(t0) * innerR);
                const ImVec2 p1(cx + std::cos(t0) * outerR, cy + std::sin(t0) * outerR);
                const ImVec2 p2(cx + std::cos(t1) * outerR, cy + std::sin(t1) * outerR);
                const ImVec2 p3(cx + std::cos(t1) * innerR, cy + std::sin(t1) * innerR);
                dl->AddQuadFilled(p0, p1, p2, p3, fillCol);
            }
        }

        const ImVec2 divInner(cx + std::cos(aStart) * innerR, cy + std::sin(aStart) * innerR);
        const ImVec2 divOuter(cx + std::cos(aStart) * outerR, cy + std::sin(aStart) * outerR);
        dl->AddLine(divInner, divOuter, lineCol, 1.5f);

        const float labelR = (innerR + outerR) * 0.55f;
        const std::string& itemLabel = w.items[static_cast<std::size_t>(i)];
        const ImVec2 textSz = ImGui::CalcTextSize(itemLabel.c_str());
        const ImVec2 textPos(
            cx + std::cos(aCenter) * labelR - textSz.x * 0.5f,
            cy + std::sin(aCenter) * labelR - textSz.y * 0.5f);
        dl->AddText(textPos, textCol, itemLabel.c_str());
    }

    dl->AddCircle(ImVec2(cx, cy), outerR, lineCol, 48, 2.0f);
    dl->AddCircleFilled(ImVec2(cx, cy), innerR, innerCol, 32);
    dl->AddCircle(ImVec2(cx, cy), innerR, lineCol, 32, 1.5f);

    if (hovered >= 0 && hovered < count && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        se::ui::SyncWidgetFromRender(win.id, w.id, static_cast<float>(hovered), hovered, w.bool_val);
        se::ui::UiEvent ev{};
        ev.win_id = win.id;
        ev.elem_id = w.id;
        ev.event_type = "radial_select";
        ev.int_value = hovered;
        ev.float_value = static_cast<float>(hovered);
        ev.string_value = w.items[static_cast<std::size_t>(hovered)];
        ev.value_kind = se::ui::ValueKind::Int;
        se::ui::PushEvent(std::move(ev));
    }
}

void RenderSingleWidget(IDirect3DDevice9* device, const se::ui::Window& win,
                        const se::ui::Widget& w, float vpW, float vpH,
                        const se::ui::Theme& theme) {
    if (!w.visible) return;
    ImGui::PushID(w.id.c_str());

    switch (w.kind) {
    case se::ui::WidgetKind::Text: {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(w.color[0], w.color[1], w.color[2], w.color[3]));
        ImGui::TextUnformatted(w.label.c_str());
        ImGui::PopStyleColor();
        break;
    }
    case se::ui::WidgetKind::Button: {
        if (ImGui::Button(w.label.c_str(), ImVec2(w.w, w.h))) {
            se::ui::UiEvent ev{};
            ev.win_id = win.id;
            ev.elem_id = w.id;
            ev.event_type = "click";
            ev.int_value = 1;
            ev.float_value = 1.0f;
            ev.string_value = w.label;
            ev.value_kind = se::ui::ValueKind::Int;
            se::ui::PushEvent(std::move(ev));
        }
        break;
    }
    case se::ui::WidgetKind::Slider: {
        float val = w.float_val;
        if (ImGui::SliderFloat(w.label.c_str(), &val, w.min_val, w.max_val)) {
            se::ui::SyncWidgetFromRender(win.id, w.id, val, static_cast<int>(val), false);
            se::ui::UiEvent ev{};
            ev.win_id = win.id;
            ev.elem_id = w.id;
            ev.event_type = "change";
            ev.float_value = val;
            ev.int_value = static_cast<int>(val);
            ev.value_kind = se::ui::ValueKind::Float;
            se::ui::PushEvent(std::move(ev));
        }
        break;
    }
    case se::ui::WidgetKind::Checkbox: {
        bool checked = w.bool_val;
        if (ImGui::Checkbox(w.label.c_str(), &checked)) {
            se::ui::SyncWidgetFromRender(win.id, w.id, checked ? 1.0f : 0.0f, checked ? 1 : 0, checked);
            se::ui::UiEvent ev{};
            ev.win_id = win.id;
            ev.elem_id = w.id;
            ev.event_type = "change";
            ev.int_value = checked ? 1 : 0;
            ev.float_value = checked ? 1.0f : 0.0f;
            ev.value_kind = se::ui::ValueKind::Bool;
            se::ui::PushEvent(std::move(ev));
        }
        break;
    }
    case se::ui::WidgetKind::Combo: {
        const char* preview = (w.int_val >= 0 && w.int_val < static_cast<int>(w.items.size()))
            ? w.items[static_cast<std::size_t>(w.int_val)].c_str()
            : "";
        if (ImGui::BeginCombo(w.label.c_str(), preview)) {
            for (int i = 0; i < static_cast<int>(w.items.size()); ++i) {
                const bool isSel = (i == w.int_val);
                ImGui::PushID(i);
                if (ImGui::Selectable(w.items[static_cast<std::size_t>(i)].c_str(), isSel)) {
                    if (i != w.int_val) {
                        se::ui::SyncWidgetFromRender(win.id, w.id, static_cast<float>(i), i, false);
                        se::ui::UiEvent ev{};
                        ev.win_id = win.id;
                        ev.elem_id = w.id;
                        ev.event_type = "change";
                        ev.int_value = i;
                        ev.float_value = static_cast<float>(i);
                        ev.string_value = w.items[static_cast<std::size_t>(i)];
                        ev.value_kind = se::ui::ValueKind::Int;
                        se::ui::PushEvent(std::move(ev));
                    }
                }
                if (isSel) {
                    ImGui::SetItemDefaultFocus();
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        break;
    }
    case se::ui::WidgetKind::ProgressBar: {
        ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(w.color[0], w.color[1], w.color[2], w.color[3]));
        ImGui::ProgressBar(w.float_val, ImVec2(-FLT_MIN, 0.0f),
                           w.label.empty() ? nullptr : w.label.c_str());
        ImGui::PopStyleColor();
        break;
    }
    case se::ui::WidgetKind::Image: {
        IDirect3DTexture9* tex = GetOrCreateUiTexture(device, w.image_abs_path);
        if (tex) {
            ImGui::Image(static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(tex)),
                         ImVec2(w.w, w.h));
        } else {
            ImGui::TextDisabled("[image: %s]", w.rel_path.c_str());
        }
        break;
    }
    case se::ui::WidgetKind::Separator: {
        ImGui::Separator();
        break;
    }
    case se::ui::WidgetKind::TabBar: {
        if (ImGui::BeginTabBar(w.id.c_str())) {
            int tabIdx = 0;
            for (const auto& tab : win.widgets) {
                if (tab.kind != se::ui::WidgetKind::Tab || tab.parent_tab_bar_id != w.id) {
                    continue;
                }
                std::string tabTitle = tab.label + "###" + tab.id;
                if (ImGui::BeginTabItem(tabTitle.c_str())) {
                    if (!tab.bool_val) {
                        se::ui::SetActiveTab(win.id, w.id, tab.id);
                        se::ui::UiEvent ev{};
                        ev.win_id = win.id;
                        ev.elem_id = w.id;
                        ev.event_type = "change";
                        ev.int_value = tabIdx;
                        ev.float_value = static_cast<float>(tabIdx);
                        ev.string_value = tab.id;
                        ev.value_kind = se::ui::ValueKind::String;
                        se::ui::PushEvent(std::move(ev));
                    }
                    for (const auto& child : win.widgets) {
                        if (!child.parent_tab_id.empty() && child.parent_tab_id == tab.id) {
                            RenderSingleWidget(device, win, child, vpW, vpH, theme);
                        }
                    }
                    ImGui::EndTabItem();
                }
                ++tabIdx;
            }
            ImGui::EndTabBar();
        }
        break;
    }
    case se::ui::WidgetKind::RadialWheel: {
        RenderRadialWheelWidget(win, w, vpW, vpH, theme);
        break;
    }
    case se::ui::WidgetKind::Tab:
        // Rendered by its parent TabBar.
        break;
    }

    ImGui::PopID();
}

void RenderDeclarativeWindows(IDirect3DDevice9* device, float vpW, float vpH, const se::ui::Theme& theme) {
    const auto windows = se::ui::SnapshotVisibleWindows();
    for (const auto& win : windows) {
        ImGuiWindowFlags imFlags = ImGuiWindowFlags_NoSavedSettings;
        if ((win.flags & se::ui::kWinFlagNoTitleBar) != 0u) imFlags |= ImGuiWindowFlags_NoTitleBar;
        if ((win.flags & se::ui::kWinFlagNoResize) != 0u) imFlags |= ImGuiWindowFlags_NoResize;
        if ((win.flags & se::ui::kWinFlagNoMove) != 0u) imFlags |= ImGuiWindowFlags_NoMove;
        if ((win.flags & se::ui::kWinFlagNoBackground) != 0u) imFlags |= ImGuiWindowFlags_NoBackground;
        if ((win.flags & se::ui::kWinFlagAutoResize) != 0u) imFlags |= ImGuiWindowFlags_AlwaysAutoResize;
        if (!win.interactive) imFlags |= ImGuiWindowFlags_NoInputs;

        const ImGuiCond cond = win.rect_dirty ? ImGuiCond_Always : ImGuiCond_FirstUseEver;
        ImGui::SetNextWindowPos(ImVec2(win.x, win.y), cond);
        if ((win.flags & se::ui::kWinFlagAutoResize) == 0u) {
            ImGui::SetNextWindowSize(ImVec2(win.w, win.h), cond);
        }
        if (win.rect_dirty) {
            se::ui::ClearWindowRectDirty(win.id);
        }

        const std::string titleWithId = win.title + "###lmse_win_" + win.id;
        bool open = true;
        bool* pOpen = ((win.flags & se::ui::kWinFlagNoClose) == 0u) ? &open : nullptr;

        if (ImGui::Begin(titleWithId.c_str(), pOpen, imFlags)) {
            for (const auto& w : win.widgets) {
                if (w.kind == se::ui::WidgetKind::Tab || !w.parent_tab_id.empty()) {
                    continue;
                }
                RenderSingleWidget(device, win, w, vpW, vpH, theme);
            }
        }
        ImGui::End();

        if (pOpen && !open) {
            se::ui::SetWindowVisible(win.id, false);
            se::ui::UiEvent ev{};
            ev.win_id = win.id;
            ev.elem_id = "";
            ev.event_type = "close";
            ev.int_value = 0;
            ev.value_kind = se::ui::ValueKind::Int;
            se::ui::PushEvent(std::move(ev));
        }
    }
}

// =========================================================================
// Tabbed ImGui Developer Inspector (se_devoverlay 1)
// =========================================================================

struct PoolRowCache {
    int type = 0;
    const char* name = "";
    std::uint32_t used = 0u;
    std::uint32_t cap = 0u;
    std::uint32_t stock = 0u;
};

struct DevInspectorState {
    std::chrono::steady_clock::time_point lastPoolRefresh{};
    std::chrono::steady_clock::time_point lastEntRefresh{};
    std::chrono::steady_clock::time_point lastThreadRefresh{};

    int entryPoolUsed = 0;
    int entryPoolPeak = 0;
    std::uint32_t entryPoolCap = 0u;
    std::vector<PoolRowCache> poolRows;
    char poolFilter[64]{};

    int svState = 0;
    int numEntities = 0;
    std::uint32_t activeEntities = 0u;
    std::vector<std::pair<std::string, std::uint32_t>> entClasses;
    char entFilter[64]{};

    std::uint32_t srvVars = 0u;
    std::uint32_t srvThreads = 0u;
    std::uint32_t cliVars = 0u;
    std::uint32_t cliThreads = 0u;
    std::vector<std::string> srvThreadLocs;
    std::vector<std::string> cliThreadLocs;
    char threadFilter[64]{};

    char dvarFilter[64]{};
    char dvarLookupName[128]{};
    char dvarEditValue[128]{};
    std::string dvarStatus;
    std::vector<std::string> trackedDvars;
    bool dvarsInitialized = false;
};

DevInspectorState g_devState{};

bool ContainsCaseInsensitive(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    auto it = std::search(
        hay.begin(), hay.end(), needle.begin(), needle.end(),
        [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) ==
                   std::tolower(static_cast<unsigned char>(b));
        });
    return it != hay.end();
}

std::uint32_t CountPoolUsedSafe(int type, const se::pools::PoolSpec& spec, std::uint32_t cap) {
    void* poolPtr = DB_XAssetPool[type];
    if (!poolPtr || cap == 0u) return 0u;

    if (spec.header_offset > 0u && cap > 1u && spec.entry_stride > 0u) {
        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(poolPtr);
        const std::uintptr_t entriesBegin = base + spec.header_offset;
        const std::uintptr_t entriesEnd = entriesBegin + static_cast<std::uintptr_t>(cap) * spec.entry_stride;

        kSys_EnterCriticalSection(kCritSect_DB);
        std::uint32_t freeCount = 0u;
        void* node = *reinterpret_cast<void* const*>(base);
        while (node && freeCount < cap) {
            const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(node);
            if (addr < entriesBegin || addr >= entriesEnd) break;
            ++freeCount;
            node = *reinterpret_cast<void* const*>(addr);
        }
        kSys_LeaveCriticalSection(kCritSect_DB);
        return (freeCount <= cap) ? (cap - freeCount) : 0u;
    }

    const int linked = kDB_GetAllXAssetOfType(type, nullptr);
    return (linked > 0) ? static_cast<std::uint32_t>(linked) : 0u;
}

void RefreshPoolSnapshot(const std::chrono::steady_clock::time_point& now) {
    if (!g_devState.poolRows.empty() &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - g_devState.lastPoolRefresh).count() < 250) {
        return;
    }
    g_devState.lastPoolRefresh = now;
    g_devState.entryPoolUsed = *reinterpret_cast<const int*>(kEntryPoolUsedAddr);
    g_devState.entryPoolPeak = *reinterpret_cast<const int*>(kEntryPoolPeakAddr);
    g_devState.entryPoolCap = se::pools::GetAssetEntryPoolCapacity();

    g_devState.poolRows.clear();
    g_devState.poolRows.reserve(static_cast<std::size_t>(se::pools::kAssetTypeCount));
    for (int i = 0; i < se::pools::kAssetTypeCount; ++i) {
        const se::pools::PoolSpec* spec = se::pools::GetPoolSpec(i);
        if (!spec) continue;
        const std::uint32_t cap = static_cast<std::uint32_t>(g_poolSize[i]);
        const std::uint32_t used = CountPoolUsedSafe(i, *spec, cap);
        g_devState.poolRows.push_back(PoolRowCache{i, spec->name, used, cap, spec->stock_capacity});
    }
}

void RefreshEntitySnapshot(const std::chrono::steady_clock::time_point& now) {
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - g_devState.lastEntRefresh).count() < 250) {
        return;
    }
    g_devState.lastEntRefresh = now;
    g_devState.svState = *reinterpret_cast<const int*>(kSvStateAddr);
    g_devState.entClasses.clear();
    g_devState.activeEntities = 0u;
    g_devState.numEntities = 0;
    if (g_devState.svState != 2) return;

    const int rawNum = *reinterpret_cast<const int*>(kLevelNumEntitiesAddr);
    const int numEnts = (rawNum < 0) ? 0 : ((rawNum > MAX_GENTITIES) ? MAX_GENTITIES : rawNum);
    g_devState.numEntities = numEnts;

    std::unordered_map<std::string, std::uint32_t> byClass;
    for (int i = 0; i < numEnts; ++i) {
        const auto* ent = reinterpret_cast<const std::uint8_t*>(
            kGEntitiesBaseAddr + static_cast<std::size_t>(i) * kGEntityStride);
        if (ent[0xDDu] == 0u) continue;
        ++g_devState.activeEntities;
        const std::uint16_t classId = *reinterpret_cast<const std::uint16_t*>(ent + 0x15Cu);
        const char* clsName = classId ? kSL_ConvertToString(classId, 0) : nullptr;
        byClass[(clsName && *clsName) ? clsName : "<unnamed>"] += 1u;
    }

    g_devState.entClasses.assign(byClass.begin(), byClass.end());
    std::sort(g_devState.entClasses.begin(), g_devState.entClasses.end(),
              [](const auto& a, const auto& b) {
                  if (a.second != b.second) return a.second > b.second;
                  return a.first < b.first;
              });
}

void CollectVmThreadsSnapshot(scriptInstance_t inst, std::uint32_t& outVars,
                              std::uint32_t& outThreads, std::vector<std::string>& outLocs) {
    outVars = 0u;
    outThreads = 0u;
    outLocs.clear();
    if (!se::vm::IsVmActive(inst)) return;

    const char* progBegin = gScrVarPub[inst].programBuffer;
    const char* progEnd = gScrVarPub[inst].endScriptBuffer;
    const auto* varBase = *reinterpret_cast<const std::uint8_t* const*>(
        kScrVarGlobAddr + static_cast<std::uintptr_t>(inst) * 0x80u);
    if (!varBase || !IsReadableRange(varBase, 16u)) return;

    const std::uint32_t childStart = (inst == SCRIPTINSTANCE_SERVER) ? 0x6000u : 0x4002u;
    constexpr std::uint32_t kChildSlots = 0xFFFDu;
    const std::uint8_t* cur = varBase + static_cast<std::size_t>(childStart + 1u) * 16u;
    for (std::uint32_t i = 0u; i < kChildSlots; ++i) {
        const std::uint8_t flags = cur[8];
        if ((flags & 0x60u) != 0u) {
            ++outVars;
            if ((flags & 0x1Fu) == 0x0Au) {
                ++outThreads;
                if (outLocs.size() < 96u) {
                    const auto* stackBuf = *reinterpret_cast<const std::uint8_t* const*>(cur + 4u);
                    if (stackBuf && IsReadableRange(stackBuf, 4u)) {
                        const char* pos = *reinterpret_cast<const char* const*>(stackBuf);
                        if (pos && pos > progBegin && pos < progEnd) {
                            outLocs.push_back(SE_FormatOrigin(SE_ResolveCodePos(inst, pos)));
                        }
                    }
                }
            }
        }
        cur += 16u;
    }
}

void RefreshThreadSnapshot(const std::chrono::steady_clock::time_point& now) {
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - g_devState.lastThreadRefresh).count() < 250) {
        return;
    }
    g_devState.lastThreadRefresh = now;
    CollectVmThreadsSnapshot(SCRIPTINSTANCE_SERVER, g_devState.srvVars, g_devState.srvThreads, g_devState.srvThreadLocs);
    CollectVmThreadsSnapshot(SCRIPTINSTANCE_CLIENT, g_devState.cliVars, g_devState.cliThreads, g_devState.cliThreadLocs);
}

void EnsureTrackedDvarsInitialized() {
    if (g_devState.dvarsInitialized) return;
    g_devState.dvarsInitialized = true;
    static constexpr const char* kDefaultDvars[] = {
        "se_devoverlay", "mapname", "fs_game", "gm_version", "gm_build_date",
        "developer", "developer_script", "scr_suppressErrors", "zombiemode",
        "cl_ingame", "cl_paused", "com_sv_running", "com_maxfps", "timescale",
        "cg_fov", "cg_fovScale", "cg_drawFPS", "cg_drawViewpos", "cg_drawVersion",
        "r_fullscreen", "r_noborder", "r_d3d9ex", "r_mode", "r_lockPvs", "r_showTess",
        "sm_quality", "con_extcon", "g_speed", "bg_gravity", "g_ai",
        "player_sustainAmmo", "g_debugBullets", "perk_weapRateEnhanced",
        "perk_fastOffhandRate", "sv_cheats", "sv_floodProtect"
    };
    for (const char* name : kDefaultDvars) {
        g_devState.trackedDvars.emplace_back(name);
    }
}

const char* DvarTypeLabel(dvarType_t t) {
    switch (t) {
    case DVAR_TYPE_BOOL:   return "bool";
    case DVAR_TYPE_FLOAT:  return "float";
    case DVAR_TYPE_FLOAT_2:return "vec2";
    case DVAR_TYPE_FLOAT_3:return "vec3";
    case DVAR_TYPE_FLOAT_4:return "vec4";
    case DVAR_TYPE_INT:    return "int";
    case DVAR_TYPE_ENUM:   return "enum";
    case DVAR_TYPE_STRING: return "string";
    case DVAR_TYPE_COLOR:  return "color";
    case DVAR_TYPE_INT64:  return "int64";
    default:               return "other";
    }
}

std::string FormatDvarValue(const dvar_s* d) {
    if (!d) return "<null>";
    char buf[128]{};
    switch (d->type) {
    case DVAR_TYPE_BOOL:
        return d->current.enabled ? "true (1)" : "false (0)";
    case DVAR_TYPE_INT:
        std::snprintf(buf, sizeof(buf), "%d", d->current.integer);
        return buf;
    case DVAR_TYPE_FLOAT:
        std::snprintf(buf, sizeof(buf), "%.4g", d->current.value);
        return buf;
    case DVAR_TYPE_ENUM:
        if (d->domain.enumeration.strings &&
            d->current.integer >= 0 &&
            d->current.integer < d->domain.enumeration.stringCount &&
            d->domain.enumeration.strings[d->current.integer]) {
            return d->domain.enumeration.strings[d->current.integer];
        }
        std::snprintf(buf, sizeof(buf), "%d", d->current.integer);
        return buf;
    case DVAR_TYPE_STRING:
        return d->current.string ? d->current.string : "";
    case DVAR_TYPE_FLOAT_2:
        std::snprintf(buf, sizeof(buf), "(%.2f, %.2f)", d->current.vector[0], d->current.vector[1]);
        return buf;
    case DVAR_TYPE_FLOAT_3:
        std::snprintf(buf, sizeof(buf), "(%.2f, %.2f, %.2f)",
                      d->current.vector[0], d->current.vector[1], d->current.vector[2]);
        return buf;
    case DVAR_TYPE_FLOAT_4:
        std::snprintf(buf, sizeof(buf), "(%.2f, %.2f, %.2f, %.2f)",
                      d->current.vector[0], d->current.vector[1],
                      d->current.vector[2], d->current.vector[3]);
        return buf;
    default:
        std::snprintf(buf, sizeof(buf), "0x%X", d->current.unsignedInt);
        return buf;
    }
}

void RenderDevOverlayInspector(const std::chrono::steady_clock::time_point& now) {
    ImGui::SetNextWindowPos(ImVec2(14.0f, 14.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(680.0f, 440.0f), ImGuiCond_FirstUseEver);

    bool open = true;
    const std::string title = std::string("LinkerMod-SE v") + LMSE_VERSION_STRING +
                              " Dev Inspector###lmse_devoverlay";
    if (!ImGui::Begin(title.c_str(), &open, ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::End();
        return;
    }
    ImGui::SetWindowFontScale(1.0f);

    if (!open && g_seDevOverlayDvar) {
        Dvar_SetBool(g_seDevOverlayDvar, false);
    }

    if (ImGui::BeginTabBar("lmse_dev_tabs")) {
        // Tab 1: Overview / FPS
        if (ImGui::BeginTabItem("Overview")) {
            const float frameMs = (g_uiSmoothedFps > 0.1f) ? (1000.0f / g_uiSmoothedFps) : 0.0f;
            ImGui::Text("LinkerMod-SE v%s  |  ImGui v%s", LMSE_VERSION_STRING, IMGUI_VERSION);
            ImGui::Text("FPS: %.1f (%.2f ms)", g_uiSmoothedFps, frameMs);
            ImGui::PlotLines("##fps_graph", g_fpsHistory.data(), static_cast<int>(g_fpsHistory.size()),
                             static_cast<int>(g_fpsHistoryCursor), nullptr, 0.0f, 240.0f, ImVec2(-FLT_MIN, 54.0f));
            ImGui::Separator();

            const char* mapname = Dvar_GetString("mapname");
            const char* fsGame = (fs_gameDirVar && fs_gameDirVar->current.string) ? fs_gameDirVar->current.string : "";
            const int connState = *reinterpret_cast<const int*>(kClientConnStateAddr);
            int activeEnts = 0;
            for (int i = 0; i < MAX_GENTITIES; ++i) {
                const auto* ent = reinterpret_cast<const std::uint8_t*>(&g_entities[i]);
                if (*(ent + 0xDDu) != 0u) ++activeEnts;
            }
            float cx = 0.0f, cy = 0.0f;
            se::input::GetCursorPos(cx, cy);

            ImGui::Text("Map: %s   |   Mod: %s",
                        (mapname && *mapname) ? mapname : "<none>",
                        (fsGame && *fsGame) ? fsGame : "<base>");
            ImGui::Text("ConnState: %d   |   Entities: %d / %d", connState, activeEnts, MAX_GENTITIES);
            ImGui::Text("Overlays: %u   Shaders: %u   Image Swaps: %u   Audio Voices: %u",
                        static_cast<unsigned int>(se::overlay::OverlayCount()),
                        static_cast<unsigned int>(se::overlay::ActivePostShaderCount()),
                        static_cast<unsigned int>(se::overlay::SwappedImageCount()),
                        static_cast<unsigned int>(se::audio::Engine().ActiveVoiceCount()));
            ImGui::Text("UI Windows: %u visible / %u total   |   UI Passes: %u   |   Events Dispatched: %u",
                        static_cast<unsigned int>(se::ui::VisibleWindowCount()),
                        static_cast<unsigned int>(se::ui::WindowCount()),
                        static_cast<unsigned int>(se::ui::GetUiRenderPassCount()),
                        static_cast<unsigned int>(se::ui::GetEventsDispatchedCount()));
            ImGui::Text("HUD Mask: 0x%04X   |   Cursor: %s (%.0f, %.0f)   |   Consume: 0x%04X",
                        se::overlay::GetHiddenHudMask(),
                        se::input::GetCursorMode() ? "ON" : "OFF", cx, cy,
                        se::input::GetConsumeMask());
            ImGui::EndTabItem();
        }

        // Tab 2: 43 Asset Pools
        if (ImGui::BeginTabItem("Asset Pools")) {
            RefreshPoolSnapshot(now);
            const float entryFrac = g_devState.entryPoolCap
                ? static_cast<float>(g_devState.entryPoolUsed) / static_cast<float>(g_devState.entryPoolCap)
                : 0.0f;
            char entryBuf[96]{};
            std::snprintf(entryBuf, sizeof(entryBuf), "XAssetEntryPool: %d / %u (peak %d, %.1f%%)",
                          g_devState.entryPoolUsed, g_devState.entryPoolCap,
                          g_devState.entryPoolPeak, entryFrac * 100.0f);
            ImGui::ProgressBar(entryFrac, ImVec2(-FLT_MIN, 0.0f), entryBuf);
            ImGui::InputText("Filter##pool_filter", g_devState.poolFilter, sizeof(g_devState.poolFilter));

            if (ImGui::BeginTable("pools_tbl", 5,
                                  ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                                  ImVec2(0.0f, 240.0f))) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 32.0f);
                ImGui::TableSetupColumn("Pool", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Used", ImGuiTableColumnFlags_WidthFixed, 64.0f);
                ImGui::TableSetupColumn("Cap", ImGuiTableColumnFlags_WidthFixed, 64.0f);
                ImGui::TableSetupColumn("Usage", ImGuiTableColumnFlags_WidthFixed, 68.0f);
                ImGui::TableHeadersRow();

                for (const auto& row : g_devState.poolRows) {
                    if (!ContainsCaseInsensitive(row.name, g_devState.poolFilter)) continue;
                    const float pct = row.cap
                        ? (100.0f * static_cast<float>(row.used) / static_cast<float>(row.cap))
                        : 0.0f;
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::Text("%2d", row.type);
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(row.name);
                    ImGui::TableSetColumnIndex(2);
                    ImGui::Text("%u", row.used);
                    ImGui::TableSetColumnIndex(3);
                    ImGui::Text("%u", row.cap);
                    ImGui::TableSetColumnIndex(4);
                    if (pct >= 90.0f) {
                        ImGui::TextColored(ImVec4(1.0f, 0.30f, 0.30f, 1.0f), "%.1f%%", pct);
                    } else if (pct >= 75.0f) {
                        ImGui::TextColored(ImVec4(1.0f, 0.80f, 0.20f, 1.0f), "%.1f%%", pct);
                    } else {
                        ImGui::Text("%.1f%%", pct);
                    }
                }
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }

        // Tab 3: Entity G_Spawn Breakdown
        if (ImGui::BeginTabItem("Entities")) {
            RefreshEntitySnapshot(now);
            if (g_devState.svState != 2) {
                ImGui::TextDisabled("Server not active (sv.state=%d).", g_devState.svState);
            } else {
                const float frac = static_cast<float>(g_devState.activeEntities) / static_cast<float>(MAX_GENTITIES);
                char hdr[96]{};
                std::snprintf(hdr, sizeof(hdr), "Active: %u / %d (num_entities=%d)",
                              g_devState.activeEntities, MAX_GENTITIES, g_devState.numEntities);
                ImGui::ProgressBar(frac, ImVec2(-FLT_MIN, 0.0f), hdr);
                ImGui::InputText("Filter##ent_filter", g_devState.entFilter, sizeof(g_devState.entFilter));

                if (ImGui::BeginTable("ents_tbl", 2,
                                      ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_ScrollY,
                                      ImVec2(0.0f, 240.0f))) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthFixed, 72.0f);
                    ImGui::TableSetupColumn("Classname", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableHeadersRow();

                    for (const auto& kv : g_devState.entClasses) {
                        if (!ContainsCaseInsensitive(kv.first, g_devState.entFilter)) continue;
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%u", kv.second);
                        ImGui::TableSetColumnIndex(1);
                        ImGui::TextUnformatted(kv.first.c_str());
                    }
                    ImGui::EndTable();
                }
            }
            ImGui::EndTabItem();
        }

        // Tab 4: Active GSC / CSC Threads
        if (ImGui::BeginTabItem("GSC Threads")) {
            RefreshThreadSnapshot(now);
            ImGui::Text("Server VM: vars=%u/65533  threads=%u  detours=%u  listeners=%u",
                        g_devState.srvVars, g_devState.srvThreads,
                        static_cast<unsigned int>(se::detours::ActiveDetourCount(SCRIPTINSTANCE_SERVER)),
                        static_cast<unsigned int>(se::events::TotalListenerCount(SCRIPTINSTANCE_SERVER)));
            ImGui::Text("Client VM: vars=%u/65533  threads=%u  detours=%u  listeners=%u",
                        g_devState.cliVars, g_devState.cliThreads,
                        static_cast<unsigned int>(se::detours::ActiveDetourCount(SCRIPTINSTANCE_CLIENT)),
                        static_cast<unsigned int>(se::events::TotalListenerCount(SCRIPTINSTANCE_CLIENT)));
            ImGui::InputText("Filter##thr_filter", g_devState.threadFilter, sizeof(g_devState.threadFilter));

            if (ImGui::BeginChild("thr_scroll", ImVec2(0.0f, 220.0f), true)) {
                ImGui::TextColored(ImVec4(0.45f, 0.85f, 1.0f, 1.0f), "Server Threads (%u shown):",
                                   static_cast<unsigned int>(g_devState.srvThreadLocs.size()));
                for (const auto& loc : g_devState.srvThreadLocs) {
                    if (!ContainsCaseInsensitive(loc, g_devState.threadFilter)) continue;
                    ImGui::BulletText("%s", loc.c_str());
                }
                ImGui::Separator();
                ImGui::TextColored(ImVec4(0.65f, 1.0f, 0.65f, 1.0f), "Client Threads (%u shown):",
                                   static_cast<unsigned int>(g_devState.cliThreadLocs.size()));
                for (const auto& loc : g_devState.cliThreadLocs) {
                    if (!ContainsCaseInsensitive(loc, g_devState.threadFilter)) continue;
                    ImGui::BulletText("%s", loc.c_str());
                }
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }

        // Tab 5: DVAR Explorer
        if (ImGui::BeginTabItem("DVAR Explorer")) {
            EnsureTrackedDvarsInitialized();
            ImGui::InputText("Filter##dvar_filter", g_devState.dvarFilter, sizeof(g_devState.dvarFilter));

            ImGui::SetNextItemWidth(170.0f);
            ImGui::InputTextWithHint("##dvar_lookup", "DVAR name", g_devState.dvarLookupName, sizeof(g_devState.dvarLookupName));
            ImGui::SameLine();
            ImGui::SetNextItemWidth(150.0f);
            ImGui::InputTextWithHint("##dvar_edit", "New value", g_devState.dvarEditValue, sizeof(g_devState.dvarEditValue));
            ImGui::SameLine();
            if (ImGui::Button("Set / Track")) {
                if (g_devState.dvarLookupName[0] != '\0') {
                    dvar_s* d = Dvar_FindVar(g_devState.dvarLookupName);
                    if (!d) {
                        g_devState.dvarStatus = std::string("Not found: ") + g_devState.dvarLookupName;
                    } else {
                        const std::string nameStr(d->name ? d->name : g_devState.dvarLookupName);
                        if (std::find(g_devState.trackedDvars.begin(), g_devState.trackedDvars.end(), nameStr) ==
                            g_devState.trackedDvars.end()) {
                            g_devState.trackedDvars.push_back(nameStr);
                        }
                        if (g_devState.dvarEditValue[0] != '\0') {
                            Dvar_SetFromStringByNameFromSource(nameStr.c_str(), g_devState.dvarEditValue,
                                                               DVAR_SOURCE_EXTERNAL, 0u);
                            g_devState.dvarStatus = "Updated " + nameStr + " = " + g_devState.dvarEditValue;
                        } else {
                            g_devState.dvarStatus = nameStr + " = " + FormatDvarValue(d);
                        }
                    }
                }
            }
            if (!g_devState.dvarStatus.empty()) {
                ImGui::TextDisabled("%s", g_devState.dvarStatus.c_str());
            }

            if (ImGui::BeginTable("dvars_tbl", 3,
                                  ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                                  ImVec2(0.0f, 200.0f))) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 54.0f);
                ImGui::TableSetupColumn("Current Value", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();

                for (const auto& name : g_devState.trackedDvars) {
                    if (!ContainsCaseInsensitive(name, g_devState.dvarFilter)) continue;
                    dvar_s* d = Dvar_FindVar(name.c_str());
                    if (!d) continue;
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(name.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(DvarTypeLabel(d->type));
                    ImGui::TableSetColumnIndex(2);
                    if (d->type == DVAR_TYPE_BOOL) {
                        bool b = d->current.enabled;
                        std::string chkId = "##chk_" + name;
                        if (ImGui::Checkbox(chkId.c_str(), &b)) {
                            Dvar_SetBool(d, b);
                        }
                        ImGui::SameLine();
                        ImGui::TextUnformatted(b ? "true" : "false");
                    } else {
                        const std::string val = FormatDvarValue(d);
                        ImGui::TextUnformatted(val.c_str());
                    }
                }
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }

        // Tab 6: Loaded Plugins
        if (ImGui::BeginTabItem("Plugins")) {
            const auto plugins = se::plugins::ListPlugins();
            ImGui::Text("Loaded Native Plugins: %u   |   Plugin UI Callbacks: %u",
                        static_cast<unsigned int>(plugins.size()),
                        static_cast<unsigned int>(se::ui::PluginCallbackCount()));
            if (plugins.empty()) {
                ImGui::TextDisabled("No native DLL plugins loaded.");
            } else if (ImGui::BeginTable("plugins_tbl", 5,
                                         ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                         ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                                         ImVec2(0.0f, 240.0f))) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Ver", ImGuiTableColumnFlags_WidthFixed, 56.0f);
                ImGui::TableSetupColumn("Scope", ImGuiTableColumnFlags_WidthFixed, 56.0f);
                ImGui::TableSetupColumn("API", ImGuiTableColumnFlags_WidthFixed, 36.0f);
                ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                ImGui::TableHeadersRow();

                for (const auto& p : plugins) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(p.name.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(p.version.c_str());
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextUnformatted(p.scope.c_str());
                    ImGui::TableSetColumnIndex(3);
                    ImGui::Text("v%u", p.apiVersion);
                    ImGui::TableSetColumnIndex(4);
                    if (p.faulted) {
                        ImGui::TextColored(ImVec4(1.0f, 0.30f, 0.30f, 1.0f), "FAULTED");
                    } else {
                        ImGui::TextColored(ImVec4(0.30f, 0.95f, 0.45f, 1.0f), "ACTIVE");
                    }
                }
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }

        SE_ProfilerRenderImGuiTab();

        ImGui::EndTabBar();
    }

    ImGui::End();
}

// =========================================================================
// GSC / CSC Parameter Reading Helpers
// =========================================================================

bool IsFiniteVec3(const float v[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

int SafeFloatToInt(float v, int defVal) {
    if (!std::isfinite(v)) return defVal;
    const double d = static_cast<double>(v);
    constexpr double kMaxI = static_cast<double>((std::numeric_limits<int>::max)());
    constexpr double kMinI = static_cast<double>((std::numeric_limits<int>::min)());
    if (d >= kMaxI) return (std::numeric_limits<int>::max)();
    if (d <= kMinI) return (std::numeric_limits<int>::min)();
    return static_cast<int>(d);
}

float ReadFloatArg(scriptInstance_t inst, unsigned int idx, float defVal) {
    if (idx >= se::vm::GetNumParam(inst)) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(idx, inst);
        return std::isfinite(v) ? v : defVal;
    }
    if (t == se::vm::kVarInteger) return static_cast<float>(se::vm::GetInt(idx, inst));
    return defVal;
}

int ReadIntArg(scriptInstance_t inst, unsigned int idx, int defVal) {
    if (idx >= se::vm::GetNumParam(inst)) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return SafeFloatToInt(se::vm::GetFloat(idx, inst), defVal);
    return defVal;
}

bool ReadVec3ArgSafe(scriptInstance_t inst, unsigned int idx, float outVec[3]) {
    if (idx >= se::vm::GetNumParam(inst) || se::vm::GetType(idx, inst) != se::vm::kVarVector) {
        return false;
    }
    float tmp[3]{};
    se::vm::GetVector(idx, tmp, inst);
    if (!IsFiniteVec3(tmp)) return false;
    outVec[0] = tmp[0];
    outVec[1] = tmp[1];
    outVec[2] = tmp[2];
    return true;
}

std::string ReadStringArg(scriptInstance_t inst, unsigned int idx, const char* defVal = "") {
    if (idx >= se::vm::GetNumParam(inst)) return defVal ? defVal : "";
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarString || t == se::vm::kVarIString) {
        const char* s = se::vm::GetString(idx, inst);
        return s ? s : "";
    }
    return defVal ? defVal : "";
}

std::vector<std::string> ReadStringListArg(scriptInstance_t inst, unsigned int idx) {
    std::vector<std::string> out;
    if (idx >= se::vm::GetNumParam(inst)) return out;
    const int t = se::vm::GetType(idx, inst);

    if (t == se::vm::kVarString || t == se::vm::kVarIString) {
        const char* raw = se::vm::GetString(idx, inst);
        if (!raw) return out;
        std::string_view sv(raw);
        std::size_t start = 0u;
        while (start <= sv.size()) {
            const std::size_t sep = sv.find('|', start);
            const std::string_view part = (sep == std::string_view::npos)
                ? sv.substr(start) : sv.substr(start, sep - start);
            if (!part.empty()) {
                out.emplace_back(part);
            }
            if (sep == std::string_view::npos) break;
            start = sep + 1u;
        }
        return out;
    }

    if (t == se::vm::kVarPointer) {
        const unsigned int objId = se::vm::GetObject(idx, inst);
        const unsigned int objType = (objId != 0u) ? se::vm::GetObjectType(inst, objId) : 0u;
        if (objType != se::vm::kObjTypeArray && objType != se::vm::kObjTypeStruct) {
            return out;
        }
        std::vector<se::vm::ChildVarEntry> children;
        if (!se::vm::ReadArrayOrStructChildren(inst, objId, children)) return out;

        std::vector<std::pair<int, std::string>> indexed;
        std::vector<std::string> fallback;
        for (const auto& c : children) {
            std::string valStr;
            if (c.valueType == se::vm::kVarString || c.valueType == se::vm::kVarIString) {
                const char* s = se::vm::SL_ConvertToString(c.u.stringValue, inst);
                if (s) valStr = s;
            } else if (c.valueType == se::vm::kVarInteger) {
                valStr = std::to_string(c.u.intValue);
            } else if (c.valueType == se::vm::kVarFloat && std::isfinite(c.u.floatValue)) {
                char numBuf[32]{};
                std::snprintf(numBuf, sizeof(numBuf), "%g", c.u.floatValue);
                valStr = numBuf;
            }
            if (c.isIntKey) {
                indexed.emplace_back(c.intKey, std::move(valStr));
            } else {
                fallback.push_back(std::move(valStr));
            }
        }
        std::sort(indexed.begin(), indexed.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& kv : indexed) out.push_back(std::move(kv.second));
        for (auto& s : fallback) out.push_back(std::move(s));
    }
    return out;
}

// =========================================================================
// GSC / CSC Builtins (SE_UI_*)
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_CreateWindow() {
    if (se::vm::GetNumParam(Inst) < 6) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string id = ReadStringArg(Inst, 0);
    const std::string title = ReadStringArg(Inst, 1);
    const float x = ReadFloatArg(Inst, 2, 50.0f);
    const float y = ReadFloatArg(Inst, 3, 50.0f);
    const float w = ReadFloatArg(Inst, 4, 320.0f);
    const float h = ReadFloatArg(Inst, 5, 240.0f);

    std::uint32_t flags = se::ui::kWinFlagNone;
    if (se::vm::GetNumParam(Inst) >= 7) {
        const int ft = se::vm::GetType(6, Inst);
        if (ft == se::vm::kVarString || ft == se::vm::kVarIString) {
            flags = se::ui::ParseWindowFlags(ReadStringArg(Inst, 6));
        } else if (ft == se::vm::kVarInteger) {
            flags = static_cast<std::uint32_t>(se::vm::GetInt(6, Inst));
        }
    }
    const bool visible = ReadIntArg(Inst, 7, 1) != 0;
    const bool interactive = ReadIntArg(Inst, 8, 1) != 0;

    const bool ok = se::ui::CreateUiWindow(id, title, x, y, w, h, flags, visible, interactive,
                                           static_cast<int>(Inst));
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_DestroyWindow() {
    if (se::vm::GetNumParam(Inst) < 1) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string id = ReadStringArg(Inst, 0);
    se::vm::AddInt(se::ui::DestroyUiWindow(id) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_SetVisible() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string id = ReadStringArg(Inst, 0);
    const bool vis = ReadIntArg(Inst, 1, 1) != 0;
    se::vm::AddInt(se::ui::SetWindowVisible(id, vis) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_SetTitle() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string id = ReadStringArg(Inst, 0);
    const std::string title = ReadStringArg(Inst, 1);
    se::vm::AddInt(se::ui::SetWindowTitle(id, title) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_SetRect() {
    if (se::vm::GetNumParam(Inst) < 5) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string id = ReadStringArg(Inst, 0);
    const float x = ReadFloatArg(Inst, 1, 50.0f);
    const float y = ReadFloatArg(Inst, 2, 50.0f);
    const float w = ReadFloatArg(Inst, 3, 320.0f);
    const float h = ReadFloatArg(Inst, 4, 240.0f);
    se::vm::AddInt(se::ui::SetWindowRect(id, x, y, w, h) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_ClearAll() {
    se::ui::ClearAll();
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_AddText() {
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    const std::string text = ReadStringArg(Inst, 2);
    float rgba[4]{1.0f, 1.0f, 1.0f, 1.0f};
    ReadVec3ArgSafe(Inst, 3u, rgba);
    rgba[3] = ReadFloatArg(Inst, 4u, 1.0f);
    const std::string parentTab = ReadStringArg(Inst, 5);
    se::vm::AddInt(se::ui::AddText(winId, elemId, text, rgba, parentTab) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_AddButton() {
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    const std::string label = ReadStringArg(Inst, 2);
    const float w = ReadFloatArg(Inst, 3, 0.0f);
    const float h = ReadFloatArg(Inst, 4, 0.0f);
    const std::string parentTab = ReadStringArg(Inst, 5);
    se::vm::AddInt(se::ui::AddButton(winId, elemId, label, w, h, parentTab) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_AddSlider() {
    if (se::vm::GetNumParam(Inst) < 6) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    const std::string label = ReadStringArg(Inst, 2);
    const float minVal = ReadFloatArg(Inst, 3, 0.0f);
    const float maxVal = ReadFloatArg(Inst, 4, 1.0f);
    const float val = ReadFloatArg(Inst, 5, minVal);
    const std::string parentTab = ReadStringArg(Inst, 6);
    se::vm::AddInt(se::ui::AddSlider(winId, elemId, label, minVal, maxVal, val, parentTab) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_AddCheckbox() {
    if (se::vm::GetNumParam(Inst) < 4) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    const std::string label = ReadStringArg(Inst, 2);
    const bool checked = ReadIntArg(Inst, 3, 0) != 0;
    const std::string parentTab = ReadStringArg(Inst, 4);
    se::vm::AddInt(se::ui::AddCheckbox(winId, elemId, label, checked, parentTab) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_AddCombo() {
    if (se::vm::GetNumParam(Inst) < 4) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    const std::string label = ReadStringArg(Inst, 2);
    const auto items = ReadStringListArg(Inst, 3);
    const int selIdx = ReadIntArg(Inst, 4, 0);
    const std::string parentTab = ReadStringArg(Inst, 5);
    se::vm::AddInt(se::ui::AddCombo(winId, elemId, label, items, selIdx, parentTab) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_AddProgressBar() {
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    const float frac = ReadFloatArg(Inst, 2, 0.0f);
    const std::string label = ReadStringArg(Inst, 3);
    float rgb[3]{0.20f, 0.78f, 0.35f};
    const float* pRgb = ReadVec3ArgSafe(Inst, 4u, rgb) ? rgb : nullptr;
    const std::string parentTab = ReadStringArg(Inst, 5);
    se::vm::AddInt(se::ui::AddProgressBar(winId, elemId, frac, label, pRgb, parentTab) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_AddImage() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(Inst) < 5) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    const std::string relPath = ReadStringArg(Inst, 2);
    const float w = ReadFloatArg(Inst, 3, 64.0f);
    const float h = ReadFloatArg(Inst, 4, 64.0f);
    const std::string parentTab = ReadStringArg(Inst, 5);

    static const std::vector<std::string> kImgExts = {".png", ".jpg", ".jpeg", ".bmp", ".dds", ".tga"};
    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, kImgExts, absPath, &reason)) {
        se::log::Warn("ui", "SE_UI_AddImage rejected '%s': %s", relPath.c_str(), reason.c_str());
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::ui::AddImage(winId, elemId, relPath, absPath, w, h, parentTab) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_AddSeparator() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    const std::string parentTab = ReadStringArg(Inst, 2);
    se::vm::AddInt(se::ui::AddSeparator(winId, elemId, parentTab) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_AddTabBar() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    se::vm::AddInt(se::ui::AddTabBar(winId, elemId) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_AddTab() {
    if (se::vm::GetNumParam(Inst) < 4) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string tabBarId = ReadStringArg(Inst, 1);
    const std::string tabId = ReadStringArg(Inst, 2);
    const std::string label = ReadStringArg(Inst, 3);
    const bool active = ReadIntArg(Inst, 4, 0) != 0;
    se::vm::AddInt(se::ui::AddTab(winId, tabBarId, tabId, label, active) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_AddRadialWheel() {
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    const auto items = ReadStringListArg(Inst, 2);
    const float radius = ReadFloatArg(Inst, 3, 120.0f);
    const int selectedIdx = ReadIntArg(Inst, 4, -1);
    const bool open = ReadIntArg(Inst, 5, 1) != 0;
    se::vm::AddInt(se::ui::AddRadialWheel(winId, elemId, items, radius, selectedIdx, open) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_SetWidgetText() {
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    const std::string text = ReadStringArg(Inst, 2);
    se::vm::AddInt(se::ui::SetWidgetText(winId, elemId, text) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_SetWidgetValue() {
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    const int t = se::vm::GetType(2, Inst);
    bool ok = false;
    if (t == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(2, Inst);
        ok = std::isfinite(v) && se::ui::SetWidgetFloatValue(winId, elemId, v);
    } else if (t == se::vm::kVarInteger) {
        ok = se::ui::SetWidgetIntValue(winId, elemId, se::vm::GetInt(2, Inst));
    } else if (t == se::vm::kVarString || t == se::vm::kVarIString) {
        ok = se::ui::SetWidgetText(winId, elemId, ReadStringArg(Inst, 2));
    }
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_GetWidgetValue() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddUndefined(Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    se::ui::WidgetValueResult res{};
    if (!se::ui::GetWidgetValue(winId, elemId, res) || !res.found) {
        se::vm::AddUndefined(Inst);
        return;
    }

    switch (res.value_kind) {
    case se::ui::ValueKind::Float:
        se::vm::AddFloat(res.float_val, Inst);
        break;
    case se::ui::ValueKind::Int:
        se::vm::AddInt(res.int_val, Inst);
        break;
    case se::ui::ValueKind::Bool:
        se::vm::AddInt(res.bool_val ? 1 : 0, Inst);
        break;
    case se::ui::ValueKind::String:
        se::vm::AddString(res.string_val.c_str(), Inst);
        break;
    default:
        se::vm::AddUndefined(Inst);
        break;
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_RemoveWidget() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const std::string winId = ReadStringArg(Inst, 0);
    const std::string elemId = ReadStringArg(Inst, 1);
    se::vm::AddInt(se::ui::RemoveWidget(winId, elemId) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_SetTheme() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n < 1) {
        se::ui::ResetTheme();
        se::vm::AddInt(1, Inst);
        return;
    }

    const int t0 = se::vm::GetType(0, Inst);
    if (t0 == se::vm::kVarString || t0 == se::vm::kVarIString) {
        const std::string mode = ReadStringArg(Inst, 0);
        if (_stricmp(mode.c_str(), "reset") == 0 || _stricmp(mode.c_str(), "default") == 0) {
            se::ui::ResetTheme();
            se::vm::AddInt(1, Inst);
            return;
        }
        se::vm::AddInt(0, Inst);
        return;
    }

    se::ui::Theme theme = se::ui::GetTheme();
    if (t0 == se::vm::kVarPointer) {
        const unsigned int objId = se::vm::GetObject(0, Inst);
        const unsigned int objType = (objId != 0u) ? se::vm::GetObjectType(Inst, objId) : 0u;
        if (objType != se::vm::kObjTypeArray && objType != se::vm::kObjTypeStruct) {
            se::vm::AddInt(0, Inst);
            return;
        }
        std::vector<se::vm::ChildVarEntry> children;
        if (!se::vm::ReadArrayOrStructChildren(Inst, objId, children)) {
            se::vm::AddInt(0, Inst);
            return;
        }
        auto readChildFloat = [](const se::vm::ChildVarEntry& c, float defVal) -> float {
            if (c.valueType == se::vm::kVarFloat) {
                return std::isfinite(c.u.floatValue) ? c.u.floatValue : defVal;
            }
            if (c.valueType == se::vm::kVarInteger) return static_cast<float>(c.u.intValue);
            return defVal;
        };
        for (const auto& c : children) {
            if (!c.isStringKey) continue;
            if (c.valueType == se::vm::kVarVector && c.u.vectorValue && IsFiniteVec3(c.u.vectorValue)) {
                if (c.stringKey == "accent") {
                    theme.accent[0] = c.u.vectorValue[0];
                    theme.accent[1] = c.u.vectorValue[1];
                    theme.accent[2] = c.u.vectorValue[2];
                } else if (c.stringKey == "bg") {
                    theme.bg[0] = c.u.vectorValue[0];
                    theme.bg[1] = c.u.vectorValue[1];
                    theme.bg[2] = c.u.vectorValue[2];
                } else if (c.stringKey == "border") {
                    theme.border[0] = c.u.vectorValue[0];
                    theme.border[1] = c.u.vectorValue[1];
                    theme.border[2] = c.u.vectorValue[2];
                } else if (c.stringKey == "text") {
                    theme.text[0] = c.u.vectorValue[0];
                    theme.text[1] = c.u.vectorValue[1];
                    theme.text[2] = c.u.vectorValue[2];
                }
            } else if (c.stringKey == "accent_alpha") {
                theme.accent[3] = readChildFloat(c, theme.accent[3]);
            } else if (c.stringKey == "bg_alpha") {
                theme.bg[3] = readChildFloat(c, theme.bg[3]);
            } else if (c.stringKey == "border_alpha") {
                theme.border[3] = readChildFloat(c, theme.border[3]);
            } else if (c.stringKey == "rounding") {
                theme.rounding = readChildFloat(c, theme.rounding);
            } else if (c.stringKey == "font_scale") {
                theme.font_scale = readChildFloat(c, theme.font_scale);
            }
        }
        se::ui::SetTheme(theme);
        se::vm::AddInt(1, Inst);
        return;
    }

    // Positional arguments: (accentVec, [bgVec], [borderVec], [textVec], [rounding], [fontScale])
    if (ReadVec3ArgSafe(Inst, 0u, theme.accent)) {
        theme.accent[3] = 1.0f;
    }
    ReadVec3ArgSafe(Inst, 1u, theme.bg);
    ReadVec3ArgSafe(Inst, 2u, theme.border);
    ReadVec3ArgSafe(Inst, 3u, theme.text);
    if (n >= 5) theme.rounding = ReadFloatArg(Inst, 4u, theme.rounding);
    if (n >= 6) theme.font_scale = ReadFloatArg(Inst, 5u, theme.font_scale);

    se::ui::SetTheme(theme);
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UI_OnEvent() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n == 1u && se::vm::GetType(0, Inst) == se::vm::kVarFunction) {
        const unsigned int fn = se::vm::GetFunc(0, Inst);
        se::vm::AddInt(se::ui::SetGlobalEventCallback(static_cast<int>(Inst), fn) ? 1 : 0, Inst);
        return;
    }
    if (n >= 2u && se::vm::GetType(1, Inst) == se::vm::kVarFunction) {
        const std::string winId = ReadStringArg(Inst, 0);
        const unsigned int fn = se::vm::GetFunc(1, Inst);
        se::vm::AddInt(se::ui::SetWindowEventCallback(winId, fn, static_cast<int>(Inst)) ? 1 : 0, Inst);
        return;
    }
    se::vm::AddInt(0, Inst);
}

// =========================================================================
// LmseUiApi Implementation
// =========================================================================

void* LMSE_CALL Api_GetImGuiContext() {
    return g_imguiCtx;
}

uint32_t LMSE_CALL Api_RegisterUiDrawCallback(LmseUiDrawCb cb, void* userData) {
    if (!cb) return 0u;
    const std::uint32_t pluginId = SE_ResolvePluginIdFromAddress(reinterpret_cast<const void*>(cb));
    return se::ui::RegisterPluginCallback(cb, userData, pluginId);
}

int LMSE_CALL Api_UnregisterUiDrawCallback(uint32_t handle) {
    return se::ui::UnregisterPluginCallback(handle) ? 1 : 0;
}

int LMSE_CALL Api_IsCapturingMouse() {
    return g_capturingMouse.load(std::memory_order_acquire) ? 1 : 0;
}

int LMSE_CALL Api_IsCapturingKeyboard() {
    return g_capturingKeyboard.load(std::memory_order_acquire) ? 1 : 0;
}

int LMSE_CALL Api_RequestCursor(int enabled) {
    const bool enable = (enabled != 0);
    g_pluginCursorRequested = enable;
    se::input::SetCursorMode(enable);
    if (enable) {
        kIN_ShowCursor(TRUE);
    } else {
        const std::uint32_t catchers = *reinterpret_cast<const std::uint32_t*>(kClientKeyCatchersAddr);
        if ((catchers & 0x50u) == 0u) {
            kIN_ShowCursor(FALSE);
        }
    }
    return 1;
}

const LmseUiApi g_uiApi = {
    sizeof(LmseUiApi),
    &Api_GetImGuiContext,
    &Api_RegisterUiDrawCallback,
    &Api_UnregisterUiDrawCallback,
    &Api_IsCapturingMouse,
    &Api_IsCapturingKeyboard,
    &Api_RequestCursor,
};

} // namespace

// =========================================================================
// Public Coordinator Entry Points
// =========================================================================

void SE_RegisterUiBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };

    regBoth("se_ui_createwindow",   (void*)&Builtin_SE_UI_CreateWindow<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_UI_CreateWindow<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_destroywindow",  (void*)&Builtin_SE_UI_DestroyWindow<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_UI_DestroyWindow<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_setvisible",     (void*)&Builtin_SE_UI_SetVisible<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_UI_SetVisible<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_settitle",       (void*)&Builtin_SE_UI_SetTitle<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_UI_SetTitle<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_setrect",        (void*)&Builtin_SE_UI_SetRect<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_UI_SetRect<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_clearall",       (void*)&Builtin_SE_UI_ClearAll<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_UI_ClearAll<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_addtext",        (void*)&Builtin_SE_UI_AddText<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_UI_AddText<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_addbutton",      (void*)&Builtin_SE_UI_AddButton<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_UI_AddButton<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_addslider",      (void*)&Builtin_SE_UI_AddSlider<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_UI_AddSlider<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_addcheckbox",    (void*)&Builtin_SE_UI_AddCheckbox<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_UI_AddCheckbox<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_addcombo",       (void*)&Builtin_SE_UI_AddCombo<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_UI_AddCombo<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_addprogressbar", (void*)&Builtin_SE_UI_AddProgressBar<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_UI_AddProgressBar<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_addimage",       (void*)&Builtin_SE_UI_AddImage<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_UI_AddImage<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_addseparator",   (void*)&Builtin_SE_UI_AddSeparator<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_UI_AddSeparator<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_addtabbar",      (void*)&Builtin_SE_UI_AddTabBar<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_UI_AddTabBar<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_addtab",         (void*)&Builtin_SE_UI_AddTab<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_UI_AddTab<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_addradialwheel", (void*)&Builtin_SE_UI_AddRadialWheel<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_UI_AddRadialWheel<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_setwidgettext",  (void*)&Builtin_SE_UI_SetWidgetText<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_UI_SetWidgetText<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_setwidgetvalue", (void*)&Builtin_SE_UI_SetWidgetValue<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_UI_SetWidgetValue<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_getwidgetvalue", (void*)&Builtin_SE_UI_GetWidgetValue<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_UI_GetWidgetValue<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_removewidget",   (void*)&Builtin_SE_UI_RemoveWidget<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_UI_RemoveWidget<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_settheme",       (void*)&Builtin_SE_UI_SetTheme<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_UI_SetTheme<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_ui_onevent",        (void*)&Builtin_SE_UI_OnEvent<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_UI_OnEvent<SCRIPTINSTANCE_CLIENT>);

    se::script_reg::RegisterFeature("imgui_ui");
    se::script_reg::RegisterFeature("devoverlay_imgui");
    se::log::Info("ui", "registered 23 SE_UI_* GSC/CSC builtins");
}

void SE_InstallUiHooks() {
    if (g_uiHooksInstalled) return;
    g_uiHooksInstalled = true;
    // ImGui context + WndProc subclass are lazy-initialized on the first frame with active UI,
    // guaranteeing zero overhead when legacy mods or inactive games run.
    se::log::Info("ui", "UI subsystem armed (lazy ImGui init enabled)");
}

void SE_UninstallUiHooks() {
    UnhookWndProcIfNeeded();
    {
        std::lock_guard<std::recursive_mutex> lock(g_imguiMutex);
        g_imguiReady.store(false, std::memory_order_release);
        ReleaseCachedUiTextures();
        if (g_uiStateBlock) {
            g_uiStateBlock->Release();
            g_uiStateBlock = nullptr;
        }
        if (g_imguiInitialized) {
            if (g_imguiCtx) {
                ImGui::SetCurrentContext(g_imguiCtx);
            }
            ImGui_ImplDX9_Shutdown();
            ImGui_ImplWin32_Shutdown();
            if (g_imguiCtx) {
                ImGui::DestroyContext(g_imguiCtx);
                g_imguiCtx = nullptr;
            }
            g_imguiInitialized = false;
        }
        g_boundDevice = nullptr;
        g_hwnd = nullptr;
    }
    g_capturingMouse.store(false, std::memory_order_release);
    g_capturingKeyboard.store(false, std::memory_order_release);
    se::ui::ClearAll();
    se::ui::ClearPluginCallbacks();
    g_uiHooksInstalled = false;
}

void SE_ShutdownUi(scriptInstance_t inst) {
    se::ui::ClearInstance(static_cast<int>(inst));
    if (inst == SCRIPTINSTANCE_SERVER) {
        g_pendingTexturePurge.store(true, std::memory_order_release);
        if (g_pluginCursorRequested) {
            g_pluginCursorRequested = false;
            se::input::SetCursorMode(false);
        }
        g_capturingMouse.store(false, std::memory_order_release);
        g_capturingKeyboard.store(false, std::memory_order_release);
    }
}

void SE_UiTickEvents() {
    auto events = se::ui::DrainEvents();
    if (events.empty()) return;

    for (const auto& ev : events) {
        if (ev.callback_handle == 0u) continue;
        const auto inst = static_cast<scriptInstance_t>(ev.callback_inst);
        if (!se::vm::IsVmActive(inst)) continue;

        std::vector<se::vm::SavedValue> args;
        args.reserve(4u);
        args.push_back(se::vm::MakeStringValue(ev.win_id.c_str()));
        args.push_back(se::vm::MakeStringValue(ev.elem_id.c_str()));
        args.push_back(se::vm::MakeStringValue(ev.event_type.c_str()));

        switch (ev.value_kind) {
        case se::ui::ValueKind::Float:
            args.push_back(se::vm::MakeFloatValue(ev.float_value));
            break;
        case se::ui::ValueKind::Int:
        case se::ui::ValueKind::Bool:
            args.push_back(se::vm::MakeIntValue(ev.int_value));
            break;
        case se::ui::ValueKind::String:
            args.push_back(se::vm::MakeStringValue(ev.string_value.c_str()));
            break;
        default:
            args.push_back(se::vm::MakeUndefinedValue());
            break;
        }

        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(inst, ev.callback_handle, args, ret);
        se::vm::ReleaseSavedValue(ret, inst);
        se::vm::ReleaseSavedValues(args, inst);
        se::ui::RecordEventDispatched();
    }
}

bool SE_UiHasPendingCleanup() noexcept {
    return g_pendingTexturePurge.load(std::memory_order_acquire);
}

void SE_UiRemovePluginCallbacks(std::uint32_t pluginId) {
    se::ui::RemovePluginCallbacksForPlugin(pluginId);
}

bool SE_UiHandleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT* outResult) {
    // L5-12: Always release cursor/capture cleanly on Alt-Tab / focus loss so input is never trapped.
    if (msg == WM_KILLFOCUS || (msg == WM_ACTIVATEAPP && wParam == FALSE)) {
        g_capturingMouse.store(false, std::memory_order_release);
        g_capturingKeyboard.store(false, std::memory_order_release);
        if (g_pluginCursorRequested || se::input::GetCursorMode()) {
            g_pluginCursorRequested = false;
            se::input::SetCursorMode(false);
        }
        if (GetCapture() == hwnd) {
            ReleaseCapture();
        }
        if (g_imguiReady.load(std::memory_order_acquire)) {
            std::lock_guard<std::recursive_mutex> lock(g_imguiMutex);
            if (g_imguiInitialized && g_imguiCtx) {
                ImGui::SetCurrentContext(g_imguiCtx);
                ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
            }
        }
        return false;
    }

    if (!g_imguiReady.load(std::memory_order_acquire)) return false;

    const bool devOn = IsDevOverlayEnabled();
    const bool interactiveUi = devOn || se::ui::HasAnyInteractiveUi();
    if (!interactiveUi) {
        g_capturingMouse.store(false, std::memory_order_release);
        g_capturingKeyboard.store(false, std::memory_order_release);
        return false;
    }

    // Never trap ESC so pause/menu navigation always works.
    if ((msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) &&
        wParam == VK_ESCAPE) {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(g_imguiMutex);
    if (!g_imguiInitialized || !g_imguiCtx) return false;

    ImGui::SetCurrentContext(g_imguiCtx);
    ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);

    const ImGuiIO& io = ImGui::GetIO();
    g_capturingMouse.store(io.WantCaptureMouse, std::memory_order_release);
    g_capturingKeyboard.store(io.WantCaptureKeyboard, std::memory_order_release);

    const bool isMouseMsg =
        msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK ||
        msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_RBUTTONDBLCLK ||
        msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP || msg == WM_MBUTTONDBLCLK ||
        msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL;

    // L5-12: Do not let se_devoverlay steal mouse clicks when the stock Pause Menu
    // (keyCatchers & 0x10) is open unless the user is explicitly interacting.
    const bool pauseMenuOpen =
        ((*reinterpret_cast<const std::uint32_t*>(kClientKeyCatchersAddr) & 0x10u) != 0u);
    const bool explicitInteraction = se::input::GetCursorMode() || ImGui::IsAnyItemActive() || io.WantTextInput;
    if (isMouseMsg && io.WantCaptureMouse &&
        (se::input::GetCursorMode() || (devOn && (!pauseMenuOpen || explicitInteraction)))) {
        if (outResult) *outResult = 0;
        return true;
    }

    const bool isKeyMsg =
        msg == WM_CHAR || msg == WM_KEYDOWN || msg == WM_KEYUP ||
        msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP;

    if (isKeyMsg && io.WantTextInput) {
        if (outResult) *outResult = 0;
        return true;
    }

    return false;
}

void SE_UiRenderFrame(IDirect3DDevice9* device) {
    if (!device) return;

    if (g_pendingTexturePurge.exchange(false, std::memory_order_acq_rel)) {
        std::lock_guard<std::recursive_mutex> lock(g_imguiMutex);
        ReleaseCachedUiTextures();
    }

    // Zero-overhead fast-path: skip ImGui::NewFrame/Render completely when inactive
    const bool devOverlayOn = IsDevOverlayEnabled();
    const bool hasActiveUi = se::ui::HasAnyActiveUi();
    if (!devOverlayOn && !hasActiveUi) {
        g_capturingMouse.store(false, std::memory_order_release);
        g_capturingKeyboard.store(false, std::memory_order_release);
        return;
    }

    std::lock_guard<std::recursive_mutex> lock(g_imguiMutex);
    if (!EnsureImGuiInitialized(device)) {
        return;
    }

    const auto nowTp = std::chrono::steady_clock::now();
    const float dtSec = std::chrono::duration<float>(nowTp - g_uiLastFrameTime).count();
    g_uiLastFrameTime = nowTp;
    if (dtSec > 0.0001f && dtSec < 1.0f) {
        g_uiSmoothedFps = g_uiSmoothedFps * 0.9f + (1.0f / dtSec) * 0.1f;
        g_fpsHistory[g_fpsHistoryCursor] = g_uiSmoothedFps;
        g_fpsHistoryCursor = (g_fpsHistoryCursor + 1u) % g_fpsHistory.size();
    }
    const float timeSec = std::chrono::duration<float>(nowTp - g_uiStartTime).count();

    D3DVIEWPORT9 vp{};
    if (FAILED(device->GetViewport(&vp)) || vp.Width == 0u || vp.Height == 0u) {
        return;
    }
    const float vpW = static_cast<float>(vp.Width);
    const float vpH = static_cast<float>(vp.Height);

    if (!g_uiStateBlock) {
        device->CreateStateBlock(D3DSBT_ALL, &g_uiStateBlock);
    }
    if (g_uiStateBlock) {
        g_uiStateBlock->Capture();
    }

    ImGui::SetCurrentContext(g_imguiCtx);
    const se::ui::Theme theme = se::ui::GetTheme();
    ApplyThemeForFrame(theme);

    ImGui_ImplDX9_NewFrame();
    ImGui_ImplWin32_NewFrame();
    SE_GamepadFeedImGui(&ImGui::GetIO());
    ImGui::NewFrame();

    if (hasActiveUi) {
        RenderDeclarativeWindows(device, vpW, vpH, theme);
    }

    if (devOverlayOn) {
        RenderDevOverlayInspector(nowTp);
    }

    const auto pluginCbs = se::ui::SnapshotPluginCallbacks();
    if (!pluginCbs.empty()) {
        LmseRenderDrawInfo info{};
        info.structSize = sizeof(LmseRenderDrawInfo);
        info.d3d9Device = device;
        info.viewportWidth = vp.Width;
        info.viewportHeight = vp.Height;
        info.timeSec = timeSec;
        info.dtSec = dtSec;
        info.connState = *reinterpret_cast<const int*>(kClientConnStateAddr);
        dvar_s* clPaused = Dvar_FindVar("cl_paused");
        info.isPaused = (clPaused && clPaused->current.integer != 0) ? 1 : 0;
        info.keyCatchers = static_cast<int32_t>(*reinterpret_cast<const std::uint32_t*>(kClientKeyCatchersAddr));

        for (const auto& entry : pluginCbs) {
            if (!entry.fn) continue;
            DWORD excCode = 0u;
            const void* excAddr = nullptr;
            if (!SehInvokePluginUiCb(entry.fn, g_imguiCtx, &info, entry.user_data, &excCode, &excAddr)) {
                se::log::Error("ui", "plugin UI draw callback handle=%u pluginId=%u faulted exc=0x%08lX addr=0x%p",
                               entry.handle, entry.pluginId,
                               static_cast<unsigned long>(excCode), excAddr);
                se::ui::UnregisterPluginCallback(entry.handle);
                SE_MarkPluginFaultedWithAddress(entry.pluginId, "OnImGuiDraw",
                                                static_cast<unsigned long>(excCode), excAddr);
            }
        }
    }

    const ImGuiIO& io = ImGui::GetIO();
    g_capturingMouse.store(io.WantCaptureMouse, std::memory_order_release);
    g_capturingKeyboard.store(io.WantCaptureKeyboard, std::memory_order_release);

    ImGui::EndFrame();
    ImGui::Render();

    const bool beganScene = SUCCEEDED(device->BeginScene());
    ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
    if (beganScene) {
        device->EndScene();
    }

    se::ui::RecordUiRenderPass();

    if (g_uiStateBlock) {
        g_uiStateBlock->Apply();
    }
}

void SE_UiOnDeviceLost() {
    std::lock_guard<std::recursive_mutex> lock(g_imguiMutex);
    ReleaseCachedUiTextures();
    if (g_uiStateBlock) {
        g_uiStateBlock->Release();
        g_uiStateBlock = nullptr;
    }
    if (g_imguiInitialized && g_imguiCtx) {
        ImGui::SetCurrentContext(g_imguiCtx);
        ImGui_ImplDX9_InvalidateDeviceObjects();
    }
}

void SE_UiOnDeviceReset() {
    // L5-01: Do NOT eagerly call ImGui_ImplDX9_CreateDeviceObjects() here because the D3D9 device
    // pointer may have changed (or been recreated). ImGui_ImplDX9_NewFrame() lazily recreates the
    // font texture after EnsureImGuiInitialized(device) confirms g_boundDevice == device.
}

const LmseUiApi* SE_GetUiApi() {
    return &g_uiApi;
}
