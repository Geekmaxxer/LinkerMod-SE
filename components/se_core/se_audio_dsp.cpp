#include "se_audio_dsp.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

namespace se::audio {
namespace {

constexpr double kTwoPi = 6.28318530717958647692;
constexpr float kDenormalEps = 1e-24f;

inline float ClampF(float v, float lo, float hi) noexcept {
    if (!std::isfinite(v)) return lo;
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

inline float FlushDenormal(float v) noexcept {
    return (!std::isfinite(v) || std::fabs(v) < kDenormalEps) ? 0.0f : v;
}

inline float SanitizeSample(float v) noexcept {
    return std::isfinite(v) ? v : 0.0f;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) return false;
    }
    return true;
}

} // namespace

// =========================================================================
// BiquadFilter
// =========================================================================

FilterType ParseFilterType(std::string_view typeStr) noexcept {
    if (typeStr.empty() ||
        EqualsIgnoreCase(typeStr, "none") ||
        EqualsIgnoreCase(typeStr, "off") ||
        EqualsIgnoreCase(typeStr, "bypass")) {
        return FilterType::None;
    }
    if (EqualsIgnoreCase(typeStr, "lpf") ||
        EqualsIgnoreCase(typeStr, "lowpass") ||
        EqualsIgnoreCase(typeStr, "low_pass") ||
        EqualsIgnoreCase(typeStr, "low")) {
        return FilterType::LowPass;
    }
    if (EqualsIgnoreCase(typeStr, "hpf") ||
        EqualsIgnoreCase(typeStr, "highpass") ||
        EqualsIgnoreCase(typeStr, "high_pass") ||
        EqualsIgnoreCase(typeStr, "high")) {
        return FilterType::HighPass;
    }
    if (EqualsIgnoreCase(typeStr, "bpf") ||
        EqualsIgnoreCase(typeStr, "bandpass") ||
        EqualsIgnoreCase(typeStr, "band_pass") ||
        EqualsIgnoreCase(typeStr, "band")) {
        return FilterType::BandPass;
    }
    return FilterType::None;
}

BiquadCoeffs ComputeBiquadCoeffs(FilterType type, float cutoffHz, float q,
                                 std::uint32_t sampleRate) noexcept {
    BiquadCoeffs c{};
    c.type = type;
    if (type == FilterType::None || sampleRate == 0u) {
        c.type = FilterType::None;
        return c;
    }

    const float sr = static_cast<float>(sampleRate);
    const float safeCutoff = ClampF(cutoffHz, 20.0f, sr * 0.45f);
    const float safeQ = ClampF(q, 0.1f, 20.0f);

    const double w0 = (kTwoPi * static_cast<double>(safeCutoff)) / static_cast<double>(sr);
    const double cosW0 = std::cos(w0);
    const double sinW0 = std::sin(w0);
    const double alpha = sinW0 / (2.0 * static_cast<double>(safeQ));

    double b0 = 1.0, b1 = 0.0, b2 = 0.0;
    const double a0 = 1.0 + alpha;
    const double a1 = -2.0 * cosW0;
    const double a2 = 1.0 - alpha;

    switch (type) {
    case FilterType::LowPass:
        b0 = (1.0 - cosW0) * 0.5;
        b1 = 1.0 - cosW0;
        b2 = (1.0 - cosW0) * 0.5;
        break;
    case FilterType::HighPass:
        b0 = (1.0 + cosW0) * 0.5;
        b1 = -(1.0 + cosW0);
        b2 = (1.0 + cosW0) * 0.5;
        break;
    case FilterType::BandPass:
        b0 = alpha;
        b1 = 0.0;
        b2 = -alpha;
        break;
    default:
        c.type = FilterType::None;
        return c;
    }

    const double invA0 = 1.0 / a0;
    c.b0 = static_cast<float>(b0 * invA0);
    c.b1 = static_cast<float>(b1 * invA0);
    c.b2 = static_cast<float>(b2 * invA0);
    c.a1 = static_cast<float>(a1 * invA0);
    c.a2 = static_cast<float>(a2 * invA0);
    return c;
}

void BiquadFilter::SetParams(FilterType type, float cutoffHz, float q,
                             std::uint32_t sampleRate) noexcept {
    const BiquadCoeffs c = ComputeBiquadCoeffs(type, cutoffHz, q, sampleRate);

    while (writer_lock_.test_and_set(std::memory_order_acquire)) {
    }
    const std::uint32_t s = seq_.load(std::memory_order_relaxed);
    seq_.store(s + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);

    if (c.type == FilterType::None) {
        clear_gen_.store(clear_gen_.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    }
    shared_b0_.store(c.b0, std::memory_order_relaxed);
    shared_b1_.store(c.b1, std::memory_order_relaxed);
    shared_b2_.store(c.b2, std::memory_order_relaxed);
    shared_a1_.store(c.a1, std::memory_order_relaxed);
    shared_a2_.store(c.a2, std::memory_order_relaxed);
    active_type_.store(static_cast<std::uint8_t>(c.type), std::memory_order_release);

    seq_.store(s + 2u, std::memory_order_release);
    writer_lock_.clear(std::memory_order_release);
}

void BiquadFilter::Clear() noexcept {
    SetParams(FilterType::None, 1000.0f, 0.70710678f, kDspDefaultSampleRate);
}

void BiquadFilter::ResetState() noexcept {
    z1_l_ = 0.0f;
    z2_l_ = 0.0f;
    z1_r_ = 0.0f;
    z2_r_ = 0.0f;
}

void BiquadFilter::SyncLocalCoeffs() noexcept {
    const std::uint32_t s1 = seq_.load(std::memory_order_acquire);
    if (s1 == local_seq_ || (s1 & 1u) != 0u) {
        return;
    }

    BiquadCoeffs snap{};
    snap.type = static_cast<FilterType>(active_type_.load(std::memory_order_relaxed));
    snap.b0 = shared_b0_.load(std::memory_order_relaxed);
    snap.b1 = shared_b1_.load(std::memory_order_relaxed);
    snap.b2 = shared_b2_.load(std::memory_order_relaxed);
    snap.a1 = shared_a1_.load(std::memory_order_relaxed);
    snap.a2 = shared_a2_.load(std::memory_order_relaxed);
    const std::uint32_t clearGen = clear_gen_.load(std::memory_order_relaxed);

    std::atomic_thread_fence(std::memory_order_acquire);
    const std::uint32_t s2 = seq_.load(std::memory_order_acquire);
    if (s1 == s2) {
        if (clearGen != local_clear_gen_ ||
            snap.type == FilterType::None ||
            (local_coeffs_.type == FilterType::None && snap.type != FilterType::None)) {
            ResetState();
            local_clear_gen_ = clearGen;
        }
        local_coeffs_ = snap;
        local_seq_ = s1;
    }
}

void BiquadFilter::ProcessSample(float& l, float& r) noexcept {
    if (IsBypassed()) {
        SyncLocalCoeffs();
        return;
    }
    SyncLocalCoeffs();
    if (local_coeffs_.type == FilterType::None) {
        return;
    }

    const float b0 = local_coeffs_.b0;
    const float b1 = local_coeffs_.b1;
    const float b2 = local_coeffs_.b2;
    const float a1 = local_coeffs_.a1;
    const float a2 = local_coeffs_.a2;

    const float inL = SanitizeSample(l);
    float outL = b0 * inL + z1_l_;
    if (!std::isfinite(outL)) outL = 0.0f;
    z1_l_ = FlushDenormal(b1 * inL - a1 * outL + z2_l_);
    z2_l_ = FlushDenormal(b2 * inL - a2 * outL);
    l = outL;

    const float inR = SanitizeSample(r);
    float outR = b0 * inR + z1_r_;
    if (!std::isfinite(outR)) outR = 0.0f;
    z1_r_ = FlushDenormal(b1 * inR - a1 * outR + z2_r_);
    z2_r_ = FlushDenormal(b2 * inR - a2 * outR);
    r = outR;
}

void BiquadFilter::ProcessStereo(float* interleavedStereo, std::size_t frameCount) noexcept {
    if (!interleavedStereo || frameCount == 0u) return;
    if (IsBypassed()) {
        SyncLocalCoeffs();
        return;
    }
    SyncLocalCoeffs();
    if (local_coeffs_.type == FilterType::None) {
        return;
    }

    const float b0 = local_coeffs_.b0;
    const float b1 = local_coeffs_.b1;
    const float b2 = local_coeffs_.b2;
    const float a1 = local_coeffs_.a1;
    const float a2 = local_coeffs_.a2;

    float z1L = z1_l_;
    float z2L = z2_l_;
    float z1R = z1_r_;
    float z2R = z2_r_;

    for (std::size_t i = 0; i < frameCount; ++i) {
        const float inL = SanitizeSample(interleavedStereo[i * 2u]);
        float outL = b0 * inL + z1L;
        if (!std::isfinite(outL)) outL = 0.0f;
        z1L = FlushDenormal(b1 * inL - a1 * outL + z2L);
        z2L = FlushDenormal(b2 * inL - a2 * outL);
        interleavedStereo[i * 2u] = outL;

        const float inR = SanitizeSample(interleavedStereo[i * 2u + 1u]);
        float outR = b0 * inR + z1R;
        if (!std::isfinite(outR)) outR = 0.0f;
        z1R = FlushDenormal(b1 * inR - a1 * outR + z2R);
        z2R = FlushDenormal(b2 * inR - a2 * outR);
        interleavedStereo[i * 2u + 1u] = outR;
    }

    z1_l_ = z1L;
    z2_l_ = z2L;
    z1_r_ = z1R;
    z2_r_ = z2R;
}

// =========================================================================
// StereoReverb
// =========================================================================

StereoReverb::StereoReverb() noexcept {
    static constexpr std::size_t kCombLensL[kNumCombs] = {1213u, 1301u, 1487u, 1699u};
    static constexpr std::size_t kCombLensR[kNumCombs] = {1237u, 1327u, 1511u, 1723u};
    static constexpr std::size_t kApLensL[kNumAllpasses] = {241u, 607u};
    static constexpr std::size_t kApLensR[kNumAllpasses] = {263u, 631u};

    for (std::size_t i = 0; i < kNumCombs; ++i) {
        comb_l_[i].len = kCombLensL[i];
        comb_r_[i].len = kCombLensR[i];
    }
    for (std::size_t i = 0; i < kNumAllpasses; ++i) {
        ap_l_[i].len = kApLensL[i];
        ap_r_[i].len = kApLensR[i];
    }
    ClearDelayLines();
}

void StereoReverb::ClearDelayLines() noexcept {
    for (auto& c : comb_l_) {
        c.buf.fill(0.0f);
        c.idx = 0u;
        c.filter_store = 0.0f;
    }
    for (auto& c : comb_r_) {
        c.buf.fill(0.0f);
        c.idx = 0u;
        c.filter_store = 0.0f;
    }
    for (auto& a : ap_l_) {
        a.buf.fill(0.0f);
        a.idx = 0u;
    }
    for (auto& a : ap_r_) {
        a.buf.fill(0.0f);
        a.idx = 0u;
    }
}

void StereoReverb::SetParams(float wetMix, float roomSize, float damping) noexcept {
    room_size_.store(ClampF(roomSize, 0.0f, 1.0f), std::memory_order_relaxed);
    damping_.store(ClampF(damping, 0.0f, 1.0f), std::memory_order_relaxed);
    wet_mix_.store(ClampF(wetMix, 0.0f, 1.0f), std::memory_order_release);
}

void StereoReverb::Clear() noexcept {
    wet_mix_.store(0.0f, std::memory_order_release);
    pending_clear_.store(true, std::memory_order_release);
}

void StereoReverb::ResetImmediate() noexcept {
    wet_mix_.store(0.0f, std::memory_order_release);
    pending_clear_.store(false, std::memory_order_release);
    ClearDelayLines();
}

void StereoReverb::ProcessStereo(float* interleavedStereo, std::size_t frameCount) noexcept {
    const float wet = wet_mix_.load(std::memory_order_acquire);
    if (wet <= 0.0001f) {
        if (pending_clear_.exchange(false, std::memory_order_acq_rel)) {
            ClearDelayLines();
        }
        return;
    }
    const float room = room_size_.load(std::memory_order_relaxed);
    const float damp = damping_.load(std::memory_order_relaxed);
    ProcessStereoWithParams(interleavedStereo, frameCount, wet, room, damp);
}

void StereoReverb::ProcessStereoWithParams(float* interleavedStereo, std::size_t frameCount,
                                           float wetMix, float roomSize, float damping) noexcept {
    if (!interleavedStereo || frameCount == 0u) return;
    if (pending_clear_.exchange(false, std::memory_order_acq_rel)) {
        ClearDelayLines();
    }
    const float wet = ClampF(wetMix, 0.0f, 1.0f);
    if (wet <= 0.0001f) {
        return;
    }

    const float safeRoom = ClampF(roomSize, 0.0f, 1.0f);
    const float safeDamp = ClampF(damping, 0.0f, 1.0f);

    const float feedback = 0.70f + safeRoom * 0.27f;
    const float damp1 = safeDamp * 0.45f;
    const float damp2 = 1.0f - damp1;
    const float dry = 1.0f - wet;

    for (std::size_t i = 0; i < frameCount; ++i) {
        const float inL = SanitizeSample(interleavedStereo[i * 2u]);
        const float inR = SanitizeSample(interleavedStereo[i * 2u + 1u]);
        float monoIn = (inL + inR) * 0.5f;
        if (!std::isfinite(monoIn)) monoIn = 0.0f;

        float sumL = 0.0f;
        float sumR = 0.0f;

        for (std::size_t c = 0; c < kNumCombs; ++c) {
            auto& cl = comb_l_[c];
            const float outL = cl.buf[cl.idx];
            cl.filter_store = FlushDenormal(outL * damp2 + cl.filter_store * damp1);
            cl.buf[cl.idx] = FlushDenormal(monoIn + cl.filter_store * feedback);
            if (++cl.idx >= cl.len) cl.idx = 0u;
            sumL += outL;

            auto& cr = comb_r_[c];
            const float outR = cr.buf[cr.idx];
            cr.filter_store = FlushDenormal(outR * damp2 + cr.filter_store * damp1);
            cr.buf[cr.idx] = FlushDenormal(monoIn + cr.filter_store * feedback);
            if (++cr.idx >= cr.len) cr.idx = 0u;
            sumR += outR;
        }

        float wetL = FlushDenormal(sumL * 0.25f);
        float wetR = FlushDenormal(sumR * 0.25f);

        for (std::size_t a = 0; a < kNumAllpasses; ++a) {
            auto& al = ap_l_[a];
            const float bufL = al.buf[al.idx];
            float outL = -wetL + bufL;
            if (!std::isfinite(outL)) outL = 0.0f;
            al.buf[al.idx] = FlushDenormal(wetL + bufL * 0.5f);
            if (++al.idx >= al.len) al.idx = 0u;
            wetL = outL;

            auto& ar = ap_r_[a];
            const float bufR = ar.buf[ar.idx];
            float outR = -wetR + bufR;
            if (!std::isfinite(outR)) outR = 0.0f;
            ar.buf[ar.idx] = FlushDenormal(wetR + bufR * 0.5f);
            if (++ar.idx >= ar.len) ar.idx = 0u;
            wetR = outR;
        }

        const float finalL = inL * dry + wetL * wet;
        const float finalR = inR * dry + wetR * wet;
        interleavedStereo[i * 2u] = std::isfinite(finalL) ? finalL : 0.0f;
        interleavedStereo[i * 2u + 1u] = std::isfinite(finalR) ? finalR : 0.0f;
    }
}

// =========================================================================
// ReverbZone
// =========================================================================

void ReverbZone::Set(std::string_view zoneId, const float boxMins[3], const float boxMaxs[3],
                     float wetMix, float roomSize, float damp) noexcept {
    std::memset(id, 0, sizeof(id));
    const std::size_t copyLen = std::min<std::size_t>(zoneId.size(), kMaxIdLen - 1u);
    if (copyLen > 0u) {
        std::memcpy(id, zoneId.data(), copyLen);
    }
    for (int axis = 0; axis < 3; ++axis) {
        const float a = (boxMins && std::isfinite(boxMins[axis])) ? boxMins[axis] : 0.0f;
        const float b = (boxMaxs && std::isfinite(boxMaxs[axis])) ? boxMaxs[axis] : 0.0f;
        mins[axis] = (a < b) ? a : b;
        maxs[axis] = (a < b) ? b : a;
    }
    wet = ClampF(wetMix, 0.0f, 1.0f);
    room_size = ClampF(roomSize, 0.0f, 1.0f);
    damping = ClampF(damp, 0.0f, 1.0f);
    active = true;
}

bool ReverbZone::Contains(const float pos[3]) const noexcept {
    if (!active || !pos) return false;
    return pos[0] >= mins[0] && pos[0] <= maxs[0] &&
           pos[1] >= mins[1] && pos[1] <= maxs[1] &&
           pos[2] >= mins[2] && pos[2] <= maxs[2];
}

bool EvaluateReverbZones(const ReverbZone* zones, std::size_t count,
                         const float listenerPos[3],
                         float& outWet, float& outRoomSize, float& outDamping) noexcept {
    outWet = 0.0f;
    outRoomSize = 0.5f;
    outDamping = 0.4f;
    if (!zones || count == 0u || !listenerPos) return false;

    bool found = false;
    for (std::size_t i = 0; i < count; ++i) {
        if (!zones[i].Contains(listenerPos)) continue;
        if (!found || zones[i].wet > outWet) {
            outWet = zones[i].wet;
            outRoomSize = zones[i].room_size;
            outDamping = zones[i].damping;
            found = true;
        }
    }
    return found;
}

// =========================================================================
// FadeEnvelope
// =========================================================================

void FadeEnvelope::Start(float currentValue, float targetValue, std::uint32_t durationMs,
                         bool stopAtEnd, FadeCurve fadeCurve, std::uint32_t sampleRate) noexcept {
    start_value = std::isfinite(currentValue) ? currentValue : 1.0f;
    target_value = std::isfinite(targetValue) ? targetValue : 1.0f;
    stop_at_end = stopAtEnd;
    curve = fadeCurve;
    elapsed_frames = 0u;
    const std::uint32_t sr = (sampleRate == 0u) ? kDspDefaultSampleRate : sampleRate;
    total_frames = (static_cast<std::uint64_t>(durationMs) * static_cast<std::uint64_t>(sr)) / 1000ull;
    active = true;
}

void FadeEnvelope::Cancel() noexcept {
    active = false;
    stop_at_end = false;
    elapsed_frames = 0u;
    total_frames = 0u;
}

float FadeEnvelope::EvaluateAtProgress(double t) const noexcept {
    if (t <= 0.0) return start_value;
    if (t >= 1.0) return target_value;
    if (curve == FadeCurve::Exponential) {
        if (start_value > 1e-4f && target_value > 1e-4f) {
            return static_cast<float>(
                static_cast<double>(start_value) *
                std::pow(static_cast<double>(target_value) / static_cast<double>(start_value), t));
        }
        const double eased = (target_value < start_value) ? (1.0 - (1.0 - t) * (1.0 - t)) : (t * t);
        return static_cast<float>(start_value + (target_value - start_value) * eased);
    }
    return static_cast<float>(start_value + (target_value - start_value) * t);
}

float FadeEnvelope::StepSample(bool& outTriggerStop) noexcept {
    outTriggerStop = false;
    if (!active) {
        return target_value;
    }
    if (total_frames == 0u) {
        active = false;
        outTriggerStop = stop_at_end;
        return target_value;
    }
    ++elapsed_frames;
    if (elapsed_frames >= total_frames) {
        elapsed_frames = total_frames;
        active = false;
        outTriggerStop = stop_at_end;
        return target_value;
    }
    const double t = static_cast<double>(elapsed_frames) / static_cast<double>(total_frames);
    return EvaluateAtProgress(t);
}

bool FadeEnvelope::Advance(std::size_t frameCount, float& currentValue) noexcept {
    if (!active) {
        return false;
    }
    if (total_frames == 0u) {
        currentValue = target_value;
        active = false;
        return stop_at_end;
    }
    elapsed_frames += static_cast<std::uint64_t>(frameCount);
    if (elapsed_frames >= total_frames) {
        elapsed_frames = total_frames;
        currentValue = target_value;
        active = false;
        return stop_at_end;
    }
    const double t = static_cast<double>(elapsed_frames) / static_cast<double>(total_frames);
    currentValue = EvaluateAtProgress(t);
    return false;
}

// =========================================================================
// MusicStemGroup
// =========================================================================

bool MusicStemGroup::Init(std::uint32_t groupId, const std::uint32_t* handles,
                          std::size_t count, bool loopPlayback) noexcept {
    if (groupId == 0u || !handles || count == 0u || count > kMaxStemsPerGroup) {
        return false;
    }
    Stop();
    group_id = groupId;
    stem_count = count;
    shared_frame_pos = 0.0;
    master_pitch = 1.0f;
    loop = loopPlayback;
    for (std::size_t i = 0; i < count; ++i) {
        stems[i].voice_handle = handles[i];
        stems[i].volume = 1.0f;
        stems[i].volume_fade.Cancel();
    }
    active = true;
    return true;
}

bool MusicStemGroup::SetStemVolume(std::size_t stemIdx, float targetVol, std::uint32_t fadeMs,
                                   std::uint32_t sampleRate) noexcept {
    if (!active || stemIdx >= stem_count) return false;
    const float clamped = ClampF(targetVol, 0.0f, 2.0f);
    if (fadeMs == 0u) {
        stems[stemIdx].volume_fade.Cancel();
        stems[stemIdx].volume = clamped;
    } else {
        stems[stemIdx].volume_fade.Start(stems[stemIdx].volume, clamped, fadeMs,
                                         false, FadeCurve::Linear, sampleRate);
    }
    return true;
}

bool MusicStemGroup::Crossfade(std::size_t activeStemIdx, std::uint32_t fadeMs,
                               std::uint32_t sampleRate) noexcept {
    if (!active || activeStemIdx >= stem_count) return false;
    for (std::size_t i = 0; i < stem_count; ++i) {
        const float target = (i == activeStemIdx) ? 1.0f : 0.0f;
        SetStemVolume(i, target, fadeMs, sampleRate);
    }
    return true;
}

void MusicStemGroup::Stop() noexcept {
    active = false;
    group_id = 0u;
    stem_count = 0u;
    shared_frame_pos = 0.0;
    master_pitch = 1.0f;
    for (auto& s : stems) {
        s.voice_handle = 0u;
        s.volume = 0.0f;
        s.volume_fade.Cancel();
    }
}

int MusicStemGroup::FindStemIndexByHandle(std::uint32_t handle) const noexcept {
    if (!active || handle == 0u) return -1;
    for (std::size_t i = 0; i < stem_count; ++i) {
        if (stems[i].voice_handle == handle) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// =========================================================================
// LevelMeter
// =========================================================================

void LevelMeter::Reset() noexcept {
    peak_.store(0.0f, std::memory_order_release);
    rms_.store(0.0f, std::memory_order_release);
}

void LevelMeter::UpdateBlock(const float* interleavedStereo, std::size_t frameCount) noexcept {
    if (!interleavedStereo || frameCount == 0u) {
        UpdateFromStats(0.0f, 0.0, 0u);
        return;
    }
    const std::size_t totalSamples = frameCount * 2u;
    float blockPeak = 0.0f;
    double sumSq = 0.0;
    for (std::size_t i = 0; i < totalSamples; ++i) {
        const float s = SanitizeSample(interleavedStereo[i]);
        const float a = std::fabs(s);
        if (a > blockPeak) blockPeak = a;
        sumSq += static_cast<double>(s) * static_cast<double>(s);
    }
    UpdateFromStats(blockPeak, sumSq, totalSamples);
}

void LevelMeter::UpdateFromStats(float blockPeak, double sumSq, std::size_t sampleCount) noexcept {
    const float safeBlockPeak = (std::isfinite(blockPeak) && blockPeak >= 0.0f) ? blockPeak : 0.0f;
    const double safeSumSq = (std::isfinite(sumSq) && sumSq >= 0.0) ? sumSq : 0.0;
    float prevPeak = peak_.load(std::memory_order_relaxed);
    if (!std::isfinite(prevPeak) || prevPeak < 0.0f) {
        prevPeak = 0.0f;
    }
    const float decayed = prevPeak * 0.85f;
    const float nextPeak = (safeBlockPeak >= decayed) ? safeBlockPeak : (decayed < 1e-6f ? 0.0f : decayed);
    float nextRms = (sampleCount > 0u)
        ? static_cast<float>(std::sqrt(safeSumSq / static_cast<double>(sampleCount)))
        : 0.0f;
    if (!std::isfinite(nextRms) || nextRms < 0.0f) {
        nextRms = 0.0f;
    }
    peak_.store(nextPeak, std::memory_order_release);
    rms_.store(nextRms, std::memory_order_release);
}

} // namespace se::audio
