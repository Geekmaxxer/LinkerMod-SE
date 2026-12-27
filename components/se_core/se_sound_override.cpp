#include "se_sound_override.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace se::sound_override {

namespace detail {
std::atomic<std::uint32_t> g_active_count{0u};
} // namespace detail

namespace {

struct StoredOverride {
    std::string alias_key;
    std::string rel_audio_path;
    float vol_scale = 1.0f;
    float pitch_min = 1.0f;
    float pitch_max = 1.0f;
    bool is_3d = true;
    float min_dist = kDefaultMinDist;
    float max_dist = kDefaultMaxDist;
    std::atomic<std::uint64_t> hit_count{0u};
};

std::shared_mutex g_mutex;
std::unordered_map<std::string, std::unique_ptr<StoredOverride>> g_overrides;
std::atomic<std::uint64_t> g_total_hits{0u};

bool IsAsciiWhitespace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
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
    const std::size_t dot = base.find('.');
    if (dot != std::string::npos) {
        base.resize(dot);
    }
    if (base.empty()) {
        return true;
    }

    static constexpr const char* kReserved[] = {
        "con", "prn", "aux", "nul",
        "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
        "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"
    };
    for (const char* name : kReserved) {
        if (base == name) {
            return true;
        }
    }
    return false;
}

bool IsAllowedAudioExtension(std::string_view filename) {
    const std::size_t dot = filename.rfind('.');
    if (dot == std::string_view::npos || dot == 0u || dot + 1u >= filename.size()) {
        return false;
    }
    const std::string ext = ToLowerAscii(filename.substr(dot));
    return ext == ".wav" || ext == ".ogg" || ext == ".mp3" || ext == ".flac";
}

float SanitizeFloat(float val, float fallback) {
    return std::isfinite(val) ? val : fallback;
}

std::uint32_t MixSeed32(std::uint32_t x) {
    x ^= x >> 16u;
    x *= 0x7FEB352Du;
    x ^= x >> 15u;
    x *= 0x846CA68Bu;
    x ^= x >> 16u;
    return x;
}

float SamplePitchInRange(float pitchMin, float pitchMax, std::uint32_t rngSeed, std::uint64_t hitSeq) {
    if (pitchMax <= pitchMin + 1e-6f) {
        return pitchMin;
    }
    const std::uint32_t effectiveSeed = (rngSeed != 0u)
        ? rngSeed
        : (static_cast<std::uint32_t>(hitSeq) * 0x9E3779B9u + 0xA5A55A5Au);
    const std::uint32_t mixed = MixSeed32(effectiveSeed);
    const float t = static_cast<float>(mixed & 0x00FFFFFFu) / static_cast<float>(0x00FFFFFFu);
    const float sampled = pitchMin + t * (pitchMax - pitchMin);
    return std::clamp(sampled, pitchMin, pitchMax);
}

} // namespace

std::string NormalizeAliasKey(std::string_view alias) {
    std::size_t start = 0u;
    std::size_t end = alias.size();
    while (start < end && IsAsciiWhitespace(static_cast<unsigned char>(alias[start]))) {
        ++start;
    }
    while (end > start && IsAsciiWhitespace(static_cast<unsigned char>(alias[end - 1u]))) {
        --end;
    }

    const std::string_view trimmed = alias.substr(start, end - start);
    if (trimmed.empty() || trimmed.size() > kMaxAliasLen) {
        return {};
    }

    std::string out;
    out.reserve(trimmed.size());
    for (unsigned char c : trimmed) {
        if (c < 0x20u || c == 0x7Fu) {
            return {};
        }
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool ValidateAudioRelPath(std::string_view relAudioPath,
                          std::string& outNormalizedPath,
                          std::string* outReason) {
    outNormalizedPath.clear();

    if (relAudioPath.empty()) {
        if (outReason) *outReason = "empty audio path";
        return false;
    }
    if (relAudioPath.size() > kMaxRelPathLen) {
        if (outReason) *outReason = "audio path exceeds max length";
        return false;
    }
    if (relAudioPath[0] == '/' || relAudioPath[0] == '\\') {
        if (outReason) *outReason = "absolute or UNC path rejected";
        return false;
    }

    for (unsigned char ch : relAudioPath) {
        if (ch < 0x20u || ch == 0x7Fu) {
            if (outReason) *outReason = "control character rejected";
            return false;
        }
        if (ch == ':' || ch == '*' || ch == '?' || ch == '"' ||
            ch == '<' || ch == '>' || ch == '|') {
            if (outReason) *outReason = "forbidden path character rejected";
            return false;
        }
    }

    std::vector<std::string> segments;
    std::size_t pos = 0u;
    while (pos < relAudioPath.size()) {
        std::size_t sep = relAudioPath.find_first_of("/\\", pos);
        if (sep == std::string_view::npos) {
            sep = relAudioPath.size();
        }
        const std::string_view seg = relAudioPath.substr(pos, sep - pos);
        pos = (sep < relAudioPath.size()) ? (sep + 1u) : relAudioPath.size();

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
        segments.emplace_back(seg);
    }

    if (segments.empty()) {
        if (outReason) *outReason = "empty audio path";
        return false;
    }

    // Trailing slash check (e.g., "sound/test.wav/")
    if (relAudioPath.back() == '/' || relAudioPath.back() == '\\') {
        if (outReason) *outReason = "trailing path separator rejected";
        return false;
    }

    if (!IsAllowedAudioExtension(segments.back())) {
        if (outReason) *outReason = "audio extension not allowed (expected .wav, .ogg, .mp3, or .flac)";
        return false;
    }

    for (std::size_t i = 0u; i < segments.size(); ++i) {
        if (i > 0u) {
            outNormalizedPath.push_back('/');
        }
        outNormalizedPath.append(segments[i]);
    }
    return true;
}

bool SetOverride(std::string_view alias,
                 std::string_view relAudioPath,
                 float volScale,
                 float pitchMin,
                 float pitchMax,
                 bool is3d,
                 float minDist,
                 float maxDist,
                 std::string* outReason) {
    const std::string key = NormalizeAliasKey(alias);
    if (key.empty()) {
        if (outReason) *outReason = "invalid or empty sound alias";
        return false;
    }

    std::string normalizedPath;
    if (!ValidateAudioRelPath(relAudioPath, normalizedPath, outReason)) {
        return false;
    }

    const float clampedVol = std::clamp(SanitizeFloat(volScale, 1.0f), kMinVolumeScale, kMaxVolumeScale);
    const float clampedPitchMin = std::clamp(SanitizeFloat(pitchMin, 1.0f), kMinPitch, kMaxPitch);
    const float clampedPitchMax = std::clamp(SanitizeFloat(pitchMax, clampedPitchMin), clampedPitchMin, kMaxPitch);
    const float clampedMinDist = std::clamp(SanitizeFloat(minDist, kDefaultMinDist), 1.0f, 65536.0f);
    const float clampedMaxDist = std::clamp(
        SanitizeFloat(maxDist, kDefaultMaxDist),
        std::min(clampedMinDist + 1.0f, 65536.0f),
        65536.0f);

    std::unique_lock<std::shared_mutex> lock(g_mutex);
    auto it = g_overrides.find(key);
    if (it == g_overrides.end()) {
        if (g_overrides.size() >= kMaxOverrides) {
            if (outReason) *outReason = "sound override capacity reached";
            return false;
        }
        auto rec = std::make_unique<StoredOverride>();
        rec->alias_key = key;
        rec->rel_audio_path = std::move(normalizedPath);
        rec->vol_scale = clampedVol;
        rec->pitch_min = clampedPitchMin;
        rec->pitch_max = clampedPitchMax;
        rec->is_3d = is3d;
        rec->min_dist = clampedMinDist;
        rec->max_dist = clampedMaxDist;
        rec->hit_count.store(0u, std::memory_order_relaxed);
        g_overrides.emplace(key, std::move(rec));
        detail::g_active_count.store(static_cast<std::uint32_t>(g_overrides.size()), std::memory_order_release);
    } else {
        StoredOverride& rec = *it->second;
        rec.rel_audio_path = std::move(normalizedPath);
        rec.vol_scale = clampedVol;
        rec.pitch_min = clampedPitchMin;
        rec.pitch_max = clampedPitchMax;
        rec.is_3d = is3d;
        rec.min_dist = clampedMinDist;
        rec.max_dist = clampedMaxDist;
        rec.hit_count.store(0u, std::memory_order_relaxed);
    }
    return true;
}

bool ClearOverride(std::string_view alias) {
    if (!HasAnyOverrides()) {
        return false;
    }
    const std::string key = NormalizeAliasKey(alias);
    if (key.empty()) {
        return false;
    }

    std::unique_lock<std::shared_mutex> lock(g_mutex);
    const std::size_t erased = g_overrides.erase(key);
    if (erased > 0u) {
        detail::g_active_count.store(static_cast<std::uint32_t>(g_overrides.size()), std::memory_order_release);
        return true;
    }
    return false;
}

void ClearAll() {
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    g_overrides.clear();
    detail::g_active_count.store(0u, std::memory_order_release);
}

bool HasOverride(std::string_view alias) {
    if (!HasAnyOverrides()) {
        return false;
    }
    const std::string key = NormalizeAliasKey(alias);
    if (key.empty()) {
        return false;
    }
    std::shared_lock<std::shared_mutex> lock(g_mutex);
    return g_overrides.find(key) != g_overrides.end();
}

bool GetOverride(std::string_view alias, SoundOverrideEntry& out) {
    if (!HasAnyOverrides()) {
        return false;
    }
    const std::string key = NormalizeAliasKey(alias);
    if (key.empty()) {
        return false;
    }
    std::shared_lock<std::shared_mutex> lock(g_mutex);
    const auto it = g_overrides.find(key);
    if (it == g_overrides.end()) {
        return false;
    }
    const StoredOverride& rec = *it->second;
    out.alias_key = rec.alias_key;
    out.rel_audio_path = rec.rel_audio_path;
    out.vol_scale = rec.vol_scale;
    out.pitch_min = rec.pitch_min;
    out.pitch_max = rec.pitch_max;
    out.is_3d = rec.is_3d;
    out.min_dist = rec.min_dist;
    out.max_dist = rec.max_dist;
    out.hit_count = rec.hit_count.load(std::memory_order_relaxed);
    return true;
}

bool LookupAndSample(std::string_view alias,
                     SoundOverrideResolved& out,
                     std::uint32_t rngSeed) {
    if (!HasAnyOverrides()) {
        return false;
    }
    const std::string key = NormalizeAliasKey(alias);
    if (key.empty()) {
        return false;
    }

    std::shared_lock<std::shared_mutex> lock(g_mutex);
    const auto it = g_overrides.find(key);
    if (it == g_overrides.end()) {
        return false;
    }

    StoredOverride& rec = *it->second;
    const std::uint64_t newHits = rec.hit_count.fetch_add(1u, std::memory_order_relaxed) + 1u;
    g_total_hits.fetch_add(1u, std::memory_order_relaxed);

    out.alias_key = rec.alias_key;
    out.rel_audio_path = rec.rel_audio_path;
    out.vol_scale = rec.vol_scale;
    out.pitch = SamplePitchInRange(rec.pitch_min, rec.pitch_max, rngSeed, newHits);
    out.is_3d = rec.is_3d;
    out.min_dist = rec.min_dist;
    out.max_dist = rec.max_dist;
    out.hit_count = newHits;
    return true;
}

std::size_t Count() noexcept {
    return static_cast<std::size_t>(detail::g_active_count.load(std::memory_order_acquire));
}

std::uint64_t TotalHits() noexcept {
    return g_total_hits.load(std::memory_order_acquire);
}

void ResetOnMapShutdown() {
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    g_overrides.clear();
    detail::g_active_count.store(0u, std::memory_order_release);
    g_total_hits.store(0u, std::memory_order_release);
}

} // namespace se::sound_override
