#pragma once

#include <cstddef>
#include <cstdint>

namespace se::audio_v3 {

inline constexpr std::size_t kMaxAudioV3Slots = 64u;
inline constexpr std::uint32_t kDefaultSampleRate = 48000u;

inline constexpr float kOpenCutoffHz = 20000.0f;
inline constexpr float kMinOccludedCutoffHz = 80.0f;
inline constexpr float kMaxOccludedCutoffHz = 18000.0f;
inline constexpr float kDefaultOccludedCutoffHz = 850.0f;
inline constexpr float kUnderwaterCutoffHz = 550.0f;

inline constexpr float kMinOccludedGainScale = 0.05f;
inline constexpr float kDefaultOccludedGainScale = 0.45f;

// Speed of sound in BO1 world units/sec (~343 m/s * 39.3700787 units/m).
inline constexpr float kSpeedOfSoundUnitsPerSec = 13504.0f;
inline constexpr float kMaxDopplerFactor = 4.0f;
inline constexpr float kDopplerMinPitch = 0.5f;
inline constexpr float kDopplerMaxPitch = 2.0f;

// Smooth exponential ramping time constants and teleport protection.
inline constexpr float kOcclusionTauSec = 0.080f;
inline constexpr float kDopplerTauSec = 0.050f;
inline constexpr float kDopplerMaxPitchSlewPerSec = 4.0f;
inline constexpr float kTeleportSpeedThresholdUnitsPerSec = 50000.0f;

struct VoiceV3Snapshot {
    std::uint32_t handle = 0u;
    bool active = false;
    bool occlusion_enabled = false;
    bool occluded = false;
    bool listener_underwater = false;
    bool voice_underwater = false;
    float occluded_cutoff_hz = kDefaultOccludedCutoffHz;
    float occluded_gain_scale = kDefaultOccludedGainScale;
    float cutoff_hz = kOpenCutoffHz;
    float gain_scale = 1.0f;
    float doppler_factor = 0.0f;
    float doppler_pitch = 1.0f;
    float radial_velocity = 0.0f;
};

// Lock-free atomic fast-path: returns false in a single acquire load when no voice
// has occlusion or Doppler enabled (zero overhead on vanilla/legacy mods).
bool HasActiveVoices() noexcept;
std::uint32_t ActiveVoiceCount() noexcept;

// Configures automatic wall/water occlusion for a voice handle.
// Disabling occlusion when doppler_factor == 0 releases the slot cleanly.
bool SetOcclusion(std::uint32_t handle, bool enabled,
                  float occludedCutoffHz = kDefaultOccludedCutoffHz,
                  float occludedGainScale = kDefaultOccludedGainScale) noexcept;

// Configures real-time Doppler pitch shift factor (clamped to [0.0, 4.0]; 0 = off).
// Setting factor == 0 when occlusion is disabled releases the slot cleanly.
bool SetDoppler(std::uint32_t handle, float factor) noexcept;

// Optional game-thread metadata helpers so bridge frame ticks can read tracked 3D
// positions and base pitch without heap allocation.
bool SetVoicePosition(std::uint32_t handle, const float pos[3]) noexcept;
bool TryGetVoicePosition(std::uint32_t handle, float outPos[3]) noexcept;
bool SetVoiceBasePitch(std::uint32_t handle, float basePitch) noexcept;
float GetVoiceBasePitch(std::uint32_t handle) noexcept;

// Copies currently active v3 voice handles into a caller-provided fixed array.
std::size_t GetActiveHandles(std::uint32_t* outHandles, std::size_t maxHandles) noexcept;

// Game-thread geometry and velocity update: smoothly ramps cutoff/gain (tau ~ 80ms)
// and computes slew-limited Doppler pitch from smoothed radial relative velocity.
bool UpdateVoiceGeometry(std::uint32_t handle,
                         const float voicePos[3],
                         const float listenerPos[3],
                         bool listenerUnderwater,
                         bool voiceUnderwater,
                         bool lineOfSightBlocked,
                         float dtSec) noexcept;

// Audio-thread zero-allocation, lock-free processor: applies inline fixed-state
// 2nd-order RBJ Butterworth LPF and click-free gain smoothing directly in-place.
void ProcessVoiceAudioBlock(std::uint32_t handle,
                            float* interleavedStereo,
                            std::size_t frames,
                            std::uint32_t sampleRate = kDefaultSampleRate) noexcept;

// Lock-free snapshot read of effective parameters for a voice.
// Always initializes `out` to clean unoccluded/unity defaults; returns true if tracked.
bool GetVoiceEffectiveParams(std::uint32_t handle, VoiceV3Snapshot& out) noexcept;

// Inline DSP coordination flag: when AudioEngine::MixChunkLocked invokes
// ProcessVoiceAudioBlock directly on the audio thread, set this true so the
// game-frame bridge avoids applying a redundant AudioEngine v2 LPF filter.
void SetInlineDspMode(bool enabled) noexcept;
bool IsInlineDspMode() noexcept;

// Releases a single voice slot or resets the entire slot table (map shutdown / restart).
void ClearVoice(std::uint32_t handle) noexcept;
void ResetAll() noexcept;

} // namespace se::audio_v3
