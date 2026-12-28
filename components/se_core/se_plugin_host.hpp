#pragma once

#include "../../sdk/include/lmse/lmse_api.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace se::plugins {

struct PluginCandidate {
    std::filesystem::path path;
    std::string scope; // "global" or "mod"
};

struct PluginRecord {
    std::uint32_t id = 0u;
    std::string name;
    std::string author;
    std::string version;
    std::string description;
    std::string path;
    std::string sha256;
    std::string scope;
    std::uint32_t apiVersion = 0u;
    std::uint32_t flags = 0u;
    bool faulted = false;
    void* moduleHandle = nullptr;
    LmsePluginUnloadFn unloadFn = nullptr;
};

enum class CallbackKind : std::uint8_t {
    MapLoad = 0,
    MapShutdown = 1,
    PreMapRestart = 2,
    FrameTick = 3,
    PmovePre = 4,
    PmovePost = 5,
    CalcView = 6,
    CalcViewmodel = 7,
    BulletFire = 8,
    NetMessage = 9,
    D3D9Draw = 10,
    D3D9DeviceReset = 11,
    Count = 12
};

struct CallbackEntry {
    std::uint32_t handle = 0u;
    std::uint32_t pluginId = 0u;
    CallbackKind kind = CallbackKind::MapLoad;
    void* fn = nullptr;
    void* fn2 = nullptr; // Used for D3D9DeviceReset (onReset)
    void* userData = nullptr;
};

// Pure discovery & validation helpers (host-testable, zero Win32 deps)
bool IsSafePluginRelativePath(std::string_view relPath);
std::vector<PluginCandidate> DiscoverPluginPaths(
    const std::filesystem::path& gameRoot,
    const std::filesystem::path& activeModDir,
    const std::vector<std::string>& manifestPlugins);

bool IsSupportedApiVersion(std::uint32_t apiVersion);
bool ValidatePluginInfo(const LmsePluginInfo& info, std::string& outError);

// Thread-safe global plugin & native callback registry
void ResetHostState();

std::uint32_t RegisterLoadedPlugin(PluginRecord rec, std::string* outError = nullptr);
bool MarkPluginFaulted(std::uint32_t pluginId);
bool IsPluginFaulted(std::uint32_t pluginId);
std::string GetPluginNameById(std::uint32_t pluginId);
std::uint32_t FindPluginIdByModuleHandle(const void* moduleHandle);
std::uint32_t GetPluginApiVersionById(std::uint32_t pluginId);
std::uint32_t GetPluginApiVersion(std::string_view name);
bool HasPlugin(std::string_view name);
std::vector<PluginRecord> ListPlugins();
std::size_t GetPluginCount();

void SetCurrentLoadingPluginId(std::uint32_t pluginId);
std::uint32_t GetCurrentLoadingPluginId();

std::uint32_t AddCallback(CallbackKind kind, void* fn, void* userData,
                          void* fn2 = nullptr, std::uint32_t pluginIdOverride = 0u);
bool RemoveCallback(std::uint32_t handle);
void RemoveCallbacksForPlugin(std::uint32_t pluginId);
void ClearAllCallbacks();

bool HasCallbacks(CallbackKind kind);
std::vector<CallbackEntry> SnapshotCallbacks(CallbackKind kind);

} // namespace se::plugins
