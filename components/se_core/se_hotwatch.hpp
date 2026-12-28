#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace se::hotwatch {

inline constexpr int kMinShaderTextureSlot = 2;
inline constexpr int kMaxShaderTextureSlot = 7;
inline constexpr std::size_t kShaderTextureSlotCount = 6u; // s2..s7 (s0 = scene, s1 = $floatz)
inline constexpr std::uint64_t kDefaultDebounceMs = 35u;
inline constexpr std::size_t kMaxWatchedAssets = 512u;
inline constexpr std::size_t kMaxWatchRoots = 32u;
inline constexpr std::size_t kMaxShaderTextureSets = 64u;
inline constexpr std::size_t kMaxRelPathLen = 240u;

enum class AssetKind : std::uint8_t {
    Auto = 0,
    Shader = 1,
    Image = 2,
    Audio = 3,
};

enum class TextureSourceKind : std::uint8_t {
    None = 0,
    File = 1,
    RenderTarget = 2,
};

struct ShaderTextureBinding {
    int slot = 0;
    TextureSourceKind kind = TextureSourceKind::None;
    std::string source_spec;
    std::string normalized_rel_path;
    std::string rt_cam_id;
    std::uint64_t generation = 0u;
};

struct WatchedAssetEntry {
    std::string normalized_rel_path;
    std::filesystem::path watch_root;
    std::filesystem::path abs_path;
    AssetKind kind = AssetKind::Shader;
    std::string target_id;
};

struct DirtyAssetEvent {
    std::string normalized_rel_path;
    std::filesystem::path abs_path;
    AssetKind kind = AssetKind::Shader;
    std::string target_id;
    std::uint64_t detected_ms = 0u;
    std::uint32_t coalesced_count = 1u;
};

struct HotWatchStats {
    bool enabled = false;
    std::size_t watches = 0u;
    std::uint64_t reloads = 0u;
    std::uint64_t errors = 0u;
    std::size_t shader_texture_bindings = 0u;
};

// Monotonic steady-clock timestamp in milliseconds (shared with watcher thread).
std::uint64_t NowSteadyMs() noexcept;

// Pure path & source spec validators (rejects '..', drive letters, UNC, ADS, reserved names).
bool ValidateRelativePath(std::string_view relPath,
                          std::string& outNormalizedRel,
                          std::string* outReason = nullptr);

bool ValidateShaderTextureSource(std::string_view sourceSpec,
                                 TextureSourceKind& outKind,
                                 std::string& outNormalizedRel,
                                 std::string& outRtCamId,
                                 std::string* outReason = nullptr);

AssetKind InferAssetKindFromPath(std::string_view relPath);
bool ParseAssetKind(std::string_view name, AssetKind& outKind);
const char* AssetKindName(AssetKind kind) noexcept;

// Lock-free atomic fast-path checks (zero overhead when inactive).
bool IsActive() noexcept;
bool IsEnabled() noexcept;
void SetEnabled(bool enabled);

void SetDebounceMs(std::uint64_t debounceMs) noexcept;
std::uint64_t GetDebounceMs() noexcept;

// =========================================================================
// Custom Shader Texture Samplers State (s2..s7)
// =========================================================================

bool SetShaderTexture(std::string_view shaderId,
                      int slot,
                      std::string_view sourceSpec,
                      std::string* outReason = nullptr);
bool ClearShaderTexture(std::string_view shaderId, int slot);
bool ClearAllShaderTextures(std::string_view shaderId);
void ClearAllShaderTextureBindings();
std::vector<ShaderTextureBinding> GetShaderTextures(std::string_view shaderId);
bool HasAnyShaderTextures() noexcept;
std::size_t ShaderTextureBindingCount();
bool IsRelPathBoundAsShaderTexture(std::string_view relPath);

// =========================================================================
// Live Asset File-Watcher (Win32 Overlapped ReadDirectoryChangesW + Debounce)
// =========================================================================

bool WatchAsset(const std::filesystem::path& watchRootDir,
                std::string_view relPath,
                AssetKind kind,
                std::string_view targetId,
                std::string* outReason = nullptr);
bool UnwatchAsset(std::string_view relPath);
void ClearAllWatches();
std::size_t ActiveWatchCount() noexcept;
std::vector<WatchedAssetEntry> SnapshotWatches();

// Injects a deterministic change notification for host unit tests or manual triggers.
bool NotifyFileChangedForTest(std::string_view relPath, std::uint64_t nowMs);

// Drains debounced dirty assets ready at nowMs on the render/main thread.
std::size_t PollDirtyAssets(std::uint64_t nowMs, std::vector<DirtyAssetEvent>& out);

// Metrics & lifecycle.
void RecordReloadSuccess() noexcept;
void RecordReloadError() noexcept;
std::uint64_t ReloadSuccessCount() noexcept;
std::uint64_t ReloadErrorCount() noexcept;
HotWatchStats GetStats();

bool IsWatcherThreadRunning() noexcept;
void Stop();
void NotifyProcessDetach() noexcept;
void ResetAll();

} // namespace se::hotwatch
