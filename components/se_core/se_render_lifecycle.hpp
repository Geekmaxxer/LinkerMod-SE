#pragma once

#include <cstdint>

struct IDirect3DDevice9;
struct IDirect3DSwapChain9;

namespace se::render {

using PresentCallback = void(*)(IDirect3DDevice9* device);
using DeviceEventCallback = void(*)(IDirect3DDevice9* device);
using BorderlessEnforceCallback = void(*)();

void SetBorderlessEnforceCallback(BorderlessEnforceCallback fn);
void AddPrePresentCallback(PresentCallback fn);
void AddPostPresentCallback(PresentCallback fn);
void AddDeviceLostCallback(DeviceEventCallback fn);
void AddDeviceResetCallback(DeviceEventCallback fn);

void OnDeviceCreated(IDirect3DDevice9* device);
void WrapSwapChain(IDirect3DSwapChain9** pp_swap_chain);
void NotifyDeviceLost(IDirect3DDevice9* device);
void NotifyDeviceReset(IDirect3DDevice9* device);

IDirect3DDevice9* CurrentDevice();

} // namespace se::render
