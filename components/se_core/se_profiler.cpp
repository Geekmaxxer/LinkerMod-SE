#include "se_profiler.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace se::profiler {

extern "C" std::atomic<std::uint8_t> g_se_profiler_active{0u};

namespace {

bool ValidInst(int inst) noexcept {
    return inst >= 0 && inst < kNumScriptInstances;
}

bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

float ClampFloat(float v, float lo, float hi) noexcept {
    if (!std::isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

float WrapAngle180(float deg) noexcept {
    if (!std::isfinite(deg)) return 0.0f;
    float a = std::fmod(deg + 180.0f, 360.0f);
    if (a < 0.0f) a += 360.0f;
    return a - 180.0f;
}

float LerpAngleDeg(float a, float b, float t) noexcept {
    const float delta = WrapAngle180(b - a);
    return WrapAngle180(a + delta * t);
}

float EvalCatmullRomScalar(float p0, float p1, float p2, float p3, float u) noexcept {
    const float u2 = u * u;
    const float u3 = u2 * u;
    return 0.5f * (
        (2.0f * p1) +
        (-p0 + p2) * u +
        (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * u2 +
        (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * u3
    );
}

float EvalCatmullRomAngleDeg(float a0, float a1, float a2, float a3, float u) noexcept {
    // Unwrap control angles relative to a1 along shortest arc to avoid +/-180 seam jumps.
    const float r1 = a1;
    const float r0 = r1 + WrapAngle180(a0 - r1);
    const float r2 = r1 + WrapAngle180(a2 - r1);
    const float r3 = r2 + WrapAngle180(a3 - r2);
    return WrapAngle180(EvalCatmullRomScalar(r0, r1, r2, r3, u));
}

std::uint64_t MakeStatKey(std::uintptr_t codePos, std::string_view name) noexcept {
    if (codePos != 0u) {
        return static_cast<std::uint64_t>(codePos);
    }
    // FNV-1a 64-bit hash with top bit set so synthetic name keys never collide with 32-bit codePos.
    std::uint64_t h = 14695981039346656037ull;
    for (char c : name) {
        h ^= static_cast<std::uint8_t>(c);
        h *= 1099511628211ull;
    }
    return h | (1ull << 63);
}

std::string FallbackFunctionName(std::uintptr_t codePos, std::string_view name) {
    if (!name.empty()) {
        return std::string(name);
    }
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%08llX", static_cast<unsigned long long>(codePos));
    return std::string(buf);
}

} // namespace

std::uint64_t NowMicroseconds() noexcept {
#if defined(_WIN32)
    static const std::uint64_t kFreq = []() -> std::uint64_t {
        LARGE_INTEGER f{};
        if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
            return static_cast<std::uint64_t>(f.QuadPart);
        }
        return 1000000ull;
    }();
    LARGE_INTEGER counter{};
    if (QueryPerformanceCounter(&counter) && counter.QuadPart >= 0) {
        const std::uint64_t ticks = static_cast<std::uint64_t>(counter.QuadPart);
        const std::uint64_t sec = ticks / kFreq;
        const std::uint64_t rem = ticks % kFreq;
        return sec * 1000000ull + (rem * 1000000ull) / kFreq;
    }
#endif
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

// =========================================================================
// Flamegraph Profiler
// =========================================================================

void ProfilerEngine::Start(std::uint64_t nowUs) {
    const std::uint64_t ts = (nowUs != 0u) ? nowUs : NowMicroseconds();
    std::lock_guard<std::mutex> lock(profiler_mutex_);
    if (!profiling_.load(std::memory_order_relaxed)) {
        for (auto& inst : instances_) {
            inst.stack.clear();
            inst.overflow_depth = 0u;
        }
        if (start_time_us_ == 0u) {
            start_time_us_ = ts;
        }
        g_se_profiler_active.store(1u, std::memory_order_release);
        profiling_.store(true, std::memory_order_release);
    }
}

void ProfilerEngine::Stop() {
    g_se_profiler_active.store(0u, std::memory_order_release);
    profiling_.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(profiler_mutex_);
    for (auto& inst : instances_) {
        inst.stack.clear();
        inst.overflow_depth = 0u;
    }
}

void ProfilerEngine::ResetSamples() {
    std::lock_guard<std::mutex> lock(profiler_mutex_);
    for (auto& inst : instances_) {
        inst.stack.clear();
        inst.overflow_depth = 0u;
        inst.stats.clear();
        inst.cur_frame_script_us = 0u;
    }
    marks_.clear();
    frame_history_.fill(FrameSample{});
    frame_history_head_ = 0u;
    frame_history_count_ = 0u;
    frame_counter_ = 0u;
    cur_frame_samples_ = 0u;
    total_samples_.store(0u, std::memory_order_release);
    start_time_us_ = profiling_.load(std::memory_order_relaxed) ? NowMicroseconds() : 0u;
}

void ProfilerEngine::EnterFrame(int inst, std::uintptr_t codePos, std::string_view name, std::uint64_t nowUs) {
    // Lock-free atomic fast-path skip when profiler is off (0% overhead).
    if (!profiling_.load(std::memory_order_relaxed)) {
        return;
    }
    if (!ValidInst(inst)) {
        return;
    }

    const std::uint64_t ts = (nowUs != 0u) ? nowUs : NowMicroseconds();
    std::lock_guard<std::mutex> lock(profiler_mutex_);
    if (!profiling_.load(std::memory_order_relaxed)) {
        return;
    }

    auto& data = instances_[static_cast<std::size_t>(inst)];
    if (data.stack.size() >= kMaxCallDepth) {
        ++data.overflow_depth;
        return;
    }

    ActiveFrame frame{};
    frame.code_pos = codePos;
    frame.stat_key = MakeStatKey(codePos, name);
    frame.name = FallbackFunctionName(codePos, name);
    frame.enter_us = ts;
    frame.child_us = 0u;
    data.stack.push_back(std::move(frame));
}

void ProfilerEngine::ExitOneFrameUnlocked(int inst, std::uint64_t nowUs) {
    auto& data = instances_[static_cast<std::size_t>(inst)];
    if (data.overflow_depth > 0u) {
        --data.overflow_depth;
        return;
    }
    if (data.stack.empty()) {
        return;
    }

    const ActiveFrame finished = std::move(data.stack.back());
    data.stack.pop_back();

    const std::uint64_t elapsed = (nowUs >= finished.enter_us) ? (nowUs - finished.enter_us) : 0u;
    const std::uint64_t selfUs = (elapsed >= finished.child_us) ? (elapsed - finished.child_us) : 0u;

    // Attribute full elapsed time as child time on the immediate parent frame.
    if (!data.stack.empty()) {
        data.stack.back().child_us += elapsed;
    }

    // Detect recursion so inclusive_us is not double-counted for nested invocations of the same function.
    bool alreadyOnStack = false;
    for (const auto& ancestor : data.stack) {
        if (ancestor.stat_key == finished.stat_key) {
            alreadyOnStack = true;
            break;
        }
    }

    auto it = data.stats.find(finished.stat_key);
    if (it == data.stats.end()) {
        FunctionStats st{};
        st.script_instance = inst;
        st.code_pos = finished.code_pos;
        st.name = finished.name;
        auto [insertedIt, ok] = data.stats.emplace(finished.stat_key, std::move(st));
        (void)ok;
        it = insertedIt;
    } else if (!finished.name.empty() && it->second.name.empty()) {
        it->second.name = finished.name;
    }

    FunctionStats& stats = it->second;
    ++stats.call_count;
    stats.self_us += selfUs;
    if (!alreadyOnStack) {
        stats.inclusive_us += elapsed;
    }
    if (elapsed > stats.max_single_us) {
        stats.max_single_us = elapsed;
    }
    stats.current_frame_us += selfUs;

    data.cur_frame_script_us += selfUs;
    ++cur_frame_samples_;
    total_samples_.fetch_add(1u, std::memory_order_relaxed);
}

void ProfilerEngine::ExitFrame(int inst, std::uint64_t nowUs) {
    if (!profiling_.load(std::memory_order_relaxed)) {
        return;
    }
    if (!ValidInst(inst)) {
        return;
    }

    const std::uint64_t ts = (nowUs != 0u) ? nowUs : NowMicroseconds();
    std::lock_guard<std::mutex> lock(profiler_mutex_);
    if (!profiling_.load(std::memory_order_relaxed)) {
        return;
    }
    ExitOneFrameUnlocked(inst, ts);
}

void ProfilerEngine::UnwindToDepth(int inst, std::size_t targetDepth, std::uint64_t nowUs) {
    if (!profiling_.load(std::memory_order_relaxed)) {
        return;
    }
    if (!ValidInst(inst)) {
        return;
    }

    const std::uint64_t ts = (nowUs != 0u) ? nowUs : NowMicroseconds();
    std::lock_guard<std::mutex> lock(profiler_mutex_);
    if (!profiling_.load(std::memory_order_relaxed)) {
        return;
    }

    auto& data = instances_[static_cast<std::size_t>(inst)];
    data.overflow_depth = 0u;
    while (data.stack.size() > targetDepth) {
        ExitOneFrameUnlocked(inst, ts);
    }
}

void ProfilerEngine::RecordMark(std::string_view label, std::uint64_t nowUs) {
    if (!profiling_.load(std::memory_order_relaxed)) {
        return;
    }

    const std::uint64_t ts = (nowUs != 0u) ? nowUs : NowMicroseconds();
    std::lock_guard<std::mutex> lock(profiler_mutex_);
    if (!profiling_.load(std::memory_order_relaxed)) {
        return;
    }
    if (start_time_us_ == 0u) {
        start_time_us_ = ts;
    }

    ProfileMark m{};
    m.label = label.empty() ? std::string("<mark>") : std::string(label);
    m.timestamp_us = ts;
    m.delta_from_start_us = (ts >= start_time_us_) ? (ts - start_time_us_) : 0u;

    if (marks_.size() >= kMaxProfileMarks) {
        marks_.erase(marks_.begin());
    }
    marks_.push_back(std::move(m));
}

void ProfilerEngine::CommitFrame(std::uint64_t nowUs) {
    if (!profiling_.load(std::memory_order_relaxed)) {
        return;
    }

    const std::uint64_t ts = (nowUs != 0u) ? nowUs : NowMicroseconds();
    std::lock_guard<std::mutex> lock(profiler_mutex_);
    if (!profiling_.load(std::memory_order_relaxed)) {
        return;
    }

    FrameSample sample{};
    sample.frame_index = ++frame_counter_;
    sample.timestamp_us = ts;
    sample.server_script_us = instances_[0].cur_frame_script_us;
    sample.client_script_us = instances_[1].cur_frame_script_us;
    sample.sample_count = cur_frame_samples_;

    frame_history_[frame_history_head_] = sample;
    frame_history_head_ = (frame_history_head_ + 1u) % kFrameHistoryCapacity;
    if (frame_history_count_ < kFrameHistoryCapacity) {
        ++frame_history_count_;
    }

    for (auto& inst : instances_) {
        inst.cur_frame_script_us = 0u;
        for (auto& kv : inst.stats) {
            kv.second.last_frame_us = kv.second.current_frame_us;
            kv.second.current_frame_us = 0u;
        }
    }
    cur_frame_samples_ = 0u;
}

std::vector<FunctionStats> ProfilerEngine::GetTopFunctions(int instFilter,
                                                           std::size_t maxEntries,
                                                           SortBy sortBy) const {
    std::vector<FunctionStats> out;
    std::lock_guard<std::mutex> lock(profiler_mutex_);

    for (int i = 0; i < kNumScriptInstances; ++i) {
        if (instFilter >= 0 && instFilter != i) {
            continue;
        }
        const auto& map = instances_[static_cast<std::size_t>(i)].stats;
        out.reserve(out.size() + map.size());
        for (const auto& kv : map) {
            out.push_back(kv.second);
        }
    }

    std::sort(out.begin(), out.end(), [sortBy](const FunctionStats& a, const FunctionStats& b) {
        switch (sortBy) {
        case SortBy::SelfUs:
            if (a.self_us != b.self_us) return a.self_us > b.self_us;
            if (a.inclusive_us != b.inclusive_us) return a.inclusive_us > b.inclusive_us;
            break;
        case SortBy::InclusiveUs:
            if (a.inclusive_us != b.inclusive_us) return a.inclusive_us > b.inclusive_us;
            if (a.self_us != b.self_us) return a.self_us > b.self_us;
            break;
        case SortBy::CallCount:
            if (a.call_count != b.call_count) return a.call_count > b.call_count;
            if (a.self_us != b.self_us) return a.self_us > b.self_us;
            break;
        case SortBy::MaxSingleUs:
            if (a.max_single_us != b.max_single_us) return a.max_single_us > b.max_single_us;
            if (a.inclusive_us != b.inclusive_us) return a.inclusive_us > b.inclusive_us;
            break;
        }
        return a.name < b.name;
    });

    if (maxEntries > 0u && out.size() > maxEntries) {
        out.resize(maxEntries);
    }
    return out;
}

std::vector<ProfileMark> ProfilerEngine::GetMarks() const {
    std::lock_guard<std::mutex> lock(profiler_mutex_);
    return marks_;
}

std::vector<FrameSample> ProfilerEngine::GetFrameHistory() const {
    std::lock_guard<std::mutex> lock(profiler_mutex_);
    std::vector<FrameSample> out;
    out.reserve(frame_history_count_);
    if (frame_history_count_ == 0u) {
        return out;
    }
    const std::size_t start = (frame_history_count_ == kFrameHistoryCapacity) ? frame_history_head_ : 0u;
    for (std::size_t i = 0u; i < frame_history_count_; ++i) {
        out.push_back(frame_history_[(start + i) % kFrameHistoryCapacity]);
    }
    return out;
}

std::uint64_t ProfilerEngine::GetTotalSamples() const noexcept {
    return total_samples_.load(std::memory_order_relaxed);
}

std::size_t ProfilerEngine::GetActiveStackDepth(int inst) const {
    if (!ValidInst(inst)) return 0u;
    std::lock_guard<std::mutex> lock(profiler_mutex_);
    const auto& data = instances_[static_cast<std::size_t>(inst)];
    return data.stack.size() + data.overflow_depth;
}

// =========================================================================
// Cinematic Freecam & Catmull-Rom Spline Engine
// =========================================================================

void ProfilerEngine::SetFreecamEnabled(bool enabled,
                                       const float* origin,
                                       const float* angles,
                                       float fov) {
    std::lock_guard<std::mutex> lock(freecam_mutex_);
    freecam_.enabled = enabled;
    if (!enabled) {
        freecam_.spline_playing = false;
    }
    if (IsFiniteVec3(origin)) {
        freecam_.origin[0] = origin[0];
        freecam_.origin[1] = origin[1];
        freecam_.origin[2] = origin[2];
    }
    if (IsFiniteVec3(angles)) {
        freecam_.angles[0] = angles[0];
        freecam_.angles[1] = angles[1];
        freecam_.angles[2] = angles[2];
    }
    if (fov > 0.0f && std::isfinite(fov)) {
        freecam_.fov = ClampFloat(fov, 10.0f, 160.0f);
    }
    freecam_enabled_.store(enabled, std::memory_order_release);
}

void ProfilerEngine::SetFreecamPose(const float origin[3], const float angles[3], float fov) {
    std::lock_guard<std::mutex> lock(freecam_mutex_);
    if (IsFiniteVec3(origin)) {
        freecam_.origin[0] = origin[0];
        freecam_.origin[1] = origin[1];
        freecam_.origin[2] = origin[2];
    }
    if (IsFiniteVec3(angles)) {
        freecam_.angles[0] = angles[0];
        freecam_.angles[1] = angles[1];
        freecam_.angles[2] = angles[2];
    }
    if (fov > 0.0f && std::isfinite(fov)) {
        freecam_.fov = ClampFloat(fov, 10.0f, 160.0f);
    }
}

void ProfilerEngine::SetFreecamSpeed(float speed) {
    if (!std::isfinite(speed) || speed <= 0.0f) return;
    std::lock_guard<std::mutex> lock(freecam_mutex_);
    freecam_.speed = ClampFloat(speed, 1.0f, 20000.0f);
}

FreecamState ProfilerEngine::GetFreecamState() const {
    std::lock_guard<std::mutex> lock(freecam_mutex_);
    return freecam_;
}

bool ProfilerEngine::AddSplinePoint(const float origin[3], const float angles[3], float fov, float timeSec) {
    if (!IsFiniteVec3(origin) || !IsFiniteVec3(angles) || !std::isfinite(fov) || !std::isfinite(timeSec)) {
        return false;
    }
    if (timeSec < 0.0f) {
        return false;
    }

    std::lock_guard<std::mutex> lock(freecam_mutex_);
    if (spline_points_.size() >= kMaxSplinePoints) {
        return false;
    }

    SplinePoint pt{};
    pt.origin[0] = origin[0];
    pt.origin[1] = origin[1];
    pt.origin[2] = origin[2];
    pt.angles[0] = angles[0];
    pt.angles[1] = angles[1];
    pt.angles[2] = angles[2];
    pt.fov = ClampFloat(fov, 10.0f, 160.0f);
    pt.time_sec = timeSec;

    spline_points_.push_back(pt);
    std::stable_sort(spline_points_.begin(), spline_points_.end(),
                     [](const SplinePoint& a, const SplinePoint& b) {
                         return a.time_sec < b.time_sec;
                     });
    return true;
}

void ProfilerEngine::ClearSpline() {
    std::lock_guard<std::mutex> lock(freecam_mutex_);
    spline_points_.clear();
    freecam_.spline_playing = false;
    freecam_.spline_loop = false;
    freecam_.spline_time_sec = 0.0f;
}

std::size_t ProfilerEngine::GetSplinePointCount() const {
    std::lock_guard<std::mutex> lock(freecam_mutex_);
    return spline_points_.size();
}

bool ProfilerEngine::PlaySpline(bool loop) {
    std::lock_guard<std::mutex> lock(freecam_mutex_);
    if (spline_points_.size() < 2u) {
        return false;
    }
    freecam_.enabled = true;
    freecam_.spline_playing = true;
    freecam_.spline_loop = loop;
    freecam_.spline_time_sec = spline_points_.front().time_sec;
    freecam_.origin[0] = spline_points_.front().origin[0];
    freecam_.origin[1] = spline_points_.front().origin[1];
    freecam_.origin[2] = spline_points_.front().origin[2];
    freecam_.angles[0] = spline_points_.front().angles[0];
    freecam_.angles[1] = spline_points_.front().angles[1];
    freecam_.angles[2] = spline_points_.front().angles[2];
    freecam_.fov = spline_points_.front().fov;
    freecam_enabled_.store(true, std::memory_order_release);
    return true;
}

void ProfilerEngine::StopSpline() {
    std::lock_guard<std::mutex> lock(freecam_mutex_);
    freecam_.spline_playing = false;
}

bool ProfilerEngine::EvaluateSplineAtUnlocked(float timeSec,
                                              float outOrigin[3],
                                              float outAngles[3],
                                              float& outFov) const {
    const std::size_t n = spline_points_.size();
    if (n < 2u) {
        return false;
    }

    if (timeSec <= spline_points_.front().time_sec) {
        const auto& p = spline_points_.front();
        outOrigin[0] = p.origin[0];
        outOrigin[1] = p.origin[1];
        outOrigin[2] = p.origin[2];
        outAngles[0] = p.angles[0];
        outAngles[1] = p.angles[1];
        outAngles[2] = p.angles[2];
        outFov = p.fov;
        return true;
    }

    if (timeSec >= spline_points_.back().time_sec) {
        const auto& p = spline_points_.back();
        outOrigin[0] = p.origin[0];
        outOrigin[1] = p.origin[1];
        outOrigin[2] = p.origin[2];
        outAngles[0] = p.angles[0];
        outAngles[1] = p.angles[1];
        outAngles[2] = p.angles[2];
        outFov = p.fov;
        return true;
    }

    // Locate segment [seg, seg + 1] bracketing timeSec.
    std::size_t seg = 0u;
    for (std::size_t i = 0u; i + 1u < n; ++i) {
        if (timeSec >= spline_points_[i].time_sec && timeSec <= spline_points_[i + 1u].time_sec) {
            seg = i;
            break;
        }
    }

    const std::size_t i0 = (seg > 0u) ? (seg - 1u) : 0u;
    const std::size_t i1 = seg;
    const std::size_t i2 = seg + 1u;
    const std::size_t i3 = (seg + 2u < n) ? (seg + 2u) : (n - 1u);

    const SplinePoint& p0 = spline_points_[i0];
    const SplinePoint& p1 = spline_points_[i1];
    const SplinePoint& p2 = spline_points_[i2];
    const SplinePoint& p3 = spline_points_[i3];

    const float segDt = p2.time_sec - p1.time_sec;
    const float u = (segDt > 1e-6f) ? ClampFloat((timeSec - p1.time_sec) / segDt, 0.0f, 1.0f) : 0.0f;

    for (int axis = 0; axis < 3; ++axis) {
        outOrigin[axis] = EvalCatmullRomScalar(p0.origin[axis], p1.origin[axis], p2.origin[axis], p3.origin[axis], u);
        outAngles[axis] = EvalCatmullRomAngleDeg(p0.angles[axis], p1.angles[axis], p2.angles[axis], p3.angles[axis], u);
    }
    outFov = ClampFloat(EvalCatmullRomScalar(p0.fov, p1.fov, p2.fov, p3.fov, u), 10.0f, 160.0f);
    return true;
}

bool ProfilerEngine::EvaluateSplineAt(float timeSec, float outOrigin[3], float outAngles[3], float& outFov) const {
    if (!outOrigin || !outAngles) return false;
    std::lock_guard<std::mutex> lock(freecam_mutex_);
    return EvaluateSplineAtUnlocked(timeSec, outOrigin, outAngles, outFov);
}

bool ProfilerEngine::TickFreecam(float dtSec, float outOrigin[3], float outAngles[3], float& outFov) {
    // Lock-free atomic fast-path skip when freecam is inactive.
    if (!freecam_enabled_.load(std::memory_order_relaxed)) {
        return false;
    }
    if (!outOrigin || !outAngles) {
        return false;
    }

    std::lock_guard<std::mutex> lock(freecam_mutex_);
    if (!freecam_.enabled) {
        return false;
    }

    const float safeDt = (std::isfinite(dtSec) && dtSec > 0.0f) ? dtSec : 0.0f;

    if (freecam_.spline_playing && spline_points_.size() >= 2u) {
        const float tStart = spline_points_.front().time_sec;
        const float tEnd = spline_points_.back().time_sec;
        const float duration = tEnd - tStart;

        freecam_.spline_time_sec += safeDt;
        if (duration <= 1e-6f) {
            freecam_.spline_time_sec = tEnd;
            if (!freecam_.spline_loop) {
                freecam_.spline_playing = false;
            }
        } else if (freecam_.spline_time_sec >= tEnd) {
            if (freecam_.spline_loop) {
                const float wrapped = std::fmod(freecam_.spline_time_sec - tStart, duration);
                freecam_.spline_time_sec = tStart + ((wrapped < 0.0f) ? (wrapped + duration) : wrapped);
            } else {
                freecam_.spline_time_sec = tEnd;
                freecam_.spline_playing = false;
            }
        }

        EvaluateSplineAtUnlocked(freecam_.spline_time_sec, freecam_.origin, freecam_.angles, freecam_.fov);
    }

    outOrigin[0] = freecam_.origin[0];
    outOrigin[1] = freecam_.origin[1];
    outOrigin[2] = freecam_.origin[2];
    outAngles[0] = freecam_.angles[0];
    outAngles[1] = freecam_.angles[1];
    outAngles[2] = freecam_.angles[2];
    outFov = freecam_.fov;
    return true;
}

// =========================================================================
// Deterministic Input/Pose Replay Buffer
// =========================================================================

bool ProfilerEngine::ReplayStartRecord(std::size_t maxFrames) {
    if (maxFrames == 0u) {
        maxFrames = kDefaultReplayMaxFrames;
    }
    if (maxFrames > kHardMaxReplayFrames) {
        maxFrames = kHardMaxReplayFrames;
    }

    std::lock_guard<std::mutex> lock(replay_mutex_);
    replay_playing_.store(false, std::memory_order_release);
    replay_frames_.clear();
    replay_max_frames_ = maxFrames;
    replay_frames_.reserve((std::min)(maxFrames, static_cast<std::size_t>(4096u)));
    replay_recording_.store(true, std::memory_order_release);
    return true;
}

bool ProfilerEngine::ReplayRecordFrame(std::uint32_t timeMs,
                                       const float origin[3],
                                       const float angles[3],
                                       const float velocity[3],
                                       std::uint32_t buttons) {
    // Lock-free atomic fast-path skip when not recording.
    if (!replay_recording_.load(std::memory_order_relaxed)) {
        return false;
    }
    if (!IsFiniteVec3(origin) || !IsFiniteVec3(angles) || !IsFiniteVec3(velocity)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(replay_mutex_);
    if (!replay_recording_.load(std::memory_order_relaxed)) {
        return false;
    }
    if (replay_frames_.size() >= replay_max_frames_) {
        replay_recording_.store(false, std::memory_order_release);
        return false;
    }

    ReplayFrame f{};
    f.time_ms = timeMs;
    f.origin[0] = origin[0];
    f.origin[1] = origin[1];
    f.origin[2] = origin[2];
    f.angles[0] = angles[0];
    f.angles[1] = angles[1];
    f.angles[2] = angles[2];
    f.velocity[0] = velocity[0];
    f.velocity[1] = velocity[1];
    f.velocity[2] = velocity[2];
    f.buttons = buttons;

    // Preserve chronological order even if identical timestamp is overwritten or slightly out of order.
    if (!replay_frames_.empty() && timeMs < replay_frames_.back().time_ms) {
        auto pos = std::upper_bound(replay_frames_.begin(), replay_frames_.end(), timeMs,
                                    [](std::uint32_t t, const ReplayFrame& rf) { return t < rf.time_ms; });
        replay_frames_.insert(pos, f);
    } else {
        replay_frames_.push_back(f);
    }
    return true;
}

void ProfilerEngine::ReplayStop() {
    std::lock_guard<std::mutex> lock(replay_mutex_);
    replay_recording_.store(false, std::memory_order_release);
    replay_playing_.store(false, std::memory_order_release);
}

bool ProfilerEngine::ReplayStartPlay() {
    std::lock_guard<std::mutex> lock(replay_mutex_);
    replay_recording_.store(false, std::memory_order_release);
    if (replay_frames_.empty()) {
        replay_playing_.store(false, std::memory_order_release);
        return false;
    }
    replay_playing_.store(true, std::memory_order_release);
    return true;
}

bool ProfilerEngine::ReplaySample(std::uint32_t timeMs, ReplayFrame& outFrame) const {
    if (!replay_playing_.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(replay_mutex_);
    if (!replay_playing_.load(std::memory_order_relaxed) || replay_frames_.empty()) {
        return false;
    }

    if (timeMs <= replay_frames_.front().time_ms) {
        outFrame = replay_frames_.front();
        return true;
    }
    if (timeMs >= replay_frames_.back().time_ms) {
        outFrame = replay_frames_.back();
        return true;
    }

    auto it = std::lower_bound(replay_frames_.begin(), replay_frames_.end(), timeMs,
                               [](const ReplayFrame& rf, std::uint32_t t) { return rf.time_ms < t; });
    if (it == replay_frames_.end()) {
        outFrame = replay_frames_.back();
        return true;
    }
    if (it->time_ms == timeMs || it == replay_frames_.begin()) {
        outFrame = *it;
        return true;
    }

    const ReplayFrame& f1 = *it;
    const ReplayFrame& f0 = *(it - 1);
    const std::uint32_t span = f1.time_ms - f0.time_ms;
    const float alpha = (span > 0u) ? (static_cast<float>(timeMs - f0.time_ms) / static_cast<float>(span)) : 0.0f;

    outFrame.time_ms = timeMs;
    for (int axis = 0; axis < 3; ++axis) {
        outFrame.origin[axis] = f0.origin[axis] + (f1.origin[axis] - f0.origin[axis]) * alpha;
        outFrame.velocity[axis] = f0.velocity[axis] + (f1.velocity[axis] - f0.velocity[axis]) * alpha;
        outFrame.angles[axis] = LerpAngleDeg(f0.angles[axis], f1.angles[axis], alpha);
    }
    outFrame.buttons = f0.buttons;
    return true;
}

std::size_t ProfilerEngine::ReplayGetFrameCount() const {
    std::lock_guard<std::mutex> lock(replay_mutex_);
    return replay_frames_.size();
}

void ProfilerEngine::ReplayClear() {
    std::lock_guard<std::mutex> lock(replay_mutex_);
    replay_recording_.store(false, std::memory_order_release);
    replay_playing_.store(false, std::memory_order_release);
    replay_frames_.clear();
}

// =========================================================================
// Map Shutdown / Full Teardown
// =========================================================================

void ProfilerEngine::ResetInstance(int inst) {
    if (!ValidInst(inst)) return;
    {
        std::lock_guard<std::mutex> lock(profiler_mutex_);
        auto& data = instances_[static_cast<std::size_t>(inst)];
        data.stack.clear();
        data.overflow_depth = 0u;
        data.stats.clear();
        data.cur_frame_script_us = 0u;
    }
}

void ProfilerEngine::ResetAll() {
    g_se_profiler_active.store(0u, std::memory_order_release);
    profiling_.store(false, std::memory_order_release);
    freecam_enabled_.store(false, std::memory_order_release);
    replay_recording_.store(false, std::memory_order_release);
    replay_playing_.store(false, std::memory_order_release);
    total_samples_.store(0u, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(profiler_mutex_);
        for (auto& inst : instances_) {
            inst.stack.clear();
            inst.overflow_depth = 0u;
            inst.stats.clear();
            inst.cur_frame_script_us = 0u;
        }
        marks_.clear();
        frame_history_.fill(FrameSample{});
        frame_history_head_ = 0u;
        frame_history_count_ = 0u;
        frame_counter_ = 0u;
        cur_frame_samples_ = 0u;
        start_time_us_ = 0u;
    }

    {
        std::lock_guard<std::mutex> lock(freecam_mutex_);
        freecam_ = FreecamState{};
        spline_points_.clear();
    }

    {
        std::lock_guard<std::mutex> lock(replay_mutex_);
        replay_frames_.clear();
        replay_max_frames_ = kDefaultReplayMaxFrames;
    }
}

ProfilerEngine& GlobalProfiler() {
    static ProfilerEngine instance;
    return instance;
}

// =========================================================================
// Free-Function Facade
// =========================================================================

void StartProfiling(std::uint64_t nowUs) { GlobalProfiler().Start(nowUs); }
void StopProfiling() { GlobalProfiler().Stop(); }
void ResetProfilerSamples() { GlobalProfiler().ResetSamples(); }
void EnterFrame(int inst, std::uintptr_t codePos, std::string_view name, std::uint64_t nowUs) {
    GlobalProfiler().EnterFrame(inst, codePos, name, nowUs);
}
void ExitFrame(int inst, std::uint64_t nowUs) { GlobalProfiler().ExitFrame(inst, nowUs); }
void UnwindToDepth(int inst, std::size_t targetDepth, std::uint64_t nowUs) {
    GlobalProfiler().UnwindToDepth(inst, targetDepth, nowUs);
}
void RecordMark(std::string_view label, std::uint64_t nowUs) { GlobalProfiler().RecordMark(label, nowUs); }
void CommitFrame(std::uint64_t nowUs) { GlobalProfiler().CommitFrame(nowUs); }
std::vector<FunctionStats> GetTopFunctions(int instFilter, std::size_t maxEntries, SortBy sortBy) {
    return GlobalProfiler().GetTopFunctions(instFilter, maxEntries, sortBy);
}
std::vector<ProfileMark> GetMarks() { return GlobalProfiler().GetMarks(); }
std::vector<FrameSample> GetFrameHistory() { return GlobalProfiler().GetFrameHistory(); }
std::uint64_t GetTotalSamples() noexcept { return GlobalProfiler().GetTotalSamples(); }

void SetFreecamEnabled(bool enabled, const float* origin, const float* angles, float fov) {
    GlobalProfiler().SetFreecamEnabled(enabled, origin, angles, fov);
}
void SetFreecamSpeed(float speed) { GlobalProfiler().SetFreecamSpeed(speed); }
FreecamState GetFreecamState() { return GlobalProfiler().GetFreecamState(); }
bool AddSplinePoint(const float origin[3], const float angles[3], float fov, float timeSec) {
    return GlobalProfiler().AddSplinePoint(origin, angles, fov, timeSec);
}
void ClearSpline() { GlobalProfiler().ClearSpline(); }
std::size_t GetSplinePointCount() { return GlobalProfiler().GetSplinePointCount(); }
bool PlaySpline(bool loop) { return GlobalProfiler().PlaySpline(loop); }
void StopSpline() { GlobalProfiler().StopSpline(); }
bool TickFreecam(float dtSec, float outOrigin[3], float outAngles[3], float& outFov) {
    return GlobalProfiler().TickFreecam(dtSec, outOrigin, outAngles, outFov);
}

bool ReplayStartRecord(std::size_t maxFrames) { return GlobalProfiler().ReplayStartRecord(maxFrames); }
bool ReplayRecordFrame(std::uint32_t timeMs,
                       const float origin[3],
                       const float angles[3],
                       const float velocity[3],
                       std::uint32_t buttons) {
    return GlobalProfiler().ReplayRecordFrame(timeMs, origin, angles, velocity, buttons);
}
void ReplayStop() { GlobalProfiler().ReplayStop(); }
bool ReplayStartPlay() { return GlobalProfiler().ReplayStartPlay(); }
bool ReplaySample(std::uint32_t timeMs, ReplayFrame& outFrame) {
    return GlobalProfiler().ReplaySample(timeMs, outFrame);
}
std::size_t ReplayGetFrameCount() { return GlobalProfiler().ReplayGetFrameCount(); }
void ReplayClear() { GlobalProfiler().ReplayClear(); }

void ResetInstance(int inst) { GlobalProfiler().ResetInstance(inst); }
void ResetAll() { GlobalProfiler().ResetAll(); }

} // namespace se::profiler
