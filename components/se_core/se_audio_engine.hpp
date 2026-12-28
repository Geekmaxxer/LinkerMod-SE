#pragma once

#include "se_audio_dsp.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace se::audio {

inline constexpr std::uint32_t kSampleRate = 48000u;
inline constexpr std::size_t kMaxVoices = 32u;
inline constexpr std::size_t kMixChunkFrames = 2048u;

struct DecodedPcm {
    std::uint32_t sample_rate = kSampleRate;
    std::vector<float> stereo_samples; // interleaved L, R in [-1.0, 1.0]

    std::size_t FrameCount() const { return stereo_samples.size() / 2u; }
    std::uint32_t DurationMs() const {
        if (sample_rate == 0u) return 0u;
        return static_cast<std::uint32_t>((FrameCount() * 1000ull) / sample_rate);
    }
};

struct ListenerPose {
    float origin[3]{0.0f, 0.0f, 0.0f};
    float forward[3]{1.0f, 0.0f, 0.0f};
    float left[3]{0.0f, 1.0f, 0.0f};
    float up[3]{0.0f, 0.0f, 1.0f};
    bool valid = false;
};

// Pure C++20 RIFF/WAVE decoder (PCM 8/16/24/32-bit and IEEE float32, mono/stereo),
// automatically resampled to 48000 Hz stereo float32.
bool DecodeWavFromBytes(const std::uint8_t* data, std::size_t size,
                        DecodedPcm& outPcm, std::string& outErr);

// Portable built-in Ogg Vorbis decoder (stb_vorbis, zero OS codec dependencies),
// automatically resampled to 48000 Hz stereo float32.
bool DecodeOggVorbisFromBytes(const std::uint8_t* data, std::size_t size,
                              DecodedPcm& outPcm, std::string& outErr);

// Loads WAV directly via pure C++ decoder, Ogg Vorbis via built-in stb_vorbis,
// or falls back to Windows Media Foundation (dynamic mfplat.dll / mfreadwrite.dll)
// on Windows builds for MP3/FLAC/AAC/WMA.
bool DecodeAudioFile(const std::filesystem::path& path,
                     DecodedPcm& outPcm, std::string& outErr);

// Retail mixer state (read by retail sound hooks + external audio engine).
class RetailMixerState {
public:
    void SetMasterMute(bool muted);
    bool GetMasterMute() const;

    void SetMasterVolumeScale(float scale);
    float GetMasterVolumeScale() const;

    void SetCinematicVolumeScale(float scale);
    float GetCinematicVolumeScale() const;

    void Reset();

private:
    std::atomic<bool> master_muted_{false};
    std::atomic<float> master_scale_{1.0f};
    std::atomic<float> cinematic_scale_{1.0f};
};

RetailMixerState& Mixer();

// External 32-voice 48kHz stereo 2D/3D audio engine with software mixer.
class AudioEngine {
public:
    AudioEngine() = default;
    ~AudioEngine();

    std::uint32_t PlayFile2D(const std::filesystem::path& absPath,
                             float volume = 1.0f, bool loop = false, float pitch = 1.0f);
    std::uint32_t PlayFile3D(const std::filesystem::path& absPath,
                             const float pos[3], float volume = 1.0f,
                             float minDist = 64.0f, float maxDist = 1200.0f,
                             bool loop = false, float pitch = 1.0f);

    // Deterministic entry point for host unit tests (no filesystem or waveOut required).
    std::uint32_t PlayDecodedForTest(std::shared_ptr<const DecodedPcm> pcm,
                                     bool is3D, const float pos[3],
                                     float volume, float minDist, float maxDist,
                                     bool loop, float pitch);

    bool Update3D(std::uint32_t handle, const float pos[3],
                  float minDist = -1.0f, float maxDist = -1.0f);
    void UpdateListener(const float origin[3], const float forward[3],
                        const float left[3], const float up[3]);

    bool Stop(std::uint32_t handle);
    void StopAll();
    bool Pause(std::uint32_t handle);
    bool Resume(std::uint32_t handle);
    bool SetVolume(std::uint32_t handle, float volume);
    bool SetPitch(std::uint32_t handle, float pitch);
    bool SeekMs(std::uint32_t handle, std::uint32_t ms);
    std::uint32_t GetPositionMs(std::uint32_t handle) const;
    double GetVoiceFramePos(std::uint32_t handle) const;
    bool IsPlaying(std::uint32_t handle) const;
    bool VoiceExists(std::uint32_t handle) const;
    std::size_t ActiveVoiceCount() const;

    // Wave 11 DSP Engine v2 API (matches LmseAudioApi v2 tail + GSC/CSC builtins)
    bool SetFilter(int handleOrMaster, const char* type, float cutoffHz, float q = 0.70710678f);
    bool ClearFilter(int handleOrMaster);
    bool SetReverb(float wetMix, float roomSize, float damping = 0.4f);
    void ClearReverb();
    bool AddReverbZone(std::string_view id, const float mins[3], const float maxs[3],
                       float wet, float roomSize, float damping = 0.4f);
    void ClearReverbZones();
    bool FadeVolume(int handle, float targetVol, std::uint32_t durationMs, bool stopAtEnd = false);
    bool FadePitch(int handle, float targetPitch, std::uint32_t durationMs);

    // Synchronized multi-stem interactive music groups
    std::uint32_t CreateMusicGroup(const std::vector<std::uint32_t>& voiceHandles, bool loop = true);
    std::uint32_t CreateMusicGroupFromFiles(const std::vector<std::filesystem::path>& absPaths,
                                            float initialVolume = 1.0f, bool loop = true);
    bool SetMusicStemVolume(std::uint32_t groupId, std::size_t stemIdx, float volume, std::uint32_t fadeMs = 0u);
    bool CrossfadeMusicGroup(std::uint32_t groupId, std::size_t activeStemIdx, std::uint32_t fadeMs = 500u);
    bool StopMusicGroup(std::uint32_t groupId);
    double GetMusicGroupFramePos(std::uint32_t groupId) const;

    // Lock-free peak & RMS metering (handleOrMaster <= 0 -> master bus)
    float GetPeakLevel(int handleOrMaster = 0) const;
    float GetRmsLevel(int handleOrMaster = 0) const;

    void SetFocusPaused(bool paused);
    void Shutdown();

    // Mixes frameCount interleaved stereo int16 samples into outInterleavedStereo (zero heap allocs).
    void MixFrames(std::int16_t* outInterleavedStereo, std::size_t frameCount);

    // Pure math helper exposed for host tests: computes left/right gains for a 3D source.
    static void ComputeSpatialGains(const ListenerPose& listener,
                                    const float srcPos[3],
                                    float minDist, float maxDist,
                                    float& outGainL, float& outGainR);

private:
    struct Voice {
        bool active = false;
        bool paused = false;
        bool loop = false;
        bool is_3d = false;
        std::uint32_t handle = 0u;
        std::uint32_t music_group_id = 0u;
        std::shared_ptr<const DecodedPcm> pcm;
        double frame_pos = 0.0;
        float volume = 1.0f;
        float pitch = 1.0f;
        float pos[3]{0.0f, 0.0f, 0.0f};
        float min_dist = 64.0f;
        float max_dist = 1200.0f;
        BiquadFilter filter{};
        FadeEnvelope vol_fade{};
        FadeEnvelope pitch_fade{};
        LevelMeter meter{};
    };

    std::uint32_t AllocVoiceLocked(std::shared_ptr<const DecodedPcm> pcm,
                                   bool is3D, const float pos[3],
                                   float volume, float minDist, float maxDist,
                                   bool loop, float pitch);
    Voice* FindVoiceLocked(std::uint32_t handle);
    const Voice* FindVoiceLocked(std::uint32_t handle) const;
    MusicStemGroup* FindMusicGroupLocked(std::uint32_t groupId);
    const MusicStemGroup* FindMusicGroupLocked(std::uint32_t groupId) const;
    void MixChunkLocked(float* acc, std::size_t chunkFrames, float masterScale);

    void EnsureOutputStarted();
    void StopOutputThread();

    mutable std::mutex mutex_;
    Voice voices_[kMaxVoices]{};
    MusicStemGroup music_groups_[kMaxMusicGroups]{};
    ReverbZone reverb_zones_[kMaxReverbZones]{};
    std::size_t reverb_zone_count_{0u};
    BiquadFilter master_filter_{};
    StereoReverb master_reverb_{};
    LevelMeter master_meter_{};
    ListenerPose listener_{};
    std::uint32_t next_handle_{1u};
    std::uint32_t next_group_id_{1u};
    std::atomic<bool> focus_paused_{false};

    // Pre-allocated mixing scratch buffers (ZERO heap allocation in MixFrames)
    float mix_acc_[kMixChunkFrames * 2u]{};
    float voice_buf_[kMixChunkFrames * 2u]{};

    // Win32 waveOut worker state
    std::mutex output_mutex_;
    std::atomic<bool> output_running_{false};
    std::thread output_thread_;
};

AudioEngine& Engine();

// Signals that the host DLL is running DLL_PROCESS_DETACH under the OS Loader Lock.
// Prevents ~AudioEngine() / StopOutputThread() from calling join() or FreeLibrary()
// under Loader Lock while preserving clean thread join during normal Shutdown().
void NotifyProcessDetach() noexcept;

} // namespace se::audio
