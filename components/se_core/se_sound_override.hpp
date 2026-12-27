#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace se::sound_override {

inline constexpr std::size_t kMaxOverrides = 1024u;
inline constexpr std::size_t kMaxAliasLen = 128u;
inline constexpr std::size_t kMaxRelPathLen = 240u;

inline constexpr float kMinVolumeScale = 0.0f;
inline constexpr float kMaxVolumeScale = 4.0f;
inline constexpr float kMinPitch = 0.1f;
inline constexpr float kMaxPitch = 4.0f;
inline constexpr float kDefaultMinDist = 64.0f;
inline constexpr float kDefaultMaxDist = 1200.0f;

namespace detail {
extern std::atomic<std::uint32_t> g_active_count;
} // namespace detail

struct SoundOverrideEntry {
    std::string alias_key;
    std::string rel_audio_path;
    float vol_scale = 1.0f;
    float pitch_min = 1.0f;
    float pitch_max = 1.0f;
    bool is_3d = true;
    float min_dist = kDefaultMinDist;
    float max_dist = kDefaultMaxDist;
    std::uint64_t hit_count = 0u;
};

struct SoundOverrideResolved {
    std::string alias_key;
    std::string rel_audio_path;
    float vol_scale = 1.0f;
    float pitch = 1.0f;
    bool is_3d = true;
    float min_dist = kDefaultMinDist;
    float max_dist = kDefaultMaxDist;
    std::uint64_t hit_count = 0u;
};

// Lock-free atomic fast-path check: zero-overhead single branch skip when no overrides exist.
inline bool HasAnyOverrides() noexcept {
    return detail::g_active_count.load(std::memory_order_acquire) != 0u;
}

// Normalizes a sound alias key (ASCII trimmed + lowercased). Returns empty string if invalid.
std::string NormalizeAliasKey(std::string_view alias);

// Validates and normalizes a relative audio asset path (rejects traversal, drive letters,
// UNC paths, ADS, reserved Windows device names, executable extensions; allows only
// .wav, .ogg, .mp3, .flac).
bool ValidateAudioRelPath(std::string_view relAudioPath,
                          std::string& outNormalizedPath,
                          std::string* outReason = nullptr);

// Registers or updates a runtime SoundAlias override (bounded at kMaxOverrides).
bool SetOverride(std::string_view alias,
                 std::string_view relAudioPath,
                 float volScale = 1.0f,
                 float pitchMin = 1.0f,
                 float pitchMax = 1.0f,
                 bool is3d = true,
                 float minDist = kDefaultMinDist,
                 float maxDist = kDefaultMaxDist,
                 std::string* outReason = nullptr);

// Removes a single SoundAlias override. Returns true if an entry was removed.
bool ClearOverride(std::string_view alias);

// Removes all active SoundAlias overrides.
void ClearAll();

// Checks whether an active override exists for the given alias.
bool HasOverride(std::string_view alias);

// Copies the stored override entry without incrementing hit counters.
bool GetOverride(std::string_view alias, SoundOverrideEntry& out);

// Hot-path lookup: checks lock-free fast-path first, resolves override, samples pitch
// in [pitch_min, pitch_max], and atomically increments hit counters.
bool LookupAndSample(std::string_view alias,
                     SoundOverrideResolved& out,
                     std::uint32_t rngSeed = 0u);

// Returns the number of currently registered overrides.
std::size_t Count() noexcept;

// Returns the total number of successful LookupAndSample hits since last map shutdown.
std::uint64_t TotalHits() noexcept;

// Complete automatic cleanup called on map shutdown / map_restart / disconnect.
void ResetOnMapShutdown();

} // namespace se::sound_override
