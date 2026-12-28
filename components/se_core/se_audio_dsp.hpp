#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace se::audio {

inline constexpr std::uint32_t kDspDefaultSampleRate = 48000u;
inline constexpr std::size_t kMaxReverbZones = 32u;
inline constexpr std::size_t kMaxStemsPerGroup = 8u;
inline constexpr std::size_t kMaxMusicGroups = 8u;

// =========================================================================
// Biquad Filter (RBJ Audio EQ Cookbook, Stereo Direct Form II Transposed)
// =========================================================================

enum class FilterType : std::uint8_t {
    None = 0,
    LowPass = 1,
    HighPass = 2,
    BandPass = 3,
};

FilterType ParseFilterType(std::string_view typeStr) noexcept;

struct BiquadCoeffs {
    FilterType type = FilterType::None;
    float b0 = 1.0f;
    float b1 = 0.0f;
    float b2 = 0.0f;
    float a1 = 0.0f;
    float a2 = 0.0f;
};

BiquadCoeffs ComputeBiquadCoeffs(FilterType type, float cutoffHz, float q,
                                 std::uint32_t sampleRate = kDspDefaultSampleRate) noexcept;

class BiquadFilter {
public:
    BiquadFilter() noexcept = default;

    void SetParams(FilterType type, float cutoffHz, float q,
                   std::uint32_t sampleRate = kDspDefaultSampleRate) noexcept;
    void Clear() noexcept;
    void ResetState() noexcept;

    bool IsBypassed() const noexcept {
        return active_type_.load(std::memory_order_acquire) == 0u;
    }

    FilterType GetType() const noexcept {
        return static_cast<FilterType>(active_type_.load(std::memory_order_acquire));
    }

    // Zero-allocation, lock-free stereo processing (interleaved L, R)
    void ProcessStereo(float* interleavedStereo, std::size_t frameCount) noexcept;
    void ProcessSample(float& l, float& r) noexcept;

private:
    void SyncLocalCoeffs() noexcept;

    std::atomic<std::uint8_t> active_type_{0u};
    std::atomic<std::uint32_t> seq_{0u};
    std::atomic<std::uint32_t> clear_gen_{0u};
    std::atomic_flag writer_lock_ = ATOMIC_FLAG_INIT;

    std::atomic<float> shared_b0_{1.0f};
    std::atomic<float> shared_b1_{0.0f};
    std::atomic<float> shared_b2_{0.0f};
    std::atomic<float> shared_a1_{0.0f};
    std::atomic<float> shared_a2_{0.0f};

    // Audio-thread private state
    std::uint32_t local_seq_{0u};
    std::uint32_t local_clear_gen_{0u};
    BiquadCoeffs local_coeffs_{};
    float z1_l_{0.0f};
    float z2_l_{0.0f};
    float z1_r_{0.0f};
    float z2_r_{0.0f};
};

// =========================================================================
// Stereo Schroeder Reverb (4 Parallel Comb + 2 Series Allpass per Channel)
// Zero dynamic allocations on construction or Process().
// =========================================================================

class StereoReverb {
public:
    StereoReverb() noexcept;

    void SetParams(float wetMix, float roomSize, float damping) noexcept;
    void Clear() noexcept;
    void ResetImmediate() noexcept;

    bool IsBypassed() const noexcept {
        return wet_mix_.load(std::memory_order_acquire) <= 0.0001f;
    }

    float GetWetMix() const noexcept { return wet_mix_.load(std::memory_order_acquire); }
    float GetRoomSize() const noexcept { return room_size_.load(std::memory_order_acquire); }
    float GetDamping() const noexcept { return damping_.load(std::memory_order_acquire); }

    void ProcessStereo(float* interleavedStereo, std::size_t frameCount) noexcept;
    void ProcessStereoWithParams(float* interleavedStereo, std::size_t frameCount,
                                 float wetMix, float roomSize, float damping) noexcept;

private:
    static constexpr std::size_t kNumCombs = 4u;
    static constexpr std::size_t kNumAllpasses = 2u;
    static constexpr std::size_t kMaxCombLen = 1800u;
    static constexpr std::size_t kMaxAllpassLen = 640u;

    struct CombState {
        std::array<float, kMaxCombLen> buf{};
        std::size_t len = 1213u;
        std::size_t idx = 0u;
        float filter_store = 0.0f;
    };

    struct AllpassState {
        std::array<float, kMaxAllpassLen> buf{};
        std::size_t len = 241u;
        std::size_t idx = 0u;
    };

    void ClearDelayLines() noexcept;

    std::atomic<float> wet_mix_{0.0f};
    std::atomic<float> room_size_{0.5f};
    std::atomic<float> damping_{0.4f};
    std::atomic<bool> pending_clear_{false};

    std::array<CombState, kNumCombs> comb_l_{};
    std::array<CombState, kNumCombs> comb_r_{};
    std::array<AllpassState, kNumAllpasses> ap_l_{};
    std::array<AllpassState, kNumAllpasses> ap_r_{};
};

// =========================================================================
// Spatial Reverb Zone (AABB evaluated against listener pose)
// =========================================================================

struct ReverbZone {
    static constexpr std::size_t kMaxIdLen = 64u;

    bool active = false;
    char id[kMaxIdLen]{};
    float mins[3]{0.0f, 0.0f, 0.0f};
    float maxs[3]{0.0f, 0.0f, 0.0f};
    float wet = 0.0f;
    float room_size = 0.5f;
    float damping = 0.4f;

    void Set(std::string_view zoneId, const float boxMins[3], const float boxMaxs[3],
             float wetMix, float roomSize, float damp = 0.4f) noexcept;
    bool Contains(const float pos[3]) const noexcept;
};

bool EvaluateReverbZones(const ReverbZone* zones, std::size_t count,
                         const float listenerPos[3],
                         float& outWet, float& outRoomSize, float& outDamping) noexcept;

// =========================================================================
// Smooth Linear / Exponential Fade Envelope (Volume & Pitch)
// =========================================================================

enum class FadeCurve : std::uint8_t {
    Linear = 0,
    Exponential = 1,
};

struct FadeEnvelope {
    bool active = false;
    bool stop_at_end = false;
    FadeCurve curve = FadeCurve::Linear;
    float start_value = 1.0f;
    float target_value = 1.0f;
    std::uint64_t elapsed_frames = 0u;
    std::uint64_t total_frames = 0u;

    void Start(float currentValue, float targetValue, std::uint32_t durationMs,
               bool stopAtEnd = false, FadeCurve fadeCurve = FadeCurve::Linear,
               std::uint32_t sampleRate = kDspDefaultSampleRate) noexcept;
    void Cancel() noexcept;

    // Evaluates next single sample and advances by 1 frame.
    // Sets outTriggerStop = true if fade completed and stop_at_end is set.
    float StepSample(bool& outTriggerStop) noexcept;

    // Advances by frameCount samples, writes resulting value to currentValue,
    // returns true if fade completed and stop_at_end is set.
    bool Advance(std::size_t frameCount, float& currentValue) noexcept;

private:
    float EvaluateAtProgress(double t) const noexcept;
};

// =========================================================================
// Synchronized Multi-Stem Interactive Music Group
// =========================================================================

struct MusicStemSlot {
    std::uint32_t voice_handle = 0u;
    float volume = 1.0f;
    FadeEnvelope volume_fade{};
};

struct MusicStemGroup {
    bool active = false;
    std::uint32_t group_id = 0u;
    std::size_t stem_count = 0u;
    MusicStemSlot stems[kMaxStemsPerGroup]{};
    double shared_frame_pos = 0.0;
    float master_pitch = 1.0f;
    bool loop = true;

    bool Init(std::uint32_t groupId, const std::uint32_t* handles,
              std::size_t count, bool loopPlayback = true) noexcept;
    bool SetStemVolume(std::size_t stemIdx, float targetVol, std::uint32_t fadeMs,
                       std::uint32_t sampleRate = kDspDefaultSampleRate) noexcept;
    bool Crossfade(std::size_t activeStemIdx, std::uint32_t fadeMs,
                   std::uint32_t sampleRate = kDspDefaultSampleRate) noexcept;
    void Stop() noexcept;
    int FindStemIndexByHandle(std::uint32_t handle) const noexcept;
};

// =========================================================================
// Lock-Free Atomic Peak & RMS Level Meter
// =========================================================================

class LevelMeter {
public:
    void Reset() noexcept;
    void UpdateBlock(const float* interleavedStereo, std::size_t frameCount) noexcept;
    void UpdateFromStats(float blockPeak, double sumSq, std::size_t sampleCount) noexcept;

    float GetPeakLevel() const noexcept {
        return peak_.load(std::memory_order_acquire);
    }

    float GetRmsLevel() const noexcept {
        return rms_.load(std::memory_order_acquire);
    }

private:
    std::atomic<float> peak_{0.0f};
    std::atomic<float> rms_{0.0f};
};

} // namespace se::audio
