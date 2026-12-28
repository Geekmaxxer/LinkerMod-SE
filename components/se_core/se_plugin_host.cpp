#include "se_plugin_host.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <mutex>
#include <unordered_set>

namespace se::plugins {
namespace {

std::string ToLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool EndsWithDll(const std::filesystem::path& p) {
    return ToLowerAscii(p.extension().string()) == ".dll";
}

std::string CanonicalKey(const std::filesystem::path& p) {
    std::error_code ec;
    auto norm = std::filesystem::weakly_canonical(p, ec);
    return ToLowerAscii((ec ? p.lexically_normal() : norm).string());
}

std::mutex g_pluginMutex;
std::vector<PluginRecord> g_plugins;
std::vector<CallbackEntry> g_callbacks;
std::uint32_t g_nextPluginId = 1u;
std::uint32_t g_nextCbHandle = 1u;
thread_local std::uint32_t t_loadingPluginId = 0u;

std::array<std::atomic<std::uint32_t>, static_cast<std::size_t>(CallbackKind::Count)> g_cbCounts{};

void RecountCallbacksLocked() {
    std::array<std::uint32_t, static_cast<std::size_t>(CallbackKind::Count)> counts{};
    for (const auto& cb : g_callbacks) {
        const auto idx = static_cast<std::size_t>(cb.kind);
        if (idx < counts.size()) {
            ++counts[idx];
        }
    }
    for (std::size_t i = 0; i < counts.size(); ++i) {
        g_cbCounts[i].store(counts[i], std::memory_order_release);
    }
}

} // namespace

bool IsSafePluginRelativePath(std::string_view relPath) {
    if (relPath.empty() || relPath.size() > 260u) return false;
    if (relPath.front() == '/' || relPath.front() == '\\') return false;
    if (relPath.find(':') != std::string_view::npos) return false;
    if (relPath.find('\0') != std::string_view::npos) return false;

    std::size_t start = 0u;
    while (start < relPath.size()) {
        std::size_t sep = relPath.find_first_of("/\\", start);
        if (sep == std::string_view::npos) sep = relPath.size();
        const auto seg = relPath.substr(start, sep - start);
        if (seg.empty() || seg == "." || seg == "..") return false;
        start = sep + 1u;
    }

    const std::filesystem::path p(relPath);
    return EndsWithDll(p);
}

std::vector<PluginCandidate> DiscoverPluginPaths(
    const std::filesystem::path& gameRoot,
    const std::filesystem::path& activeModDir,
    const std::vector<std::string>& manifestPlugins) {
    std::vector<PluginCandidate> result;
    std::unordered_set<std::string> seen;

    auto tryAddFile = [&](const std::filesystem::path& candidate, const char* scope) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(candidate, ec) || ec) return;
        if (!EndsWithDll(candidate)) return;
        const std::string key = CanonicalKey(candidate);
        if (seen.insert(key).second) {
            result.push_back(PluginCandidate{candidate, scope});
        }
    };

    auto scanDir = [&](const std::filesystem::path& dir, const char* scope) {
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec) || ec) return;
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) break;
            if (entry.is_regular_file(ec) && !ec && EndsWithDll(entry.path())) {
                files.push_back(entry.path());
            }
        }
        std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
            return ToLowerAscii(a.filename().string()) < ToLowerAscii(b.filename().string());
        });
        for (const auto& f : files) {
            tryAddFile(f, scope);
        }
    };

    // 1. Global plugins: <gameRoot>/linkermod-se/plugins/*.dll
    if (!gameRoot.empty()) {
        scanDir(gameRoot / "linkermod-se" / "plugins", "global");
    }

    // 2. Mod-scoped manifest plugins (strictly confined inside activeModDir)
    if (!activeModDir.empty()) {
        std::error_code ec;
        const auto modCanon = std::filesystem::weakly_canonical(activeModDir, ec);
        const std::string modPrefix = ToLowerAscii((ec ? activeModDir.lexically_normal() : modCanon).string());

        for (const auto& rel : manifestPlugins) {
            if (!IsSafePluginRelativePath(rel)) continue;
            const auto candidate = activeModDir / std::filesystem::path(rel);
            std::error_code ec2;
            const auto candCanon = std::filesystem::weakly_canonical(candidate, ec2);
            const std::string candStr = ToLowerAscii((ec2 ? candidate.lexically_normal() : candCanon).string());
            if (candStr.size() <= modPrefix.size() ||
                candStr.compare(0, modPrefix.size(), modPrefix) != 0 ||
                (candStr[modPrefix.size()] != '\\' && candStr[modPrefix.size()] != '/')) {
                continue;
            }
            tryAddFile(candidate, "mod");
        }

        // 3. Mod-scoped convention directory: <activeModDir>/plugins/*.dll
        scanDir(activeModDir / "plugins", "mod");
    }

    return result;
}

bool IsSupportedApiVersion(std::uint32_t apiVersion) {
    return apiVersion >= LMSE_API_VERSION_MIN && apiVersion <= LMSE_API_VERSION;
}

bool ValidatePluginInfo(const LmsePluginInfo& info, std::string& outError) {
    if (info.structSize < sizeof(LmsePluginInfo)) {
        outError = "LmsePluginInfo.structSize is smaller than sizeof(LmsePluginInfo)";
        return false;
    }
    if (!IsSupportedApiVersion(info.apiVersion)) {
        outError = "LmsePluginInfo.apiVersion unsupported (supported " +
                   std::to_string(LMSE_API_VERSION_MIN) + ".." +
                   std::to_string(LMSE_API_VERSION) + ", got " +
                   std::to_string(info.apiVersion) + ")";
        return false;
    }
    if (!info.name || !info.name[0]) {
        outError = "LmsePluginInfo.name is null or empty";
        return false;
    }
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(info.name); *p; ++p) {
        if (*p < 0x20u || *p > 0x7Eu) {
            outError = "LmsePluginInfo.name contains non-ASCII characters";
            return false;
        }
    }
    outError.clear();
    return true;
}

void ResetHostState() {
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    g_plugins.clear();
    g_callbacks.clear();
    g_nextPluginId = 1u;
    g_nextCbHandle = 1u;
    t_loadingPluginId = 0u;
    for (auto& c : g_cbCounts) {
        c.store(0u, std::memory_order_release);
    }
}

std::uint32_t RegisterLoadedPlugin(PluginRecord rec, std::string* outError) {
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    const std::string low = ToLowerAscii(rec.name);
    if (low.empty()) {
        if (outError) *outError = "empty plugin name";
        return 0u;
    }
    for (const auto& existing : g_plugins) {
        if (ToLowerAscii(existing.name) == low) {
            if (outError) *outError = "duplicate plugin name '" + rec.name + "'";
            return 0u;
        }
    }
    if (rec.id == 0u) {
        rec.id = g_nextPluginId++;
    } else if (rec.id >= g_nextPluginId) {
        g_nextPluginId = rec.id + 1u;
    }
    const std::uint32_t assigned = rec.id;
    g_plugins.push_back(std::move(rec));
    return assigned;
}

bool MarkPluginFaulted(std::uint32_t pluginId) {
    if (pluginId == 0u) return false;
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    for (auto& p : g_plugins) {
        if (p.id == pluginId) {
            p.faulted = true;
            g_callbacks.erase(
                std::remove_if(g_callbacks.begin(), g_callbacks.end(),
                               [pluginId](const CallbackEntry& e) { return e.pluginId == pluginId; }),
                g_callbacks.end());
            RecountCallbacksLocked();
            return true;
        }
    }
    return false;
}

bool IsPluginFaulted(std::uint32_t pluginId) {
    if (pluginId == 0u) return false;
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    for (const auto& p : g_plugins) {
        if (p.id == pluginId) return p.faulted;
    }
    return false;
}

std::string GetPluginNameById(std::uint32_t pluginId) {
    if (pluginId == 0u) return "<unknown>";
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    for (const auto& p : g_plugins) {
        if (p.id == pluginId) return p.name;
    }
    return "<unknown>";
}

std::uint32_t FindPluginIdByModuleHandle(const void* moduleHandle) {
    if (!moduleHandle) return 0u;
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    for (const auto& p : g_plugins) {
        if (p.moduleHandle == moduleHandle) {
            return p.id;
        }
    }
    return 0u;
}

std::uint32_t GetPluginApiVersionById(std::uint32_t pluginId) {
    if (pluginId == 0u) return 0u;
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    for (const auto& p : g_plugins) {
        if (p.id == pluginId) return p.apiVersion;
    }
    return 0u;
}

std::uint32_t GetPluginApiVersion(std::string_view name) {
    const std::string low = ToLowerAscii(name);
    if (low.empty()) return 0u;
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    for (const auto& p : g_plugins) {
        if (!p.faulted && ToLowerAscii(p.name) == low) {
            return p.apiVersion;
        }
    }
    return 0u;
}

bool HasPlugin(std::string_view name) {
    const std::string low = ToLowerAscii(name);
    if (low.empty()) return false;
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    for (const auto& p : g_plugins) {
        if (!p.faulted && ToLowerAscii(p.name) == low) {
            return true;
        }
    }
    return false;
}

std::vector<PluginRecord> ListPlugins() {
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    return g_plugins;
}

std::size_t GetPluginCount() {
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    return g_plugins.size();
}

void SetCurrentLoadingPluginId(std::uint32_t pluginId) {
    t_loadingPluginId = pluginId;
}

std::uint32_t GetCurrentLoadingPluginId() {
    return t_loadingPluginId;
}

std::uint32_t AddCallback(CallbackKind kind, void* fn, void* userData,
                          void* fn2, std::uint32_t pluginIdOverride) {
    const auto idx = static_cast<std::size_t>(kind);
    if (idx >= static_cast<std::size_t>(CallbackKind::Count)) return 0u;
    if (!fn && !fn2) return 0u;

    std::lock_guard<std::mutex> lock(g_pluginMutex);
    const std::uint32_t handle = g_nextCbHandle++;
    CallbackEntry entry{};
    entry.handle = handle;
    entry.pluginId = (pluginIdOverride != 0u) ? pluginIdOverride : t_loadingPluginId;
    entry.kind = kind;
    entry.fn = fn;
    entry.fn2 = fn2;
    entry.userData = userData;
    g_callbacks.push_back(entry);
    RecountCallbacksLocked();
    return handle;
}

bool RemoveCallback(std::uint32_t handle) {
    if (handle == 0u) return false;
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    const auto before = g_callbacks.size();
    g_callbacks.erase(
        std::remove_if(g_callbacks.begin(), g_callbacks.end(),
                       [handle](const CallbackEntry& e) { return e.handle == handle; }),
        g_callbacks.end());
    const bool removed = g_callbacks.size() != before;
    if (removed) RecountCallbacksLocked();
    return removed;
}

void RemoveCallbacksForPlugin(std::uint32_t pluginId) {
    if (pluginId == 0u) return;
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    g_callbacks.erase(
        std::remove_if(g_callbacks.begin(), g_callbacks.end(),
                       [pluginId](const CallbackEntry& e) { return e.pluginId == pluginId; }),
        g_callbacks.end());
    RecountCallbacksLocked();
}

void ClearAllCallbacks() {
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    g_callbacks.clear();
    RecountCallbacksLocked();
}

bool HasCallbacks(CallbackKind kind) {
    const auto idx = static_cast<std::size_t>(kind);
    if (idx >= static_cast<std::size_t>(CallbackKind::Count)) return false;
    return g_cbCounts[idx].load(std::memory_order_acquire) != 0u;
}

std::vector<CallbackEntry> SnapshotCallbacks(CallbackKind kind) {
    std::vector<CallbackEntry> out;
    if (!HasCallbacks(kind)) return out;
    std::lock_guard<std::mutex> lock(g_pluginMutex);
    for (const auto& e : g_callbacks) {
        if (e.kind != kind) continue;
        bool faulted = false;
        if (e.pluginId != 0u) {
            for (const auto& p : g_plugins) {
                if (p.id == e.pluginId) {
                    faulted = p.faulted;
                    break;
                }
            }
        }
        if (!faulted) out.push_back(e);
    }
    return out;
}

} // namespace se::plugins
