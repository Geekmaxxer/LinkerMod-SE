#include "se_hotwatch.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#if defined(_WIN32)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace se::hotwatch {
namespace {

constexpr std::uint64_t kMaxDebounceMs = 60000u;
std::atomic<bool> g_process_detaching{false};

std::string MakeWatchKey(const std::string& rootKey, const std::string& relKey) {
    std::string out;
    out.reserve(rootKey.size() + 1u + relKey.size());
    out.append(rootKey);
    out.push_back('|');
    out.append(relKey);
    return out;
}

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool IsReservedWindowsName(std::string_view segment) {
    std::string base = ToLowerAscii(segment);
    while (!base.empty() && (base.back() == ' ' || base.back() == '.')) {
        base.pop_back();
    }
    const auto dot = base.find('.');
    if (dot != std::string::npos) {
        base.resize(dot);
    }
    if (base.empty()) return true;

    static constexpr const char* kReserved[] = {
        "con", "prn", "aux", "nul",
        "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
        "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"
    };
    for (const char* r : kReserved) {
        if (base == r) return true;
    }
    return false;
}

bool IsReparseOrSymlink(const std::filesystem::path& p) {
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(p, ec);
    if (!ec && std::filesystem::is_symlink(st)) {
        return true;
    }
#if defined(_WIN32)
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        return true;
    }
#endif
    return false;
}

bool PathStartsWithNormalized(const std::filesystem::path& child,
                              const std::filesystem::path& parent) {
    auto cIt = child.begin();
    auto pIt = parent.begin();
    for (; pIt != parent.end(); ++pIt, ++cIt) {
        if (cIt == child.end()) return false;
#if defined(_WIN32)
        if (ToLowerAscii(cIt->string()) != ToLowerAscii(pIt->string())) {
            return false;
        }
#else
        if (*cIt != *pIt) {
            return false;
        }
#endif
    }
    return true;
}

std::string CanonicalRootKey(const std::filesystem::path& canonRoot) {
    std::string s = canonRoot.generic_string();
    while (s.size() > 1u && s.back() == '/') {
        s.pop_back();
    }
#if defined(_WIN32)
    return ToLowerAscii(s);
#else
    return s;
#endif
}

bool ValidateAndSplitSegments(std::string_view relPath,
                              std::vector<std::string>& outSegments,
                              std::string* outReason) {
    outSegments.clear();
    if (relPath.empty()) {
        if (outReason) *outReason = "empty path";
        return false;
    }
    if (relPath.size() > kMaxRelPathLen) {
        if (outReason) *outReason = "path exceeds max length";
        return false;
    }
    if (relPath[0] == '/' || relPath[0] == '\\') {
        if (outReason) *outReason = "absolute or UNC path rejected";
        return false;
    }
    for (unsigned char ch : relPath) {
        if (ch < 0x20u || ch == 0x7Fu) {
            if (outReason) *outReason = "control character rejected";
            return false;
        }
        if (ch == ':' || ch == '*' || ch == '?' || ch == '"' ||
            ch == '<' || ch == '>' || ch == '|') {
            if (outReason) *outReason = "forbidden character or drive letter rejected";
            return false;
        }
    }

    std::size_t start = 0u;
    while (start < relPath.size()) {
        std::size_t sep = relPath.find_first_of("/\\", start);
        if (sep == std::string_view::npos) sep = relPath.size();
        const std::string_view seg = relPath.substr(start, sep - start);
        start = (sep < relPath.size()) ? (sep + 1u) : relPath.size();

        if (seg.empty()) {
            if (outReason) *outReason = "empty path segment rejected";
            return false;
        }
        if (seg == ".") {
            if (outReason) *outReason = "dot segment rejected";
            return false;
        }
        if (seg == "..") {
            if (outReason) *outReason = "parent traversal rejected";
            return false;
        }
        if (seg.back() == ' ' || seg.back() == '.') {
            if (outReason) *outReason = "trailing dot or space rejected";
            return false;
        }
        if (IsReservedWindowsName(seg)) {
            if (outReason) *outReason = "reserved Windows device name rejected";
            return false;
        }
        outSegments.emplace_back(seg);
    }

    if (outSegments.empty()) {
        if (outReason) *outReason = "empty resolved path";
        return false;
    }
    return true;
}

bool HasAllowedTextureExtension(std::string_view relPath) {
    const auto dot = relPath.rfind('.');
    if (dot == std::string_view::npos) return false;
    const std::string ext = ToLowerAscii(relPath.substr(dot));
    return (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".dds");
}

bool IsValidIdentifier(std::string_view id, std::size_t maxLen) {
    if (id.empty() || id.size() > maxLen) return false;
    for (unsigned char ch : id) {
        if (ch < 0x20u || ch == 0x7Fu) return false;
    }
    return true;
}

bool IsValidRtCamId(std::string_view camId) {
    if (camId.empty() || camId.size() > 64u) return false;
    for (unsigned char ch : camId) {
        const bool ok = (std::isalnum(ch) != 0) || ch == '_' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

#if defined(_WIN32)
std::string WideToUtf8(const wchar_t* data, int charCount) {
    if (!data || charCount <= 0) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, data, charCount, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, data, charCount, out.data(), needed, nullptr, nullptr);
    return out;
}
#endif

struct WatchRecord {
    WatchedAssetEntry entry;
    std::string watch_key;
    std::string rel_key;
    std::string root_key;
};

struct PendingDirtyRecord {
    DirtyAssetEvent ev;
    std::uint64_t first_event_ms = 0u;
    std::uint64_t last_event_ms = 0u;
};

struct ShaderTextureSet {
    std::array<ShaderTextureBinding, kShaderTextureSlotCount> slots{};
};

class HotWatchManager {
public:
    HotWatchManager() = default;
    ~HotWatchManager() {
        if (g_process_detaching.load(std::memory_order_acquire)) {
            enabled_.store(false, std::memory_order_release);
            active_.store(false, std::memory_order_release);
            thread_running_.store(false, std::memory_order_release);
            if (worker_.joinable()) {
                worker_.detach();
            }
            return;
        }
        Stop();
    }

    HotWatchManager(const HotWatchManager&) = delete;
    HotWatchManager& operator=(const HotWatchManager&) = delete;

    bool IsActive() const noexcept {
        return active_.load(std::memory_order_acquire);
    }

    bool IsEnabled() const noexcept {
        return enabled_.load(std::memory_order_acquire);
    }

    void SetEnabled(bool enabled) {
        bool needStart = false;
        bool needStop = false;
        std::uint64_t waitGen = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool prev = enabled_.load(std::memory_order_relaxed);
            enabled_.store(enabled, std::memory_order_release);
            const bool nowActive = enabled && !watches_.empty();
            active_.store(nowActive, std::memory_order_release);
            if (prev == enabled) {
                if (nowActive && !thread_running_.load(std::memory_order_acquire)) {
                    needStart = true;
                    waitGen = ++config_gen_;
                } else {
                    return;
                }
            } else if (nowActive) {
                needStart = true;
                waitGen = ++config_gen_;
            } else {
                needStop = true;
            }
        }
        if (needStop) {
            Stop();
        } else if (needStart) {
            EnsureWatcherRunningAndSync(waitGen);
        }
    }

    void SetDebounceMs(std::uint64_t debounceMs) noexcept {
        debounce_ms_.store((std::min)(debounceMs, kMaxDebounceMs), std::memory_order_release);
    }

    std::uint64_t GetDebounceMs() const noexcept {
        return debounce_ms_.load(std::memory_order_acquire);
    }

    // =====================================================================
    // Custom Shader Texture Samplers State (s2..s7)
    // =====================================================================

    bool SetShaderTexture(std::string_view shaderId,
                          int slot,
                          std::string_view sourceSpec,
                          std::string* outReason) {
        if (!IsValidIdentifier(shaderId, 128u)) {
            if (outReason) *outReason = "invalid shader id";
            return false;
        }
        if (slot < kMinShaderTextureSlot || slot > kMaxShaderTextureSlot) {
            if (outReason) *outReason = "sampler slot out of range (expected 2..7)";
            return false;
        }

        TextureSourceKind kind = TextureSourceKind::None;
        std::string normRel;
        std::string rtCamId;
        if (!ValidateShaderTextureSource(sourceSpec, kind, normRel, rtCamId, outReason)) {
            return false;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        const std::string key = ToLowerAscii(shaderId);
        auto it = shader_textures_.find(key);
        if (it == shader_textures_.end()) {
            if (shader_textures_.size() >= kMaxShaderTextureSets) {
                if (outReason) *outReason = "shader texture set limit reached";
                return false;
            }
            it = shader_textures_.emplace(key, ShaderTextureSet{}).first;
        }

        const std::size_t idx = static_cast<std::size_t>(slot - kMinShaderTextureSlot);
        auto& binding = it->second.slots[idx];
        binding.slot = slot;
        binding.kind = kind;
        binding.source_spec.assign(sourceSpec);
        binding.normalized_rel_path = std::move(normRel);
        binding.rt_cam_id = std::move(rtCamId);
        binding.generation = ++binding_gen_;

        RefreshHasShaderTexturesLocked();
        return true;
    }

    bool ClearShaderTexture(std::string_view shaderId, int slot) {
        if (shaderId.empty() || slot < kMinShaderTextureSlot || slot > kMaxShaderTextureSlot) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string key = ToLowerAscii(shaderId);
        auto it = shader_textures_.find(key);
        if (it == shader_textures_.end()) return false;

        const std::size_t idx = static_cast<std::size_t>(slot - kMinShaderTextureSlot);
        if (it->second.slots[idx].kind == TextureSourceKind::None) {
            return false;
        }
        it->second.slots[idx] = ShaderTextureBinding{};

        bool anyLeft = false;
        for (const auto& b : it->second.slots) {
            if (b.kind != TextureSourceKind::None) {
                anyLeft = true;
                break;
            }
        }
        if (!anyLeft) {
            shader_textures_.erase(it);
        }
        RefreshHasShaderTexturesLocked();
        return true;
    }

    bool ClearAllShaderTextures(std::string_view shaderId) {
        if (shaderId.empty()) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        const bool erased = shader_textures_.erase(ToLowerAscii(shaderId)) > 0u;
        if (erased) {
            RefreshHasShaderTexturesLocked();
        }
        return erased;
    }

    void ClearAllShaderTextureBindings() {
        std::lock_guard<std::mutex> lock(mutex_);
        shader_textures_.clear();
        has_shader_textures_.store(false, std::memory_order_release);
    }

    std::vector<ShaderTextureBinding> GetShaderTextures(std::string_view shaderId) const {
        if (!has_shader_textures_.load(std::memory_order_acquire) || shaderId.empty()) {
            return {};
        }
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = shader_textures_.find(ToLowerAscii(shaderId));
        if (it == shader_textures_.end()) return {};
        std::vector<ShaderTextureBinding> out;
        out.reserve(kShaderTextureSlotCount);
        for (const auto& b : it->second.slots) {
            if (b.kind != TextureSourceKind::None) {
                out.push_back(b);
            }
        }
        return out;
    }

    bool HasAnyShaderTextures() const noexcept {
        return has_shader_textures_.load(std::memory_order_acquire);
    }

    std::size_t ShaderTextureBindingCount() const {
        if (!has_shader_textures_.load(std::memory_order_acquire)) return 0u;
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t count = 0u;
        for (const auto& kv : shader_textures_) {
            for (const auto& b : kv.second.slots) {
                if (b.kind != TextureSourceKind::None) ++count;
            }
        }
        return count;
    }

    bool IsRelPathBoundAsShaderTexture(std::string_view relPath) const {
        if (!has_shader_textures_.load(std::memory_order_acquire)) return false;
        std::string norm;
        if (!ValidateRelativePath(relPath, norm, nullptr)) return false;
        const std::string normLower = ToLowerAscii(norm);
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& kv : shader_textures_) {
            for (const auto& b : kv.second.slots) {
                if (b.kind == TextureSourceKind::File &&
                    ToLowerAscii(b.normalized_rel_path) == normLower) {
                    return true;
                }
            }
        }
        return false;
    }

    // =====================================================================
    // Live Asset File-Watcher
    // =====================================================================

    bool WatchAsset(const std::filesystem::path& watchRootDir,
                    std::string_view relPath,
                    AssetKind kind,
                    std::string_view targetId,
                    std::string* outReason) {
        if (watchRootDir.empty()) {
            if (outReason) *outReason = "watch root directory is empty";
            return false;
        }
        std::vector<std::string> segments;
        if (!ValidateAndSplitSegments(relPath, segments, outReason)) {
            return false;
        }

        std::string normRel;
        for (std::size_t i = 0u; i < segments.size(); ++i) {
            if (i > 0u) normRel.push_back('/');
            normRel.append(segments[i]);
        }

        AssetKind resolvedKind = kind;
        if (resolvedKind == AssetKind::Auto) {
            resolvedKind = InferAssetKindFromPath(normRel);
        }
        if (resolvedKind == AssetKind::Auto) {
            if (outReason) *outReason = "unsupported asset extension";
            return false;
        }

        std::error_code ec;
        std::filesystem::path canonRoot = std::filesystem::weakly_canonical(watchRootDir, ec);
        if (ec || canonRoot.empty()) {
            canonRoot = watchRootDir.lexically_normal();
        }
        if (IsReparseOrSymlink(canonRoot)) {
            if (outReason) *outReason = "watch root is symlink or reparse point";
            return false;
        }

        std::filesystem::path cur = canonRoot;
        for (const auto& seg : segments) {
            cur /= seg;
            if (IsReparseOrSymlink(cur)) {
                if (outReason) *outReason = "symlink or reparse point rejected";
                return false;
            }
        }

        std::filesystem::path canonTarget = std::filesystem::weakly_canonical(cur, ec);
        if (ec || canonTarget.empty()) {
            canonTarget = cur.lexically_normal();
        }
        if (!PathStartsWithNormalized(canonTarget, canonRoot)) {
            if (outReason) *outReason = "resolved path escaped watch root";
            return false;
        }

        const std::string relKey = ToLowerAscii(normRel);
        const std::string rootKey = CanonicalRootKey(canonRoot);
        const std::string watchKey = MakeWatchKey(rootKey, relKey);
        std::string resolvedTarget(targetId);
        if (resolvedTarget.empty()) {
            resolvedTarget = normRel;
        }

        bool needStartOrReconfig = false;
        std::uint64_t waitGen = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool isUpdate = (watches_.find(watchKey) != watches_.end());
            if (!isUpdate && watches_.size() >= kMaxWatchedAssets) {
                if (outReason) *outReason = "watched asset limit reached";
                return false;
            }
            if (watch_roots_.find(rootKey) == watch_roots_.end() &&
                watch_roots_.size() >= kMaxWatchRoots) {
                if (outReason) *outReason = "watch root directory limit reached";
                return false;
            }

            WatchRecord rec{};
            rec.entry.normalized_rel_path = normRel;
            rec.entry.watch_root = canonRoot;
            rec.entry.abs_path = canonTarget;
            rec.entry.kind = resolvedKind;
            rec.entry.target_id = std::move(resolvedTarget);
            rec.watch_key = watchKey;
            rec.rel_key = relKey;
            rec.root_key = rootKey;

            watches_[watchKey] = std::move(rec);
            RebuildWatchRootsLocked();
            watch_count_.store(watches_.size(), std::memory_order_release);
            const bool nowActive = enabled_.load(std::memory_order_relaxed) && !watches_.empty();
            active_.store(nowActive, std::memory_order_release);
            if (nowActive) {
                needStartOrReconfig = true;
                waitGen = ++config_gen_;
            }
        }

        if (needStartOrReconfig) {
            EnsureWatcherRunningAndSync(waitGen);
        }
        return true;
    }

    bool UnwatchAsset(std::string_view relPath) {
        std::string normRel;
        if (!ValidateRelativePath(relPath, normRel, nullptr)) {
            return false;
        }
        const std::string relKey = ToLowerAscii(normRel);

        bool needStop = false;
        bool needReconfig = false;
        std::uint64_t waitGen = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            std::size_t removed = 0u;
            for (auto it = watches_.begin(); it != watches_.end(); ) {
                if (it->second.rel_key == relKey) {
                    pending_dirty_.erase(it->first);
                    it = watches_.erase(it);
                    ++removed;
                } else {
                    ++it;
                }
            }
            if (removed == 0u) {
                return false;
            }
            RebuildWatchRootsLocked();
            watch_count_.store(watches_.size(), std::memory_order_release);
            const bool nowActive = enabled_.load(std::memory_order_relaxed) && !watches_.empty();
            active_.store(nowActive, std::memory_order_release);
            if (!nowActive) {
                needStop = true;
            } else if (thread_running_.load(std::memory_order_acquire)) {
                needReconfig = true;
                waitGen = ++config_gen_;
            }
        }

        if (needStop) {
            Stop();
        } else if (needReconfig) {
            EnsureWatcherRunningAndSync(waitGen);
        }
        return true;
    }

    void ClearAllWatches() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            watches_.clear();
            watch_roots_.clear();
            pending_dirty_.clear();
            watch_count_.store(0u, std::memory_order_release);
            active_.store(false, std::memory_order_release);
        }
        Stop();
    }

    std::size_t ActiveWatchCount() const noexcept {
        return watch_count_.load(std::memory_order_acquire);
    }

    std::vector<WatchedAssetEntry> SnapshotWatches() const {
        if (watch_count_.load(std::memory_order_acquire) == 0u) return {};
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<WatchedAssetEntry> out;
        out.reserve(watches_.size());
        for (const auto& kv : watches_) {
            out.push_back(kv.second.entry);
        }
        std::sort(out.begin(), out.end(), [](const WatchedAssetEntry& a, const WatchedAssetEntry& b) {
            if (a.normalized_rel_path != b.normalized_rel_path) {
                return a.normalized_rel_path < b.normalized_rel_path;
            }
            return a.watch_root < b.watch_root;
        });
        return out;
    }

    bool NotifyFileChangedForTest(std::string_view relPath, std::uint64_t nowMs) {
        std::string normRel;
        if (!ValidateRelativePath(relPath, normRel, nullptr)) {
            return false;
        }
        const std::string relKey = ToLowerAscii(normRel);
        std::lock_guard<std::mutex> lock(mutex_);
        bool matched = false;
        for (const auto& kv : watches_) {
            if (kv.second.rel_key == relKey) {
                RecordDirtyLocked(kv.second, nowMs);
                matched = true;
            }
        }
        return matched;
    }

    std::size_t PollDirtyAssets(std::uint64_t nowMs, std::vector<DirtyAssetEvent>& out) {
        // Lock-free atomic fast path when disabled or no watches exist.
        if (!active_.load(std::memory_order_acquire)) {
            return 0u;
        }
        const std::uint64_t debounce = debounce_ms_.load(std::memory_order_acquire);
        const std::uint64_t starvationLimit =
            (debounce <= (std::numeric_limits<std::uint64_t>::max() / 8u))
                ? (debounce * 8u)
                : std::numeric_limits<std::uint64_t>::max();
        std::size_t emitted = 0u;

        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_dirty_.empty()) {
            return 0u;
        }
        for (auto it = pending_dirty_.begin(); it != pending_dirty_.end(); ) {
            const PendingDirtyRecord& rec = it->second;
            const std::uint64_t sinceLast = (nowMs >= rec.last_event_ms) ? (nowMs - rec.last_event_ms) : 0u;
            const std::uint64_t sinceFirst = (nowMs >= rec.first_event_ms) ? (nowMs - rec.first_event_ms) : 0u;
            const bool debounceElapsed = (sinceLast >= debounce);
            const bool starvationCap = (debounce > 0u && sinceFirst >= starvationLimit);
            if (debounceElapsed || starvationCap) {
                out.push_back(rec.ev);
                ++emitted;
                it = pending_dirty_.erase(it);
            } else {
                ++it;
            }
        }
        return emitted;
    }

    void RecordReloadSuccess() noexcept {
        reloads_.fetch_add(1u, std::memory_order_relaxed);
    }

    void RecordReloadError() noexcept {
        errors_.fetch_add(1u, std::memory_order_relaxed);
    }

    std::uint64_t ReloadSuccessCount() const noexcept {
        return reloads_.load(std::memory_order_relaxed);
    }

    std::uint64_t ReloadErrorCount() const noexcept {
        return errors_.load(std::memory_order_relaxed);
    }

    HotWatchStats GetStats() const {
        HotWatchStats s{};
        s.enabled = enabled_.load(std::memory_order_acquire);
        s.watches = watch_count_.load(std::memory_order_acquire);
        s.reloads = reloads_.load(std::memory_order_relaxed);
        s.errors = errors_.load(std::memory_order_relaxed);
        s.shader_texture_bindings = ShaderTextureBindingCount();
        return s;
    }

    bool IsWatcherThreadRunning() const noexcept {
        return thread_running_.load(std::memory_order_acquire);
    }

    void Stop() {
        if (g_process_detaching.load(std::memory_order_acquire)) {
            active_.store(false, std::memory_order_release);
            thread_running_.store(false, std::memory_order_release);
            if (worker_.joinable()) {
                worker_.detach();
            }
            return;
        }

        std::lock_guard<std::mutex> lifeLock(lifecycle_mutex_);
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_requested_ = true;
#if defined(_WIN32)
            if (stop_event_ != nullptr) {
                SetEvent(stop_event_);
            }
#endif
            toJoin = std::move(worker_);
        }
        ready_cv_.notify_all();

        if (toJoin.joinable()) {
            toJoin.join();
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
#if defined(_WIN32)
            if (stop_event_ != nullptr) {
                CloseHandle(stop_event_);
                stop_event_ = nullptr;
            }
            if (reconfig_event_ != nullptr) {
                CloseHandle(reconfig_event_);
                reconfig_event_ = nullptr;
            }
#endif
            stop_requested_ = false;
            thread_running_.store(false, std::memory_order_release);
        }
    }

    void ResetAll() {
        Stop();
        std::lock_guard<std::mutex> lock(mutex_);
        watches_.clear();
        watch_roots_.clear();
        pending_dirty_.clear();
        shader_textures_.clear();
        enabled_.store(false, std::memory_order_release);
        watch_count_.store(0u, std::memory_order_release);
        active_.store(false, std::memory_order_release);
        has_shader_textures_.store(false, std::memory_order_release);
        reloads_.store(0u, std::memory_order_relaxed);
        errors_.store(0u, std::memory_order_relaxed);
        debounce_ms_.store(kDefaultDebounceMs, std::memory_order_release);
    }

private:
    void RefreshHasShaderTexturesLocked() {
        bool any = false;
        for (const auto& kv : shader_textures_) {
            for (const auto& b : kv.second.slots) {
                if (b.kind != TextureSourceKind::None) {
                    any = true;
                    break;
                }
            }
            if (any) break;
        }
        has_shader_textures_.store(any, std::memory_order_release);
    }

    void RebuildWatchRootsLocked() {
        watch_roots_.clear();
        for (const auto& kv : watches_) {
            watch_roots_.emplace(kv.second.root_key, kv.second.entry.watch_root);
        }
    }

    void RecordDirtyLocked(const WatchRecord& rec, std::uint64_t nowMs) {
        auto it = pending_dirty_.find(rec.watch_key);
        if (it == pending_dirty_.end()) {
            PendingDirtyRecord p{};
            p.ev.normalized_rel_path = rec.entry.normalized_rel_path;
            p.ev.abs_path = rec.entry.abs_path;
            p.ev.kind = rec.entry.kind;
            p.ev.target_id = rec.entry.target_id;
            p.ev.detected_ms = nowMs;
            p.ev.coalesced_count = 1u;
            p.first_event_ms = nowMs;
            p.last_event_ms = nowMs;
            pending_dirty_.emplace(rec.watch_key, std::move(p));
        } else {
            it->second.ev.abs_path = rec.entry.abs_path;
            it->second.ev.kind = rec.entry.kind;
            it->second.ev.target_id = rec.entry.target_id;
            it->second.ev.detected_ms = nowMs;
            it->second.ev.coalesced_count += 1u;
            it->second.last_event_ms = nowMs;
        }
    }

    void EnsureWatcherRunningAndSync(std::uint64_t targetGen) {
#if defined(_WIN32)
        if (g_process_detaching.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard<std::mutex> lifeLock(lifecycle_mutex_);

        // Reap any previously exited watcher thread (e.g. after WAIT_FAILED) before respawning.
        std::thread deadWorker;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (worker_.joinable() && !thread_running_.load(std::memory_order_acquire)) {
                deadWorker = std::move(worker_);
            }
        }
        if (deadWorker.joinable()) {
            deadWorker.join();
        }

        std::unique_lock<std::mutex> lock(mutex_);
        if (!active_.load(std::memory_order_relaxed)) {
            return;
        }
        if (!worker_.joinable()) {
            stop_requested_ = false;
            if (!stop_event_) {
                stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            } else {
                ResetEvent(stop_event_);
            }
            if (!reconfig_event_) {
                reconfig_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            } else {
                ResetEvent(reconfig_event_);
            }
            if (!stop_event_ || !reconfig_event_) {
                if (stop_event_) { CloseHandle(stop_event_); stop_event_ = nullptr; }
                if (reconfig_event_) { CloseHandle(reconfig_event_); reconfig_event_ = nullptr; }
                return;
            }
            thread_running_.store(true, std::memory_order_release);
            worker_ = std::thread(&HotWatchManager::Win32WatcherLoop, this);
        } else if (reconfig_event_) {
            SetEvent(reconfig_event_);
        }

        // Wait briefly so ReadDirectoryChangesW is armed before returning.
        ready_cv_.wait_for(lock, std::chrono::milliseconds(500), [&]() {
            return applied_gen_ >= targetGen || stop_requested_ ||
                   !thread_running_.load(std::memory_order_acquire);
        });
#else
        (void)targetGen;
#endif
    }

#if defined(_WIN32)
    struct ActiveRootSlot {
        std::string root_key;
        std::filesystem::path root_path;
        HANDLE dir_handle = INVALID_HANDLE_VALUE;
        HANDLE io_event = nullptr;
        OVERLAPPED ov{};
        std::vector<DWORD> buffer;
        bool pending = false;
    };

    static void CloseRootSlot(ActiveRootSlot& slot) {
        if (slot.dir_handle != INVALID_HANDLE_VALUE) {
            if (slot.pending) {
                CancelIoEx(slot.dir_handle, nullptr);
                DWORD dummy = 0u;
                GetOverlappedResult(slot.dir_handle, &slot.ov, &dummy, TRUE);
                slot.pending = false;
            }
            CloseHandle(slot.dir_handle);
            slot.dir_handle = INVALID_HANDLE_VALUE;
        }
        if (slot.io_event != nullptr) {
            CloseHandle(slot.io_event);
            slot.io_event = nullptr;
        }
    }

    static bool ArmReadDirectoryChanges(ActiveRootSlot& slot) {
        if (slot.dir_handle == INVALID_HANDLE_VALUE || slot.io_event == nullptr) {
            return false;
        }
        ResetEvent(slot.io_event);
        std::memset(&slot.ov, 0, sizeof(slot.ov));
        slot.ov.hEvent = slot.io_event;
        if (slot.buffer.empty()) {
            slot.buffer.resize(16384u, 0u); // 64 KiB, DWORD-aligned
        }
        DWORD bytesDummy = 0u;
        const BOOL ok = ReadDirectoryChangesW(
            slot.dir_handle,
            slot.buffer.data(),
            static_cast<DWORD>(slot.buffer.size() * sizeof(DWORD)),
            TRUE,
            FILE_NOTIFY_CHANGE_FILE_NAME |
            FILE_NOTIFY_CHANGE_LAST_WRITE |
            FILE_NOTIFY_CHANGE_SIZE |
            FILE_NOTIFY_CHANGE_CREATION,
            &bytesDummy,
            &slot.ov,
            nullptr);
        if (ok) {
            slot.pending = true;
            return true;
        }
        slot.pending = false;
        return false;
    }

    void SyncActiveRoots(std::vector<std::unique_ptr<ActiveRootSlot>>& activeSlots) {
        std::unordered_map<std::string, std::filesystem::path> desired;
        std::uint64_t currentGen = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            desired = watch_roots_;
            currentGen = config_gen_;
        }

        // Close slots no longer watched
        for (auto it = activeSlots.begin(); it != activeSlots.end(); ) {
            if (desired.find((*it)->root_key) == desired.end()) {
                CloseRootSlot(**it);
                it = activeSlots.erase(it);
            } else {
                ++it;
            }
        }

        // Open and arm newly added roots
        for (const auto& kv : desired) {
            const bool exists = std::any_of(activeSlots.begin(), activeSlots.end(),
                [&](const std::unique_ptr<ActiveRootSlot>& s) { return s->root_key == kv.first; });
            if (exists) continue;
            if (activeSlots.size() >= kMaxWatchRoots) break;

            HANDLE dirH = CreateFileW(
                kv.second.c_str(),
                FILE_LIST_DIRECTORY,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
                nullptr);
            if (dirH == INVALID_HANDLE_VALUE) {
                continue;
            }
            HANDLE evH = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!evH) {
                CloseHandle(dirH);
                continue;
            }

            auto slot = std::make_unique<ActiveRootSlot>();
            slot->root_key = kv.first;
            slot->root_path = kv.second;
            slot->dir_handle = dirH;
            slot->io_event = evH;
            slot->buffer.resize(16384u, 0u);
            if (ArmReadDirectoryChanges(*slot)) {
                activeSlots.push_back(std::move(slot));
            } else {
                CloseRootSlot(*slot);
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (currentGen > applied_gen_) {
                applied_gen_ = currentGen;
            }
        }
        ready_cv_.notify_all();
    }

    void HandleNotifyBuffer(const std::string& rootKey,
                            const std::uint8_t* rawBytes,
                            DWORD bytesTransferred) {
        const std::uint64_t nowMs = NowSteadyMs();
        if (bytesTransferred == 0u) {
            // Buffer overflow fallback: mark all watched files under this root dirty.
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& kv : watches_) {
                if (kv.second.root_key == rootKey) {
                    RecordDirtyLocked(kv.second, nowMs);
                }
            }
            return;
        }

        std::vector<std::string> touchedRelKeys;
        constexpr std::size_t kHeaderBytes = offsetof(FILE_NOTIFY_INFORMATION, FileName);
        const std::size_t totalBytes = static_cast<std::size_t>(bytesTransferred);
        std::size_t offset = 0u;
        while (offset <= totalBytes && (totalBytes - offset) >= kHeaderBytes) {
            if ((offset % alignof(FILE_NOTIFY_INFORMATION)) != 0u) {
                break;
            }
            const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(rawBytes + offset);
            const std::size_t nameBytes = static_cast<std::size_t>(info->FileNameLength);
            const std::size_t availAfterHeader = totalBytes - offset - kHeaderBytes;
            if (nameBytes > availAfterHeader || nameBytes > static_cast<std::size_t>(INT_MAX)) {
                break;
            }

            const bool relevantAction =
                (info->Action == FILE_ACTION_MODIFIED) ||
                (info->Action == FILE_ACTION_ADDED) ||
                (info->Action == FILE_ACTION_RENAMED_NEW_NAME);
            if (relevantAction && nameBytes >= sizeof(WCHAR)) {
                std::string utf8 = WideToUtf8(info->FileName, static_cast<int>(nameBytes / sizeof(WCHAR)));
                for (char& ch : utf8) {
                    if (ch == '\\') ch = '/';
                }
                while (!utf8.empty() && utf8.front() == '/') {
                    utf8.erase(utf8.begin());
                }
                if (!utf8.empty()) {
                    touchedRelKeys.push_back(ToLowerAscii(utf8));
                }
            }

            const std::size_t nextOff = static_cast<std::size_t>(info->NextEntryOffset);
            if (nextOff == 0u) {
                break;
            }
            if (nextOff > totalBytes - offset) {
                break;
            }
            offset += nextOff;
        }

        if (touchedRelKeys.empty()) {
            return;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& relKey : touchedRelKeys) {
            const std::string watchKey = MakeWatchKey(rootKey, relKey);
            auto it = watches_.find(watchKey);
            if (it != watches_.end()) {
                RecordDirtyLocked(it->second, nowMs);
            }
        }
    }

    void Win32WatcherLoop() {
        std::vector<std::unique_ptr<ActiveRootSlot>> activeSlots;
        SyncActiveRoots(activeSlots);

        HANDLE stopEv = nullptr;
        HANDLE reconfigEv = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopEv = stop_event_;
            reconfigEv = reconfig_event_;
        }

        std::vector<HANDLE> waitHandles;
        waitHandles.reserve(2u + kMaxWatchRoots);

        while (true) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stop_requested_) {
                    break;
                }
            }

            waitHandles.clear();
            waitHandles.push_back(stopEv);
            waitHandles.push_back(reconfigEv);
            for (const auto& slot : activeSlots) {
                if (slot->pending && slot->io_event != nullptr) {
                    waitHandles.push_back(slot->io_event);
                }
            }

            const DWORD waitRes = WaitForMultipleObjects(
                static_cast<DWORD>(waitHandles.size()),
                waitHandles.data(),
                FALSE,
                INFINITE);

            if (waitRes == WAIT_OBJECT_0 || waitRes == WAIT_FAILED) {
                break;
            }
            if (waitRes == WAIT_OBJECT_0 + 1u) {
                SyncActiveRoots(activeSlots);
                continue;
            }
            if (waitRes >= WAIT_OBJECT_0 + 2u &&
                waitRes < WAIT_OBJECT_0 + static_cast<DWORD>(waitHandles.size())) {
                HANDLE signaledEv = waitHandles[static_cast<std::size_t>(waitRes - WAIT_OBJECT_0)];
                for (auto it = activeSlots.begin(); it != activeSlots.end(); ) {
                    ActiveRootSlot& slot = **it;
                    if (slot.io_event == signaledEv) {
                        DWORD bytesTransferred = 0u;
                        const BOOL ok = GetOverlappedResult(slot.dir_handle, &slot.ov, &bytesTransferred, FALSE);
                        if (ok) {
                            slot.pending = false;
                            HandleNotifyBuffer(
                                slot.root_key,
                                reinterpret_cast<const std::uint8_t*>(slot.buffer.data()),
                                bytesTransferred);
                            if (!ArmReadDirectoryChanges(slot)) {
                                CloseRootSlot(slot);
                                it = activeSlots.erase(it);
                                continue;
                            }
                        } else {
                            const DWORD err = GetLastError();
                            if (err == ERROR_IO_INCOMPLETE) {
                                // Kernel still owns slot.ov and buffer; keep slot.pending = true and do not re-arm.
                                std::this_thread::yield();
                                ++it;
                                continue;
                            }
                            slot.pending = false;
                            if (err == ERROR_OPERATION_ABORTED) {
                                CloseRootSlot(slot);
                                it = activeSlots.erase(it);
                                continue;
                            }
                            if (!ArmReadDirectoryChanges(slot)) {
                                CloseRootSlot(slot);
                                it = activeSlots.erase(it);
                                continue;
                            }
                        }
                    }
                    ++it;
                }
            }
        }

        for (auto& slot : activeSlots) {
            CloseRootSlot(*slot);
        }
        activeSlots.clear();

        {
            std::lock_guard<std::mutex> lock(mutex_);
            thread_running_.store(false, std::memory_order_release);
        }
        ready_cv_.notify_all();
    }
#endif

    mutable std::mutex lifecycle_mutex_;
    mutable std::mutex mutex_;
    std::condition_variable ready_cv_;

    std::atomic<bool> enabled_{false};
    std::atomic<bool> active_{false};
    std::atomic<bool> has_shader_textures_{false};
    std::atomic<bool> thread_running_{false};
    std::atomic<std::size_t> watch_count_{0u};
    std::atomic<std::uint64_t> debounce_ms_{kDefaultDebounceMs};
    std::atomic<std::uint64_t> reloads_{0u};
    std::atomic<std::uint64_t> errors_{0u};

    std::uint64_t binding_gen_ = 0u;
    std::uint64_t config_gen_ = 0u;
    std::uint64_t applied_gen_ = 0u;
    bool stop_requested_ = false;

    std::unordered_map<std::string, ShaderTextureSet> shader_textures_;
    std::unordered_map<std::string, WatchRecord> watches_;
    std::unordered_map<std::string, std::filesystem::path> watch_roots_;
    std::unordered_map<std::string, PendingDirtyRecord> pending_dirty_;

    std::thread worker_;
#if defined(_WIN32)
    HANDLE stop_event_ = nullptr;
    HANDLE reconfig_event_ = nullptr;
#endif
};

HotWatchManager& Manager() {
    static HotWatchManager g_mgr;
    return g_mgr;
}

} // namespace

std::uint64_t NowSteadyMs() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool ValidateRelativePath(std::string_view relPath,
                          std::string& outNormalizedRel,
                          std::string* outReason) {
    outNormalizedRel.clear();
    std::vector<std::string> segments;
    if (!ValidateAndSplitSegments(relPath, segments, outReason)) {
        return false;
    }
    for (std::size_t i = 0u; i < segments.size(); ++i) {
        if (i > 0u) outNormalizedRel.push_back('/');
        outNormalizedRel.append(segments[i]);
    }
    return true;
}

bool ValidateShaderTextureSource(std::string_view sourceSpec,
                                 TextureSourceKind& outKind,
                                 std::string& outNormalizedRel,
                                 std::string& outRtCamId,
                                 std::string* outReason) {
    outKind = TextureSourceKind::None;
    outNormalizedRel.clear();
    outRtCamId.clear();

    if (sourceSpec.empty()) {
        if (outReason) *outReason = "empty texture source";
        return false;
    }

    if (sourceSpec.size() >= 3u &&
        (sourceSpec[0] == 'r' || sourceSpec[0] == 'R') &&
        (sourceSpec[1] == 't' || sourceSpec[1] == 'T') &&
        sourceSpec[2] == ':') {
        const std::string_view camId = sourceSpec.substr(3u);
        if (!IsValidRtCamId(camId)) {
            if (outReason) *outReason = "invalid rt:<camId> identifier";
            return false;
        }
        outKind = TextureSourceKind::RenderTarget;
        outRtCamId.assign(camId);
        return true;
    }

    if (!ValidateRelativePath(sourceSpec, outNormalizedRel, outReason)) {
        return false;
    }
    if (!HasAllowedTextureExtension(outNormalizedRel)) {
        if (outReason) *outReason = "unsupported texture extension (expected .png, .jpg, .jpeg, or .dds)";
        return false;
    }
    outKind = TextureSourceKind::File;
    return true;
}

AssetKind InferAssetKindFromPath(std::string_view relPath) {
    const auto dot = relPath.rfind('.');
    if (dot == std::string_view::npos) return AssetKind::Auto;
    const std::string ext = ToLowerAscii(relPath.substr(dot));
    if (ext == ".hlsl" || ext == ".fx" || ext == ".psh" || ext == ".vsh" || ext == ".shader") {
        return AssetKind::Shader;
    }
    if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".dds" || ext == ".tga" || ext == ".bmp") {
        return AssetKind::Image;
    }
    if (ext == ".wav" || ext == ".ogg" || ext == ".mp3" || ext == ".flac" || ext == ".aac" || ext == ".wma") {
        return AssetKind::Audio;
    }
    return AssetKind::Auto;
}

bool ParseAssetKind(std::string_view name, AssetKind& outKind) {
    const std::string low = ToLowerAscii(name);
    if (low.empty() || low == "auto") {
        outKind = AssetKind::Auto;
        return true;
    }
    if (low == "shader" || low == "hlsl" || low == "postshader") {
        outKind = AssetKind::Shader;
        return true;
    }
    if (low == "image" || low == "texture" || low == "tex") {
        outKind = AssetKind::Image;
        return true;
    }
    if (low == "audio" || low == "sound" || low == "sfx") {
        outKind = AssetKind::Audio;
        return true;
    }
    return false;
}

const char* AssetKindName(AssetKind kind) noexcept {
    switch (kind) {
        case AssetKind::Shader: return "shader";
        case AssetKind::Image:  return "image";
        case AssetKind::Audio:  return "audio";
        case AssetKind::Auto:
        default:                return "auto";
    }
}

bool IsActive() noexcept { return Manager().IsActive(); }
bool IsEnabled() noexcept { return Manager().IsEnabled(); }
void SetEnabled(bool enabled) { Manager().SetEnabled(enabled); }
void SetDebounceMs(std::uint64_t debounceMs) noexcept { Manager().SetDebounceMs(debounceMs); }
std::uint64_t GetDebounceMs() noexcept { return Manager().GetDebounceMs(); }

bool SetShaderTexture(std::string_view shaderId,
                      int slot,
                      std::string_view sourceSpec,
                      std::string* outReason) {
    return Manager().SetShaderTexture(shaderId, slot, sourceSpec, outReason);
}

bool ClearShaderTexture(std::string_view shaderId, int slot) {
    return Manager().ClearShaderTexture(shaderId, slot);
}

bool ClearAllShaderTextures(std::string_view shaderId) {
    return Manager().ClearAllShaderTextures(shaderId);
}

void ClearAllShaderTextureBindings() {
    Manager().ClearAllShaderTextureBindings();
}

std::vector<ShaderTextureBinding> GetShaderTextures(std::string_view shaderId) {
    return Manager().GetShaderTextures(shaderId);
}

bool HasAnyShaderTextures() noexcept {
    return Manager().HasAnyShaderTextures();
}

std::size_t ShaderTextureBindingCount() {
    return Manager().ShaderTextureBindingCount();
}

bool IsRelPathBoundAsShaderTexture(std::string_view relPath) {
    return Manager().IsRelPathBoundAsShaderTexture(relPath);
}

bool WatchAsset(const std::filesystem::path& watchRootDir,
                std::string_view relPath,
                AssetKind kind,
                std::string_view targetId,
                std::string* outReason) {
    return Manager().WatchAsset(watchRootDir, relPath, kind, targetId, outReason);
}

bool UnwatchAsset(std::string_view relPath) {
    return Manager().UnwatchAsset(relPath);
}

void ClearAllWatches() {
    Manager().ClearAllWatches();
}

std::size_t ActiveWatchCount() noexcept {
    return Manager().ActiveWatchCount();
}

std::vector<WatchedAssetEntry> SnapshotWatches() {
    return Manager().SnapshotWatches();
}

bool NotifyFileChangedForTest(std::string_view relPath, std::uint64_t nowMs) {
    return Manager().NotifyFileChangedForTest(relPath, nowMs);
}

std::size_t PollDirtyAssets(std::uint64_t nowMs, std::vector<DirtyAssetEvent>& out) {
    return Manager().PollDirtyAssets(nowMs, out);
}

void RecordReloadSuccess() noexcept { Manager().RecordReloadSuccess(); }
void RecordReloadError() noexcept { Manager().RecordReloadError(); }
std::uint64_t ReloadSuccessCount() noexcept { return Manager().ReloadSuccessCount(); }
std::uint64_t ReloadErrorCount() noexcept { return Manager().ReloadErrorCount(); }
HotWatchStats GetStats() { return Manager().GetStats(); }

bool IsWatcherThreadRunning() noexcept { return Manager().IsWatcherThreadRunning(); }
void Stop() { Manager().Stop(); }
void NotifyProcessDetach() noexcept { g_process_detaching.store(true, std::memory_order_release); }
void ResetAll() { Manager().ResetAll(); }

} // namespace se::hotwatch
