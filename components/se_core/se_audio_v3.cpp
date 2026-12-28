#include "se_audio_v3.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>

namespace se::audio_v3 {
namespace {

constexpr double kTwoPi = 6.28318530717958647692;
constexpr double kButterworthInvTwoQ = 0.70710678118654752440; // 1 / (2 * Q) for Q = 1/sqrt(2)
constexpr float kDenormalEps = 1e-24f;
constexpr float kAudioDezipperTauSec = 0.015f;
constexpr std::size_t kSubBlockFrames = 32u;

inline float ClampF(float v, float lo, float hi, float fallback) noexcept {
    if (!std::isfinite(v)) return fallback;
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

inline bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

inline float FlushDenormal(float v) noexcept {
    return (!std::isfinite(v) || std::fabs(v) < kDenormalEps) ? 0.0f : v;
}

inline float SanitizeSample(float v) noexcept {
    return std::isfinite(v) ? v : 0.0f;
}

inline float SmoothLogCutoff(float currentHz, float targetHz, float alpha) noexcept {
    const float diff = std::fabs(currentHz - targetHz);
    if (diff < 0.05f || alpha >= 0.9999f) {
        return targetHz;
    }
    const double curSafe = (currentHz > 20.0f) ? static_cast<double>(currentHz) : 20.0;
    const double tgtSafe = (targetHz > 20.0f) ? static_cast<double>(targetHz) : 20.0;
    const double logCur = std::log(curSafe);
    const double logTgt = std::log(tgtSafe);
    const float next = static_cast<float>(std::exp(logCur + (logTgt - logCur) * static_cast<double>(alpha)));
    if (!std::isfinite(next) || std::fabs(next - targetHz) < 0.05f) {
        return targetHz;
    }
    return next;
}

inline void ComputeRbjLowPass(float cutoffHz, std::uint32_t sampleRate,
                              float& b0, float& b1, float& b2,
                              float& a1, float& a2) noexcept {
    const float sr = static_cast<float>(sampleRate);
    const float safeCut = ClampF(cutoffHz, 20.0f, sr * 0.45f, kDefaultOccludedCutoffHz);
    const double w0 = (kTwoPi * static_cast<double>(safeCut)) / static_cast<double>(sr);
    const double cosW0 = std::cos(w0);
    const double sinW0 = std::sin(w0);
    const double alpha = sinW0 * kButterworthInvTwoQ;
    const double invA0 = 1.0 / (1.0 + alpha);
    const double oneMinusCos = 1.0 - cosW0;

    b0 = static_cast<float>((oneMinusCos * 0.5) * invA0);
    b1 = static_cast<float>(oneMinusCos * invA0);
    b2 = b0;
    a1 = static_cast<float>((-2.0 * cosW0) * invA0);
    a2 = static_cast<float>((1.0 - alpha) * invA0);
}

struct SpinLockGuard {
    explicit SpinLockGuard(std::atomic_flag& flag) noexcept : flag_(flag) {
        while (flag_.test_and_set(std::memory_order_acquire)) {
        }
    }
    ~SpinLockGuard() noexcept {
        flag_.clear(std::memory_order_release);
    }
    SpinLockGuard(const SpinLockGuard&) = delete;
    SpinLockGuard& operator=(const SpinLockGuard&) = delete;

private:
    std::atomic_flag& flag_;
};

struct VoiceV3Slot {
    // Incremented on game-thread claim/release/reset; audio thread detects changes
    // and resets its private biquad delay lines without taking any lock.
    std::atomic<std::uint32_t> generation{0u};

    // Shared atomic state written by game thread, read lock-free by audio thread & queries.
    std::atomic<bool> occlusion_enabled{false};
    std::atomic<bool> occluded{false};
    std::atomic<bool> listener_underwater{false};
    std::atomic<bool> voice_underwater{false};
    std::atomic<float> occluded_cutoff_hz{kDefaultOccludedCutoffHz};
    std::atomic<float> occluded_gain_scale{kDefaultOccludedGainScale};
    std::atomic<float> target_cutoff_hz{kOpenCutoffHz};
    std::atomic<float> target_gain_scale{1.0f};
    std::atomic<float> smoothed_cutoff_hz{kOpenCutoffHz};
    std::atomic<float> smoothed_gain_scale{1.0f};
    std::atomic<float> doppler_factor{0.0f};
    std::atomic<float> doppler_pitch{1.0f};
    std::atomic<float> radial_velocity{0.0f};
    std::atomic<float> base_pitch{1.0f};

    // Game-thread kinematics state (guarded by table config_lock_).
    bool has_voice_pos = false;
    bool has_prev_pos = false;
    float voice_pos[3]{0.0f, 0.0f, 0.0f};
    float prev_voice_pos[3]{0.0f, 0.0f, 0.0f};
    float prev_listener_pos[3]{0.0f, 0.0f, 0.0f};

    // Audio-thread private DSP state (ONLY accessed inside ProcessVoiceAudioBlock).
    std::uint32_t audio_generation = 0u;
    std::uint32_t audio_sample_rate = 0u;
    float audio_cutoff_hz = kOpenCutoffHz;
    float audio_coeff_cutoff_hz = kOpenCutoffHz;
    float audio_gain_scale = 1.0f;
    float b0 = 1.0f;
    float b1 = 0.0f;
    float b2 = 0.0f;
    float a1 = 0.0f;
    float a2 = 0.0f;
    float z1_l = 0.0f;
    float z2_l = 0.0f;
    float z1_r = 0.0f;
    float z2_r = 0.0f;

    void ResetSharedAndGameStateLocked() noexcept {
        occlusion_enabled.store(false, std::memory_order_relaxed);
        occluded.store(false, std::memory_order_relaxed);
        listener_underwater.store(false, std::memory_order_relaxed);
        voice_underwater.store(false, std::memory_order_relaxed);
        occluded_cutoff_hz.store(kDefaultOccludedCutoffHz, std::memory_order_relaxed);
        occluded_gain_scale.store(kDefaultOccludedGainScale, std::memory_order_relaxed);
        target_cutoff_hz.store(kOpenCutoffHz, std::memory_order_relaxed);
        target_gain_scale.store(1.0f, std::memory_order_relaxed);
        smoothed_cutoff_hz.store(kOpenCutoffHz, std::memory_order_relaxed);
        smoothed_gain_scale.store(1.0f, std::memory_order_relaxed);
        doppler_factor.store(0.0f, std::memory_order_relaxed);
        doppler_pitch.store(1.0f, std::memory_order_relaxed);
        radial_velocity.store(0.0f, std::memory_order_relaxed);
        base_pitch.store(1.0f, std::memory_order_relaxed);

        has_voice_pos = false;
        has_prev_pos = false;
        voice_pos[0] = voice_pos[1] = voice_pos[2] = 0.0f;
        prev_voice_pos[0] = prev_voice_pos[1] = prev_voice_pos[2] = 0.0f;
        prev_listener_pos[0] = prev_listener_pos[1] = prev_listener_pos[2] = 0.0f;

        generation.fetch_add(1u, std::memory_order_release);
    }
};

struct AudioV3Table {
    std::atomic<std::uint32_t> active_count{0u};
    std::atomic<bool> inline_dsp_mode{false};
    std::atomic_flag config_lock = ATOMIC_FLAG_INIT;

    // Contiguous handle array for fast cache-friendly lock-free scans on the audio thread.
    std::array<std::atomic<std::uint32_t>, kMaxAudioV3Slots> handles{};
    std::array<VoiceV3Slot, kMaxAudioV3Slots> slots{};

    AudioV3Table() noexcept {
        for (auto& h : handles) {
            h.store(0u, std::memory_order_relaxed);
        }
    }

    int FindSlotLockFree(std::uint32_t handle) const noexcept {
        if (handle == 0u) return -1;
        for (std::size_t i = 0u; i < kMaxAudioV3Slots; ++i) {
            if (handles[i].load(std::memory_order_acquire) == handle) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    int FindOrAllocSlotLocked(std::uint32_t handle) noexcept {
        if (handle == 0u) return -1;
        int freeIdx = -1;
        for (std::size_t i = 0u; i < kMaxAudioV3Slots; ++i) {
            const std::uint32_t cur = handles[i].load(std::memory_order_relaxed);
            if (cur == handle) {
                return static_cast<int>(i);
            }
            if (cur == 0u && freeIdx < 0) {
                freeIdx = static_cast<int>(i);
            }
        }
        if (freeIdx < 0) {
            return -1;
        }
        slots[static_cast<std::size_t>(freeIdx)].ResetSharedAndGameStateLocked();
        handles[static_cast<std::size_t>(freeIdx)].store(handle, std::memory_order_release);
        active_count.fetch_add(1u, std::memory_order_release);
        return freeIdx;
    }

    void ReleaseSlotLocked(std::size_t idx) noexcept {
        if (idx >= kMaxAudioV3Slots) return;
        if (handles[idx].load(std::memory_order_relaxed) == 0u) return;
        handles[idx].store(0u, std::memory_order_release);
        slots[idx].ResetSharedAndGameStateLocked();
        const std::uint32_t prev = active_count.load(std::memory_order_relaxed);
        if (prev > 0u) {
            active_count.store(prev - 1u, std::memory_order_release);
        }
    }
};

AudioV3Table& Table() noexcept {
    static AudioV3Table instance;
    return instance;
}

} // namespace

bool HasActiveVoices() noexcept {
    return Table().active_count.load(std::memory_order_acquire) != 0u;
}

std::uint32_t ActiveVoiceCount() noexcept {
    return Table().active_count.load(std::memory_order_acquire);
}

bool SetOcclusion(std::uint32_t handle, bool enabled,
                  float occludedCutoffHz, float occludedGainScale) noexcept {
    if (handle == 0u) return false;

    const float safeCutoff = ClampF(occludedCutoffHz, kMinOccludedCutoffHz,
                                    kMaxOccludedCutoffHz, kDefaultOccludedCutoffHz);
    const float safeGain = ClampF(occludedGainScale, kMinOccludedGainScale,
                                  1.0f, kDefaultOccludedGainScale);

    auto& tbl = Table();
    SpinLockGuard lock(tbl.config_lock);

    if (!enabled) {
        const int idx = tbl.FindSlotLockFree(handle);
        if (idx >= 0) {
            auto& slot = tbl.slots[static_cast<std::size_t>(idx)];
            slot.occlusion_enabled.store(false, std::memory_order_release);
            slot.occluded.store(false, std::memory_order_relaxed);
            slot.listener_underwater.store(false, std::memory_order_relaxed);
            slot.voice_underwater.store(false, std::memory_order_relaxed);
            slot.target_cutoff_hz.store(kOpenCutoffHz, std::memory_order_relaxed);
            slot.target_gain_scale.store(1.0f, std::memory_order_relaxed);
            slot.smoothed_cutoff_hz.store(kOpenCutoffHz, std::memory_order_release);
            slot.smoothed_gain_scale.store(1.0f, std::memory_order_release);
            if (slot.doppler_factor.load(std::memory_order_relaxed) <= 0.0f) {
                tbl.ReleaseSlotLocked(static_cast<std::size_t>(idx));
            }
        }
        return true;
    }

    const int idx = tbl.FindOrAllocSlotLocked(handle);
    if (idx < 0) return false;

    auto& slot = tbl.slots[static_cast<std::size_t>(idx)];
    slot.occluded_cutoff_hz.store(safeCutoff, std::memory_order_relaxed);
    slot.occluded_gain_scale.store(safeGain, std::memory_order_relaxed);
    slot.occlusion_enabled.store(true, std::memory_order_release);
    return true;
}

bool SetDoppler(std::uint32_t handle, float factor) noexcept {
    if (handle == 0u) return false;

    const float safeFactor = ClampF(factor, 0.0f, kMaxDopplerFactor, 0.0f);
    auto& tbl = Table();
    SpinLockGuard lock(tbl.config_lock);

    if (safeFactor <= 0.0f) {
        const int idx = tbl.FindSlotLockFree(handle);
        if (idx >= 0) {
            auto& slot = tbl.slots[static_cast<std::size_t>(idx)];
            slot.doppler_factor.store(0.0f, std::memory_order_release);
            slot.doppler_pitch.store(1.0f, std::memory_order_release);
            slot.radial_velocity.store(0.0f, std::memory_order_relaxed);
            if (!slot.occlusion_enabled.load(std::memory_order_relaxed)) {
                tbl.ReleaseSlotLocked(static_cast<std::size_t>(idx));
            }
        }
        return true;
    }

    const int idx = tbl.FindOrAllocSlotLocked(handle);
    if (idx < 0) return false;

    auto& slot = tbl.slots[static_cast<std::size_t>(idx)];
    slot.doppler_factor.store(safeFactor, std::memory_order_release);
    return true;
}

bool SetVoicePosition(std::uint32_t handle, const float pos[3]) noexcept {
    if (handle == 0u || !IsFiniteVec3(pos)) return false;
    auto& tbl = Table();
    if (tbl.active_count.load(std::memory_order_acquire) == 0u) return false;

    SpinLockGuard lock(tbl.config_lock);
    const int idx = tbl.FindSlotLockFree(handle);
    if (idx < 0) return false;

    auto& slot = tbl.slots[static_cast<std::size_t>(idx)];
    slot.voice_pos[0] = pos[0];
    slot.voice_pos[1] = pos[1];
    slot.voice_pos[2] = pos[2];
    slot.has_voice_pos = true;
    return true;
}

bool TryGetVoicePosition(std::uint32_t handle, float outPos[3]) noexcept {
    if (handle == 0u || !outPos) return false;
    auto& tbl = Table();
    if (tbl.active_count.load(std::memory_order_acquire) == 0u) return false;

    SpinLockGuard lock(tbl.config_lock);
    const int idx = tbl.FindSlotLockFree(handle);
    if (idx < 0) return false;

    const auto& slot = tbl.slots[static_cast<std::size_t>(idx)];
    if (!slot.has_voice_pos) return false;
    outPos[0] = slot.voice_pos[0];
    outPos[1] = slot.voice_pos[1];
    outPos[2] = slot.voice_pos[2];
    return true;
}

bool SetVoiceBasePitch(std::uint32_t handle, float basePitch) noexcept {
    if (handle == 0u) return false;
    auto& tbl = Table();
    if (tbl.active_count.load(std::memory_order_acquire) == 0u) return false;

    SpinLockGuard lock(tbl.config_lock);
    const int idx = tbl.FindSlotLockFree(handle);
    if (idx < 0) return false;
    const float safePitch = ClampF(basePitch, 0.1f, 4.0f, 1.0f);
    tbl.slots[static_cast<std::size_t>(idx)].base_pitch.store(safePitch, std::memory_order_release);
    return true;
}

float GetVoiceBasePitch(std::uint32_t handle) noexcept {
    if (handle == 0u) return 1.0f;
    auto& tbl = Table();
    if (tbl.active_count.load(std::memory_order_acquire) == 0u) return 1.0f;

    const int idx = tbl.FindSlotLockFree(handle);
    if (idx < 0) return 1.0f;
    return tbl.slots[static_cast<std::size_t>(idx)].base_pitch.load(std::memory_order_acquire);
}

std::size_t GetActiveHandles(std::uint32_t* outHandles, std::size_t maxHandles) noexcept {
    if (!outHandles || maxHandles == 0u) return 0u;
    auto& tbl = Table();
    if (tbl.active_count.load(std::memory_order_acquire) == 0u) return 0u;

    std::size_t count = 0u;
    for (std::size_t i = 0u; i < kMaxAudioV3Slots && count < maxHandles; ++i) {
        const std::uint32_t h = tbl.handles[i].load(std::memory_order_acquire);
        if (h != 0u) {
            outHandles[count++] = h;
        }
    }
    return count;
}

bool UpdateVoiceGeometry(std::uint32_t handle,
                         const float voicePos[3],
                         const float listenerPos[3],
                         bool listenerUnderwater,
                         bool voiceUnderwater,
                         bool lineOfSightBlocked,
                         float dtSec) noexcept {
    if (handle == 0u || !IsFiniteVec3(voicePos) || !IsFiniteVec3(listenerPos)) {
        return false;
    }

    auto& tbl = Table();
    if (tbl.active_count.load(std::memory_order_acquire) == 0u) {
        return false;
    }

    const float safeDt = ClampF(dtSec, 0.0f, 0.5f, 0.0f);

    SpinLockGuard lock(tbl.config_lock);
    const int idx = tbl.FindSlotLockFree(handle);
    if (idx < 0) return false;

    auto& slot = tbl.slots[static_cast<std::size_t>(idx)];
    slot.voice_pos[0] = voicePos[0];
    slot.voice_pos[1] = voicePos[1];
    slot.voice_pos[2] = voicePos[2];
    slot.has_voice_pos = true;

    // 1. Wall and underwater occlusion ramping (exponential tau ~ 80ms)
    if (slot.occlusion_enabled.load(std::memory_order_relaxed)) {
        const bool anyUnderwater = listenerUnderwater || voiceUnderwater;
        const bool isOccluded = anyUnderwater || lineOfSightBlocked;
        const float occCutoff = slot.occluded_cutoff_hz.load(std::memory_order_relaxed);
        const float occGain = slot.occluded_gain_scale.load(std::memory_order_relaxed);

        float tgtCutoff = kOpenCutoffHz;
        float tgtGain = 1.0f;
        if (anyUnderwater) {
            tgtCutoff = (occCutoff < kUnderwaterCutoffHz) ? occCutoff : kUnderwaterCutoffHz;
            tgtGain = occGain;
        } else if (lineOfSightBlocked) {
            tgtCutoff = occCutoff;
            tgtGain = occGain;
        }

        float curCutoff = slot.smoothed_cutoff_hz.load(std::memory_order_relaxed);
        float curGain = slot.smoothed_gain_scale.load(std::memory_order_relaxed);
        if (safeDt > 0.0f) {
            const float alpha = 1.0f - std::exp(-safeDt / kOcclusionTauSec);
            curCutoff = SmoothLogCutoff(curCutoff, tgtCutoff, alpha);
            curGain = curGain + (tgtGain - curGain) * alpha;
            if (std::fabs(curGain - tgtGain) < 1e-5f) {
                curGain = tgtGain;
            }
        }

        slot.occluded.store(isOccluded, std::memory_order_relaxed);
        slot.listener_underwater.store(listenerUnderwater, std::memory_order_relaxed);
        slot.voice_underwater.store(voiceUnderwater, std::memory_order_relaxed);
        slot.target_cutoff_hz.store(tgtCutoff, std::memory_order_relaxed);
        slot.target_gain_scale.store(tgtGain, std::memory_order_relaxed);
        slot.smoothed_cutoff_hz.store(curCutoff, std::memory_order_release);
        slot.smoothed_gain_scale.store(curGain, std::memory_order_release);
    }

    // 2. Real-time Doppler pitch shift from smoothed radial relative velocity
    const float dopplerFactor = slot.doppler_factor.load(std::memory_order_relaxed);
    if (!slot.has_prev_pos) {
        slot.prev_voice_pos[0] = voicePos[0];
        slot.prev_voice_pos[1] = voicePos[1];
        slot.prev_voice_pos[2] = voicePos[2];
        slot.prev_listener_pos[0] = listenerPos[0];
        slot.prev_listener_pos[1] = listenerPos[1];
        slot.prev_listener_pos[2] = listenerPos[2];
        slot.has_prev_pos = true;
        slot.radial_velocity.store(0.0f, std::memory_order_relaxed);
        slot.doppler_pitch.store(1.0f, std::memory_order_release);
    } else if (safeDt > 1e-5f) {
        const float invDt = 1.0f / safeDt;
        const float vvx = (voicePos[0] - slot.prev_voice_pos[0]) * invDt;
        const float vvy = (voicePos[1] - slot.prev_voice_pos[1]) * invDt;
        const float vvz = (voicePos[2] - slot.prev_voice_pos[2]) * invDt;

        const float lvx = (listenerPos[0] - slot.prev_listener_pos[0]) * invDt;
        const float lvy = (listenerPos[1] - slot.prev_listener_pos[1]) * invDt;
        const float lvz = (listenerPos[2] - slot.prev_listener_pos[2]) * invDt;

        slot.prev_voice_pos[0] = voicePos[0];
        slot.prev_voice_pos[1] = voicePos[1];
        slot.prev_voice_pos[2] = voicePos[2];
        slot.prev_listener_pos[0] = listenerPos[0];
        slot.prev_listener_pos[1] = listenerPos[1];
        slot.prev_listener_pos[2] = listenerPos[2];

        const float voiceSpeedSq = vvx * vvx + vvy * vvy + vvz * vvz;
        const float listenerSpeedSq = lvx * lvx + lvy * lvy + lvz * lvz;
        constexpr float kTeleportSpeedSq =
            kTeleportSpeedThresholdUnitsPerSec * kTeleportSpeedThresholdUnitsPerSec;
        const bool teleported = (voiceSpeedSq > kTeleportSpeedSq) || (listenerSpeedSq > kTeleportSpeedSq);

        const float dx = voicePos[0] - listenerPos[0];
        const float dy = voicePos[1] - listenerPos[1];
        const float dz = voicePos[2] - listenerPos[2];
        const float distSq = dx * dx + dy * dy + dz * dz;

        float rawVRel = 0.0f;
        if (!teleported && std::isfinite(distSq) && distSq > 1e-6f) {
            const float invDist = 1.0f / std::sqrt(distSq);
            const float relVx = vvx - lvx;
            const float relVy = vvy - lvy;
            const float relVz = vvz - lvz;
            rawVRel = (relVx * dx + relVy * dy + relVz * dz) * invDist;
            rawVRel = ClampF(rawVRel,
                             -2.0f * kSpeedOfSoundUnitsPerSec,
                              2.0f * kSpeedOfSoundUnitsPerSec,
                              0.0f);
        }

        float curVRel = slot.radial_velocity.load(std::memory_order_relaxed);
        const float alphaV = 1.0f - std::exp(-safeDt / kDopplerTauSec);
        curVRel = curVRel + (rawVRel - curVRel) * alphaV;
        if (std::fabs(curVRel) < 1e-3f && rawVRel == 0.0f) {
            curVRel = 0.0f;
        }
        slot.radial_velocity.store(curVRel, std::memory_order_relaxed);

        if (dopplerFactor > 0.0f) {
            const float denom = kSpeedOfSoundUnitsPerSec + dopplerFactor * curVRel;
            float tgtPitch = (denom <= 1e-3f)
                ? kDopplerMaxPitch
                : (kSpeedOfSoundUnitsPerSec / denom);
            tgtPitch = ClampF(tgtPitch, kDopplerMinPitch, kDopplerMaxPitch, 1.0f);

            float curPitch = slot.doppler_pitch.load(std::memory_order_relaxed);
            const float maxDelta = kDopplerMaxPitchSlewPerSec * safeDt;
            const float diff = tgtPitch - curPitch;
            if (diff > maxDelta) {
                curPitch += maxDelta;
            } else if (diff < -maxDelta) {
                curPitch -= maxDelta;
            } else {
                curPitch = tgtPitch;
            }
            curPitch = ClampF(curPitch, kDopplerMinPitch, kDopplerMaxPitch, 1.0f);
            slot.doppler_pitch.store(curPitch, std::memory_order_release);
        } else {
            slot.doppler_pitch.store(1.0f, std::memory_order_release);
        }
    }

    return true;
}

void ProcessVoiceAudioBlock(std::uint32_t handle,
                            float* interleavedStereo,
                            std::size_t frames,
                            std::uint32_t sampleRate) noexcept {
    if (!interleavedStereo || frames == 0u || handle == 0u) return;

    auto& tbl = Table();
    if (tbl.active_count.load(std::memory_order_acquire) == 0u) {
        return;
    }

    const int idx = tbl.FindSlotLockFree(handle);
    if (idx < 0) return;

    auto& slot = tbl.slots[static_cast<std::size_t>(idx)];
    if (!slot.occlusion_enabled.load(std::memory_order_acquire)) {
        return;
    }

    const std::uint32_t sr = (sampleRate == 0u) ? kDefaultSampleRate : sampleRate;
    const std::uint32_t gen = slot.generation.load(std::memory_order_acquire);
    const float desiredCutoff = ClampF(slot.smoothed_cutoff_hz.load(std::memory_order_acquire),
                                       20.0f, kOpenCutoffHz, kOpenCutoffHz);
    const float desiredGain = ClampF(slot.smoothed_gain_scale.load(std::memory_order_acquire),
                                     0.0f, 1.0f, 1.0f);

    if (slot.audio_generation != gen) {
        slot.audio_generation = gen;
        slot.audio_sample_rate = 0u;
        slot.audio_cutoff_hz = desiredCutoff;
        slot.audio_coeff_cutoff_hz = 0.0f;
        slot.audio_gain_scale = desiredGain;
        slot.z1_l = 0.0f;
        slot.z2_l = 0.0f;
        slot.z1_r = 0.0f;
        slot.z2_r = 0.0f;
    }

    // Fast-path bypass when completely unoccluded and settled at unity gain.
    if (desiredCutoff >= (kOpenCutoffHz - 10.0f) &&
        slot.audio_cutoff_hz >= (kOpenCutoffHz - 10.0f) &&
        std::fabs(desiredGain - 1.0f) < 1e-4f &&
        std::fabs(slot.audio_gain_scale - 1.0f) < 1e-4f) {
        slot.z1_l = 0.0f;
        slot.z2_l = 0.0f;
        slot.z1_r = 0.0f;
        slot.z2_r = 0.0f;
        return;
    }

    const float invSr = 1.0f / static_cast<float>(sr);
    float curCut = slot.audio_cutoff_hz;
    float curGain = slot.audio_gain_scale;
    float z1L = slot.z1_l;
    float z2L = slot.z2_l;
    float z1R = slot.z1_r;
    float z2R = slot.z2_r;

    std::size_t pos = 0u;
    while (pos < frames) {
        const std::size_t sub = std::min<std::size_t>(kSubBlockFrames, frames - pos);
        const float subSec = static_cast<float>(sub) * invSr;
        const float alphaSub = 1.0f - std::exp(-subSec / kAudioDezipperTauSec);

        curCut = SmoothLogCutoff(curCut, desiredCutoff, alphaSub);
        float nextGain = curGain + (desiredGain - curGain) * alphaSub;
        if (std::fabs(nextGain - desiredGain) < 1e-5f) {
            nextGain = desiredGain;
        }
        const float gainStep = (nextGain - curGain) / static_cast<float>(sub);

        const bool filterActive = (curCut < (kOpenCutoffHz - 10.0f));
        if (filterActive) {
            if (slot.audio_sample_rate != sr || std::fabs(curCut - slot.audio_coeff_cutoff_hz) > 0.25f) {
                ComputeRbjLowPass(curCut, sr, slot.b0, slot.b1, slot.b2, slot.a1, slot.a2);
                slot.audio_coeff_cutoff_hz = curCut;
                slot.audio_sample_rate = sr;
            }

            const float b0 = slot.b0;
            const float b1 = slot.b1;
            const float b2 = slot.b2;
            const float a1 = slot.a1;
            const float a2 = slot.a2;

            float g = curGain;
            for (std::size_t i = 0u; i < sub; ++i) {
                const std::size_t sIdx = (pos + i) * 2u;

                const float inL = SanitizeSample(interleavedStereo[sIdx]);
                float outL = b0 * inL + z1L;
                if (!std::isfinite(outL)) outL = 0.0f;
                z1L = FlushDenormal(b1 * inL - a1 * outL + z2L);
                z2L = FlushDenormal(b2 * inL - a2 * outL);
                const float scaledL = outL * g;
                interleavedStereo[sIdx] = std::isfinite(scaledL) ? scaledL : 0.0f;

                const float inR = SanitizeSample(interleavedStereo[sIdx + 1u]);
                float outR = b0 * inR + z1R;
                if (!std::isfinite(outR)) outR = 0.0f;
                z1R = FlushDenormal(b1 * inR - a1 * outR + z2R);
                z2R = FlushDenormal(b2 * inR - a2 * outR);
                const float scaledR = outR * g;
                interleavedStereo[sIdx + 1u] = std::isfinite(scaledR) ? scaledR : 0.0f;

                g += gainStep;
            }
        } else {
            z1L = 0.0f;
            z2L = 0.0f;
            z1R = 0.0f;
            z2R = 0.0f;
            if (std::fabs(curGain - 1.0f) > 1e-5f || std::fabs(nextGain - 1.0f) > 1e-5f) {
                float g = curGain;
                for (std::size_t i = 0u; i < sub; ++i) {
                    const std::size_t sIdx = (pos + i) * 2u;
                    const float scaledL = SanitizeSample(interleavedStereo[sIdx]) * g;
                    const float scaledR = SanitizeSample(interleavedStereo[sIdx + 1u]) * g;
                    interleavedStereo[sIdx] = std::isfinite(scaledL) ? scaledL : 0.0f;
                    interleavedStereo[sIdx + 1u] = std::isfinite(scaledR) ? scaledR : 0.0f;
                    g += gainStep;
                }
            }
        }

        curGain = nextGain;
        pos += sub;
    }

    slot.audio_cutoff_hz = curCut;
    slot.audio_gain_scale = curGain;
    slot.z1_l = z1L;
    slot.z2_l = z2L;
    slot.z1_r = z1R;
    slot.z2_r = z2R;
}

bool GetVoiceEffectiveParams(std::uint32_t handle, VoiceV3Snapshot& out) noexcept {
    out = VoiceV3Snapshot{};
    out.handle = handle;
    if (handle == 0u) return false;

    auto& tbl = Table();
    if (tbl.active_count.load(std::memory_order_acquire) == 0u) {
        return false;
    }

    const int idx = tbl.FindSlotLockFree(handle);
    if (idx < 0) return false;

    const auto& slot = tbl.slots[static_cast<std::size_t>(idx)];
    out.active = true;
    out.occlusion_enabled = slot.occlusion_enabled.load(std::memory_order_acquire);
    out.occluded = slot.occluded.load(std::memory_order_acquire);
    out.listener_underwater = slot.listener_underwater.load(std::memory_order_acquire);
    out.voice_underwater = slot.voice_underwater.load(std::memory_order_acquire);
    out.occluded_cutoff_hz = slot.occluded_cutoff_hz.load(std::memory_order_relaxed);
    out.occluded_gain_scale = slot.occluded_gain_scale.load(std::memory_order_relaxed);
    out.cutoff_hz = slot.smoothed_cutoff_hz.load(std::memory_order_acquire);
    out.gain_scale = slot.smoothed_gain_scale.load(std::memory_order_acquire);
    out.doppler_factor = slot.doppler_factor.load(std::memory_order_acquire);
    out.doppler_pitch = slot.doppler_pitch.load(std::memory_order_acquire);
    out.radial_velocity = slot.radial_velocity.load(std::memory_order_acquire);
    return true;
}

void SetInlineDspMode(bool enabled) noexcept {
    Table().inline_dsp_mode.store(enabled, std::memory_order_release);
}

bool IsInlineDspMode() noexcept {
    return Table().inline_dsp_mode.load(std::memory_order_acquire);
}

void ClearVoice(std::uint32_t handle) noexcept {
    if (handle == 0u) return;
    auto& tbl = Table();
    SpinLockGuard lock(tbl.config_lock);
    const int idx = tbl.FindSlotLockFree(handle);
    if (idx >= 0) {
        tbl.ReleaseSlotLocked(static_cast<std::size_t>(idx));
    }
}

void ResetAll() noexcept {
    auto& tbl = Table();
    SpinLockGuard lock(tbl.config_lock);
    for (std::size_t i = 0u; i < kMaxAudioV3Slots; ++i) {
        tbl.handles[i].store(0u, std::memory_order_release);
        tbl.slots[i].ResetSharedAndGameStateLocked();
    }
    tbl.active_count.store(0u, std::memory_order_release);
}

} // namespace se::audio_v3
