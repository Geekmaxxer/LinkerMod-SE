#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace se::profiler {

// Lock-free 1-byte active flag checked directly in VM_Execute_0 x86 hooks.
// Guaranteed 0 when profiler is inactive (single branch skip = zero overhead).
extern "C" std::atomic<std::uint8_t> g_se_profiler_active;
static_assert(sizeof(g_se_profiler_active) == 1u,
              "g_se_profiler_active must be 1 byte for x86 inline asm byte ptr checks");
static_assert(std::atomic<std::uint8_t>::is_always_lock_free,
              "g_se_profiler_active must be lock-free");

constexpr int kNumScriptInstances = 2; // 0 = server GSC, 1 = client CSC
constexpr std::size_t kMaxCallDepth = 64u;
constexpr std::size_t kFrameHistoryCapacity = 120u;
constexpr std::size_t kMaxProfileMarks = 256u;
constexpr std::size_t kMaxSplinePoints = 512u;
constexpr std::size_t kDefaultReplayMaxFrames = 3600u;
constexpr std::size_t kHardMaxReplayFrames = 72000u;

enum class SortBy : std::uint8_t {
    SelfUs = 0,
    InclusiveUs = 1,
    CallCount = 2,
    MaxSingleUs = 3,
};

struct FunctionStats {
    int script_instance = 0; // 0 = server, 1 = client
    std::uintptr_t code_pos = 0u;
    std::string name;
    std::uint64_t call_count = 0u;
    std::uint64_t self_us = 0u;
    std::uint64_t inclusive_us = 0u;
    std::uint64_t max_single_us = 0u;
    std::uint64_t last_frame_us = 0u;
    std::uint64_t current_frame_us = 0u;
};

struct ProfileMark {
    std::string label;
    std::uint64_t timestamp_us = 0u;
    std::uint64_t delta_from_start_us = 0u;
};

struct FrameSample {
    std::uint64_t frame_index = 0u;
    std::uint64_t timestamp_us = 0u;
    std::uint64_t server_script_us = 0u;
    std::uint64_t client_script_us = 0u;
    std::uint32_t sample_count = 0u;
};

struct FreecamState {
    bool enabled = false;
    float origin[3]{0.0f, 0.0f, 0.0f};
    float angles[3]{0.0f, 0.0f, 0.0f};
    float fov = 65.0f;
    float speed = 300.0f;
    bool spline_playing = false;
    bool spline_loop = false;
    float spline_time_sec = 0.0f;
};

struct SplinePoint {
    float origin[3]{0.0f, 0.0f, 0.0f};
    float angles[3]{0.0f, 0.0f, 0.0f};
    float fov = 65.0f;
    float time_sec = 0.0f;
};

struct ReplayFrame {
    std::uint32_t time_ms = 0u;
    float origin[3]{0.0f, 0.0f, 0.0f};
    float angles[3]{0.0f, 0.0f, 0.0f};
    float velocity[3]{0.0f, 0.0f, 0.0f};
    std::uint32_t buttons = 0u;
};

// High-resolution monotonic timestamp in microseconds (QPC on Windows).
std::uint64_t NowMicroseconds() noexcept;

class ProfilerEngine {
public:
    ProfilerEngine() = default;

    // ---- Lock-free atomic fast-path queries ----
    bool IsProfiling() const noexcept {
        return profiling_.load(std::memory_order_relaxed);
    }

    bool IsFreecamEnabled() const noexcept {
        return freecam_enabled_.load(std::memory_order_relaxed);
    }

    bool IsReplayRecording() const noexcept {
        return replay_recording_.load(std::memory_order_relaxed);
    }

    bool IsReplayPlaying() const noexcept {
        return replay_playing_.load(std::memory_order_relaxed);
    }

    // ---- Flamegraph Profiler ----
    void Start(std::uint64_t nowUs = 0u);
    void Stop();
    void ResetSamples();

    void EnterFrame(int inst, std::uintptr_t codePos, std::string_view name, std::uint64_t nowUs = 0u);
    void ExitFrame(int inst, std::uint64_t nowUs = 0u);
    void UnwindToDepth(int inst, std::size_t targetDepth, std::uint64_t nowUs = 0u);
    void RecordMark(std::string_view label, std::uint64_t nowUs = 0u);
    void CommitFrame(std::uint64_t nowUs = 0u);

    std::vector<FunctionStats> GetTopFunctions(int instFilter = -1,
                                               std::size_t maxEntries = 32u,
                                               SortBy sortBy = SortBy::SelfUs) const;
    std::vector<ProfileMark> GetMarks() const;
    std::vector<FrameSample> GetFrameHistory() const;
    std::uint64_t GetTotalSamples() const noexcept;
    std::size_t GetActiveStackDepth(int inst) const;

    // ---- Cinematic Freecam & Catmull-Rom Spline ----
    void SetFreecamEnabled(bool enabled,
                           const float* origin = nullptr,
                           const float* angles = nullptr,
                           float fov = -1.0f);
    void SetFreecamPose(const float origin[3], const float angles[3], float fov);
    void SetFreecamSpeed(float speed);
    FreecamState GetFreecamState() const;

    bool AddSplinePoint(const float origin[3], const float angles[3], float fov, float timeSec);
    void ClearSpline();
    std::size_t GetSplinePointCount() const;
    bool PlaySpline(bool loop = false);
    void StopSpline();
    bool EvaluateSplineAt(float timeSec, float outOrigin[3], float outAngles[3], float& outFov) const;
    bool TickFreecam(float dtSec, float outOrigin[3], float outAngles[3], float& outFov);

    // ---- Deterministic Input/Pose Replay Engine ----
    bool ReplayStartRecord(std::size_t maxFrames = kDefaultReplayMaxFrames);
    bool ReplayRecordFrame(std::uint32_t timeMs,
                           const float origin[3],
                           const float angles[3],
                           const float velocity[3],
                           std::uint32_t buttons);
    void ReplayStop();
    bool ReplayStartPlay();
    bool ReplaySample(std::uint32_t timeMs, ReplayFrame& outFrame) const;
    std::size_t ReplayGetFrameCount() const;
    void ReplayClear();

    // ---- Map Shutdown / Full Teardown ----
    void ResetInstance(int inst);
    void ResetAll();

private:
    struct ActiveFrame {
        std::uintptr_t code_pos = 0u;
        std::uint64_t stat_key = 0u;
        std::string name;
        std::uint64_t enter_us = 0u;
        std::uint64_t child_us = 0u;
    };

    struct InstanceProfilerData {
        std::vector<ActiveFrame> stack;
        std::size_t overflow_depth = 0u;
        std::unordered_map<std::uint64_t, FunctionStats> stats;
        std::uint64_t cur_frame_script_us = 0u;
    };

    void ExitOneFrameUnlocked(int inst, std::uint64_t nowUs);
    bool EvaluateSplineAtUnlocked(float timeSec, float outOrigin[3], float outAngles[3], float& outFov) const;

    // Lock-free fast-path atomics
    std::atomic<bool> profiling_{false};
    std::atomic<bool> freecam_enabled_{false};
    std::atomic<bool> replay_recording_{false};
    std::atomic<bool> replay_playing_{false};
    std::atomic<std::uint64_t> total_samples_{0u};

    mutable std::mutex profiler_mutex_;
    std::uint64_t start_time_us_ = 0u;
    std::uint64_t frame_counter_ = 0u;
    std::uint32_t cur_frame_samples_ = 0u;
    std::array<InstanceProfilerData, kNumScriptInstances> instances_{};
    std::vector<ProfileMark> marks_;
    std::array<FrameSample, kFrameHistoryCapacity> frame_history_{};
    std::size_t frame_history_head_ = 0u;
    std::size_t frame_history_count_ = 0u;

    mutable std::mutex freecam_mutex_;
    FreecamState freecam_{};
    std::vector<SplinePoint> spline_points_;

    mutable std::mutex replay_mutex_;
    std::size_t replay_max_frames_ = kDefaultReplayMaxFrames;
    std::vector<ReplayFrame> replay_frames_;
};

ProfilerEngine& GlobalProfiler();

// ---- Convenience Free-Function Facade ----
inline bool IsProfiling() noexcept {
    return GlobalProfiler().IsProfiling();
}

inline bool IsFreecamEnabled() noexcept {
    return GlobalProfiler().IsFreecamEnabled();
}

inline bool IsReplayRecording() noexcept {
    return GlobalProfiler().IsReplayRecording();
}

inline bool IsReplayPlaying() noexcept {
    return GlobalProfiler().IsReplayPlaying();
}

void StartProfiling(std::uint64_t nowUs = 0u);
void StopProfiling();
void ResetProfilerSamples();
void EnterFrame(int inst, std::uintptr_t codePos, std::string_view name, std::uint64_t nowUs = 0u);
void ExitFrame(int inst, std::uint64_t nowUs = 0u);
void UnwindToDepth(int inst, std::size_t targetDepth, std::uint64_t nowUs = 0u);
void RecordMark(std::string_view label, std::uint64_t nowUs = 0u);
void CommitFrame(std::uint64_t nowUs = 0u);
std::vector<FunctionStats> GetTopFunctions(int instFilter = -1,
                                           std::size_t maxEntries = 32u,
                                           SortBy sortBy = SortBy::SelfUs);
std::vector<ProfileMark> GetMarks();
std::vector<FrameSample> GetFrameHistory();
std::uint64_t GetTotalSamples() noexcept;

void SetFreecamEnabled(bool enabled,
                       const float* origin = nullptr,
                       const float* angles = nullptr,
                       float fov = -1.0f);
void SetFreecamSpeed(float speed);
FreecamState GetFreecamState();
bool AddSplinePoint(const float origin[3], const float angles[3], float fov, float timeSec);
void ClearSpline();
std::size_t GetSplinePointCount();
bool PlaySpline(bool loop = false);
void StopSpline();
bool TickFreecam(float dtSec, float outOrigin[3], float outAngles[3], float& outFov);

bool ReplayStartRecord(std::size_t maxFrames = kDefaultReplayMaxFrames);
bool ReplayRecordFrame(std::uint32_t timeMs,
                       const float origin[3],
                       const float angles[3],
                       const float velocity[3],
                       std::uint32_t buttons);
void ReplayStop();
bool ReplayStartPlay();
bool ReplaySample(std::uint32_t timeMs, ReplayFrame& outFrame);
std::size_t ReplayGetFrameCount();
void ReplayClear();

void ResetInstance(int inst);
void ResetAll();

} // namespace se::profiler
