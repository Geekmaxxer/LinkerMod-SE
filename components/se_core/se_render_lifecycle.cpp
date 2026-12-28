#include "se_render_lifecycle.hpp"
#include "se_core.hpp"
#include "se_log.hpp"

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include "../shared/minidx9/Include/d3d9.h"

#include <array>
#include <atomic>
#include <mutex>
#include <new>
#include <vector>

namespace se::render {
namespace {

constexpr unsigned int kDeviceResetSlot = 16;
constexpr unsigned int kDevicePresentSlot = 17;
constexpr unsigned int kDevicePresentExSlot = 121;
constexpr unsigned int kDeviceResetExSlot = 132;

using DeviceResetFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using DevicePresentFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using DevicePresentExFn = HRESULT(WINAPI*)(IDirect3DDevice9Ex*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD);
using DeviceResetExFn = HRESULT(WINAPI*)(IDirect3DDevice9Ex*, D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*);

struct DeviceHook {
    void** table = nullptr;
    DeviceResetFn reset = nullptr;
    DevicePresentFn present = nullptr;
    DevicePresentExFn present_ex = nullptr;
    DeviceResetExFn reset_ex = nullptr;
};

std::mutex g_cb_mutex;
std::vector<PresentCallback> g_pre_present;
std::vector<PresentCallback> g_post_present;
std::vector<DeviceEventCallback> g_device_lost;
std::vector<DeviceEventCallback> g_device_reset;
std::atomic<BorderlessEnforceCallback> g_borderless_cb{nullptr};
std::atomic<IDirect3DDevice9*> g_current_device{nullptr};
std::atomic<bool> g_device_lost_active{false};
std::array<DeviceHook, 4> g_device_hooks{};

bool PatchVtableSlot(void** table, unsigned int slot, void* replacement, void** out_original) {
    if (!table || !replacement) return false;
    DWORD old_protect = 0;
    if (!VirtualProtect(&table[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &old_protect)) {
        return false;
    }
    if (out_original) *out_original = table[slot];
    table[slot] = replacement;
    DWORD ignored = 0;
    VirtualProtect(&table[slot], sizeof(void*), old_protect, &ignored);
    return true;
}

DeviceHook* FindDeviceHook(void* device) {
    if (!device) return nullptr;
    void** table = *reinterpret_cast<void***>(device);
    for (auto& hook : g_device_hooks) {
        if (hook.table == table) return &hook;
    }
    return nullptr;
}

void DispatchPrePresent(IDirect3DDevice9* device) {
    g_current_device.store(device, std::memory_order_release);
    if (se::GetConfig().enable_borderless_snap) {
        if (auto cb = g_borderless_cb.load(std::memory_order_acquire)) {
            cb();
        }
    }
    std::vector<PresentCallback> copy;
    {
        std::lock_guard<std::mutex> lock(g_cb_mutex);
        copy = g_pre_present;
    }
    for (auto cb : copy) {
        if (cb) cb(device);
    }
}

void DispatchPostPresent(IDirect3DDevice9* device) {
    std::vector<PresentCallback> copy;
    {
        std::lock_guard<std::mutex> lock(g_cb_mutex);
        copy = g_post_present;
    }
    for (auto cb : copy) {
        if (cb) cb(device);
    }
}

void DispatchDeviceLost(IDirect3DDevice9* device) {
    std::vector<DeviceEventCallback> copy;
    {
        std::lock_guard<std::mutex> lock(g_cb_mutex);
        copy = g_device_lost;
    }
    for (auto cb : copy) {
        if (cb) cb(device);
    }
}

void DispatchDeviceReset(IDirect3DDevice9* device) {
    std::vector<DeviceEventCallback> copy;
    {
        std::lock_guard<std::mutex> lock(g_cb_mutex);
        copy = g_device_reset;
    }
    for (auto cb : copy) {
        if (cb) cb(device);
    }
}

class ManagedSwapChain final : public IDirect3DSwapChain9Ex {
public:
    explicit ManagedSwapChain(IDirect3DSwapChain9* inner) : inner_(inner) {
        if (inner_) {
            inner_->QueryInterface(__uuidof(IDirect3DSwapChain9Ex), reinterpret_cast<void**>(&extended_));
        }
    }

    ~ManagedSwapChain() {
        if (extended_) {
            extended_->Release();
            extended_ = nullptr;
        }
        if (inner_) {
            inner_->Release();
            inner_ = nullptr;
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv_obj) override {
        if (!ppv_obj) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IDirect3DSwapChain9)) {
            *ppv_obj = static_cast<IDirect3DSwapChain9*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IDirect3DSwapChain9Ex) && extended_) {
            *ppv_obj = static_cast<IDirect3DSwapChain9Ex*>(this);
            AddRef();
            return S_OK;
        }
        *ppv_obj = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(refs_.fetch_add(1, std::memory_order_acq_rel) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const long left = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (left == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(left);
    }

    HRESULT STDMETHODCALLTYPE Present(const RECT* src, const RECT* dst, HWND hwnd,
                                      const RGNDATA* dirty, DWORD flags) override {
        IDirect3DDevice9* device = nullptr;
        if (inner_ && SUCCEEDED(inner_->GetDevice(&device)) && device) {
            DispatchPrePresent(device);
        }
        const HRESULT hr = inner_ ? inner_->Present(src, dst, hwnd, dirty, flags) : D3DERR_INVALIDCALL;
        if (device) {
            DispatchPostPresent(device);
            device->Release();
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE GetFrontBufferData(IDirect3DSurface9* out) override {
        return inner_->GetFrontBufferData(out);
    }
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT index, D3DBACKBUFFER_TYPE type, IDirect3DSurface9** out) override {
        return inner_->GetBackBuffer(index, type, out);
    }
    HRESULT STDMETHODCALLTYPE GetRasterStatus(D3DRASTER_STATUS* out) override {
        return inner_->GetRasterStatus(out);
    }
    HRESULT STDMETHODCALLTYPE GetDisplayMode(D3DDISPLAYMODE* out) override {
        return inner_->GetDisplayMode(out);
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override {
        return inner_->GetDevice(out);
    }
    HRESULT STDMETHODCALLTYPE GetPresentParameters(D3DPRESENT_PARAMETERS* out) override {
        return inner_->GetPresentParameters(out);
    }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* out) override {
        return extended_ ? extended_->GetLastPresentCount(out) : D3DERR_INVALIDCALL;
    }
    HRESULT STDMETHODCALLTYPE GetPresentStats(D3DPRESENTSTATS* out) override {
        return extended_ ? extended_->GetPresentStats(out) : D3DERR_INVALIDCALL;
    }
    HRESULT STDMETHODCALLTYPE GetDisplayModeEx(D3DDISPLAYMODEEX* out, D3DDISPLAYROTATION* rotation) override {
        return extended_ ? extended_->GetDisplayModeEx(out, rotation) : D3DERR_INVALIDCALL;
    }

private:
    std::atomic<long> refs_{1};
    IDirect3DSwapChain9* inner_ = nullptr;
    IDirect3DSwapChain9Ex* extended_ = nullptr;
};

HRESULT WINAPI HookedPresent(IDirect3DDevice9* device, const RECT* src, const RECT* dst,
                             HWND hwnd, const RGNDATA* dirty) {
    auto* hook = FindDeviceHook(device);
    if (!hook || !hook->present) return D3DERR_INVALIDCALL;
    DispatchPrePresent(device);
    const HRESULT hr = hook->present(device, src, dst, hwnd, dirty);
    DispatchPostPresent(device);
    return hr;
}

HRESULT WINAPI HookedPresentEx(IDirect3DDevice9Ex* device, const RECT* src, const RECT* dst,
                               HWND hwnd, const RGNDATA* dirty, DWORD flags) {
    auto* hook = FindDeviceHook(device);
    if (!hook || !hook->present_ex) return D3DERR_INVALIDCALL;
    DispatchPrePresent(device);
    const HRESULT hr = hook->present_ex(device, src, dst, hwnd, dirty, flags);
    DispatchPostPresent(device);
    return hr;
}

HRESULT WINAPI HookedReset(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* params) {
    auto* hook = FindDeviceHook(device);
    if (!hook || !hook->reset) return D3DERR_INVALIDCALL;
    log::Info("render", "D3D9 Reset intercepted (DeviceLost -> DeviceReset)");
    NotifyDeviceLost(device);
    const HRESULT hr = hook->reset(device, params);
    if (SUCCEEDED(hr)) {
        NotifyDeviceReset(device);
        log::Info("render", "D3D9 Reset completed OK");
    } else {
        log::Warn("render", "D3D9 Reset failed hr=0x%08X", static_cast<unsigned int>(hr));
    }
    return hr;
}

HRESULT WINAPI HookedResetEx(IDirect3DDevice9Ex* device, D3DPRESENT_PARAMETERS* params, D3DDISPLAYMODEEX* mode) {
    auto* hook = FindDeviceHook(device);
    if (!hook || !hook->reset_ex) return D3DERR_INVALIDCALL;
    log::Info("render", "D3D9Ex ResetEx intercepted (DeviceLost -> DeviceReset)");
    NotifyDeviceLost(device);
    const HRESULT hr = hook->reset_ex(device, params, mode);
    if (SUCCEEDED(hr)) {
        NotifyDeviceReset(device);
        log::Info("render", "D3D9Ex ResetEx completed OK");
    } else {
        log::Warn("render", "D3D9Ex ResetEx failed hr=0x%08X", static_cast<unsigned int>(hr));
    }
    return hr;
}

} // namespace

void SetBorderlessEnforceCallback(BorderlessEnforceCallback fn) {
    g_borderless_cb.store(fn, std::memory_order_release);
}

void AddPrePresentCallback(PresentCallback fn) {
    if (!fn) return;
    std::lock_guard<std::mutex> lock(g_cb_mutex);
    g_pre_present.push_back(fn);
}

void AddPostPresentCallback(PresentCallback fn) {
    if (!fn) return;
    std::lock_guard<std::mutex> lock(g_cb_mutex);
    g_post_present.push_back(fn);
}

void AddDeviceLostCallback(DeviceEventCallback fn) {
    if (!fn) return;
    std::lock_guard<std::mutex> lock(g_cb_mutex);
    g_device_lost.push_back(fn);
}

void AddDeviceResetCallback(DeviceEventCallback fn) {
    if (!fn) return;
    std::lock_guard<std::mutex> lock(g_cb_mutex);
    g_device_reset.push_back(fn);
}

void OnDeviceCreated(IDirect3DDevice9* device) {
    if (!device) return;
    IDirect3DDevice9* prev = g_current_device.exchange(device, std::memory_order_acq_rel);
    // Always treat subsequent device creation as a recreation even if the heap allocator
    // reused the same IDirect3DDevice9* address (L5-01).
    const bool recreated = (prev != nullptr);

    void** table = *reinterpret_cast<void***>(device);
    if (!table) return;
    bool alreadyHooked = false;
    for (const auto& hook : g_device_hooks) {
        if (hook.table == table) {
            alreadyHooked = true;
            break;
        }
    }
    if (recreated) {
        log::Info("render", "D3D9 device recreated prev=%p next=%p same_ptr=%d",
                  prev, device, prev == device ? 1 : 0);
        NotifyDeviceLost(prev);
        NotifyDeviceReset(device);
    }
    if (alreadyHooked) return;

    DeviceHook* slot = nullptr;
    for (auto& hook : g_device_hooks) {
        if (!hook.table) {
            slot = &hook;
            break;
        }
    }
    if (!slot) {
        log::Error("render", "D3D9 device hook table full");
        return;
    }

    void* orig_reset = nullptr;
    void* orig_present = nullptr;
    if (!PatchVtableSlot(table, kDeviceResetSlot, reinterpret_cast<void*>(&HookedReset), &orig_reset)) {
        log::Error("render", "failed to hook IDirect3DDevice9::Reset");
        return;
    }
    if (!PatchVtableSlot(table, kDevicePresentSlot, reinterpret_cast<void*>(&HookedPresent), &orig_present)) {
        PatchVtableSlot(table, kDeviceResetSlot, orig_reset, nullptr);
        log::Error("render", "failed to hook IDirect3DDevice9::Present");
        return;
    }

    slot->table = table;
    slot->reset = reinterpret_cast<DeviceResetFn>(orig_reset);
    slot->present = reinterpret_cast<DevicePresentFn>(orig_present);

    IDirect3DDevice9Ex* extended = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDirect3DDevice9Ex), reinterpret_cast<void**>(&extended))) && extended) {
        if (*reinterpret_cast<void***>(extended) == table) {
            void* orig_ex = nullptr;
            if (PatchVtableSlot(table, kDevicePresentExSlot, reinterpret_cast<void*>(&HookedPresentEx), &orig_ex)) {
                slot->present_ex = reinterpret_cast<DevicePresentExFn>(orig_ex);
            }
            if (PatchVtableSlot(table, kDeviceResetExSlot, reinterpret_cast<void*>(&HookedResetEx), &orig_ex)) {
                slot->reset_ex = reinterpret_cast<DeviceResetExFn>(orig_ex);
            }
        }
        extended->Release();
    }

    log::Info("render", "D3D9 device lifecycle hooks attached table=%p Reset=%p Present=%p Ex=%d",
              table, orig_reset, orig_present, slot->present_ex != nullptr ? 1 : 0);
}

void WrapSwapChain(IDirect3DSwapChain9** pp_swap_chain) {
    if (!pp_swap_chain || !*pp_swap_chain) return;
    // Takes ownership of caller's COM reference and avoids upstream QueryInterface leak
    auto* wrapped = new (std::nothrow) ManagedSwapChain(*pp_swap_chain);
    if (!wrapped) return;
    *pp_swap_chain = wrapped;
    log::Debug("render", "wrapped swapchain cleanly");
}

void NotifyDeviceLost(IDirect3DDevice9* device) {
    if (g_device_lost_active.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    IDirect3DDevice9* target = device ? device : g_current_device.load(std::memory_order_acquire);
    log::Info("render", "D3D9 DeviceLost notification device=%p", target);
    DispatchDeviceLost(target);
}

void NotifyDeviceReset(IDirect3DDevice9* device) {
    if (!g_device_lost_active.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (device) {
        g_current_device.store(device, std::memory_order_release);
    }
    IDirect3DDevice9* target = device ? device : g_current_device.load(std::memory_order_acquire);
    log::Info("render", "D3D9 DeviceReset notification device=%p", target);
    DispatchDeviceReset(target);
}

IDirect3DDevice9* CurrentDevice() {
    return g_current_device.load(std::memory_order_acquire);
}

} // namespace se::render

#else
namespace se::render {
void SetBorderlessEnforceCallback(BorderlessEnforceCallback) {}
void AddPrePresentCallback(PresentCallback) {}
void AddPostPresentCallback(PresentCallback) {}
void AddDeviceLostCallback(DeviceEventCallback) {}
void AddDeviceResetCallback(DeviceEventCallback) {}
void OnDeviceCreated(IDirect3DDevice9*) {}
void WrapSwapChain(IDirect3DSwapChain9**) {}
void NotifyDeviceLost(IDirect3DDevice9*) {}
void NotifyDeviceReset(IDirect3DDevice9*) {}
IDirect3DDevice9* CurrentDevice() { return nullptr; }
} // namespace se::render
#endif
