#include "stdafx.h"
#include "se_audio_v3_bridge.hpp"
#include "se_script_vm.hpp"

#include "../se_core/se_audio_engine.hpp"
#include "../se_core/se_audio_v3.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_script_registry.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace {

// =========================================================================
// Verified Retail BlackOps.exe Addresses (0x00400000)
// =========================================================================

using G_TraceCapsule_t = void(__cdecl*)(trace_t* results, const float* start, const float* mins,
                                        const float* maxs, const float* end, int passEntityNum,
                                        int contentMask, void* colContext);
using ColContextInit_t = void(__thiscall*)(void* ctx);

const auto kG_TraceCapsule = reinterpret_cast<G_TraceCapsule_t>(0x004EE360u);
const auto kColContextInit = reinterpret_cast<ColContextInit_t>(0x004B3E90u);

constexpr std::uintptr_t kClientConnStateAddr = 0x02910164u;
constexpr std::uintptr_t kCgArrayPtrAddr      = 0x02FF5354u;
constexpr std::size_t    kCgRefdefOffset      = 0x8C100u;
constexpr std::size_t    kRefdefViewOrgOff    = 0x20u;

constexpr int kLocalPlayerPassEntNum = 0;
constexpr int kContentsSolidMask     = 0x00000001; // CONTENTS_SOLID (world/brush wall geometry)
constexpr int kContentsWaterMask     = 0x00000020; // CONTENTS_WATER (water volumes)

constexpr float kTraceRateHz         = 15.0f;
constexpr float kTraceIntervalSec    = 1.0f / kTraceRateHz;
constexpr float kV3UpdateIntervalSec = 0.05f; // 20 Hz game-rate audio geometry/Doppler step

static_assert(sizeof(col_context_t) == 0x28u, "col_context_t must be 40 bytes");
static_assert(sizeof(trace_t) == 0x38u, "trace_t must be 56 bytes");

bool g_traceAddrsChecked = false;
bool g_gTraceVerified = false;
bool g_colCtxVerified = false;
float g_traceAccumSec = kTraceIntervalSec; // run initial trace on first active frame
float g_v3StepAccumSec = kV3UpdateIntervalSec; // run initial step on first active frame

struct CachedTraceState {
    std::uint32_t handle = 0u;
    bool valid = false;
    bool los_blocked = false;
    bool voice_underwater = false;
};

std::array<CachedTraceState, se::audio_v3::kMaxAudioV3Slots> g_traceCache{};
bool g_cachedListenerUnderwater = false;

void EnsureTraceAddressesVerified() {
    if (g_traceAddrsChecked) return;
    g_traceAddrsChecked = true;

    static constexpr std::uint8_t kExpTraceCapsule[16] = {
        0x8B, 0x44, 0x24, 0x18, 0x83, 0xEC, 0x0C, 0x50,
        0x8D, 0x4C, 0x24, 0x04, 0x51, 0xE8, 0x5E, 0x48
    };
    static constexpr std::uint8_t kExpColContextInit[16] = {
        0x8B, 0xC1, 0x33, 0xC9, 0xBA, 0xFF, 0x03, 0x00,
        0x00, 0x89, 0x08, 0x89, 0x48, 0x04, 0x89, 0x48
    };

    g_gTraceVerified = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(0x004EE360u), kExpTraceCapsule, sizeof(kExpTraceCapsule));
    g_colCtxVerified = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(0x004B3E90u), kExpColContextInit, sizeof(kExpColContextInit));

    se::log::Info("audio_v3", "trace verification g_trace=%d col_ctx=%d",
                  g_gTraceVerified ? 1 : 0, g_colCtxVerified ? 1 : 0);
}

// =========================================================================
// Pure-POD SEH Helpers (no C++ destructors inside __try frames)
// =========================================================================

static int TryReadLiveListenerPosSeh(float outPos[3]) {
    if (!outPos) return 0;
    __try {
        const int connState = *reinterpret_cast<const int*>(kClientConnStateAddr);
        const std::uint8_t* cg = *reinterpret_cast<const std::uint8_t* const*>(kCgArrayPtrAddr);
        if (connState != 10 || !cg) return 0;

        const std::uint8_t* refdef = cg + kCgRefdefOffset;
        float pos[3]{};
        std::memcpy(pos, refdef + kRefdefViewOrgOff, sizeof(pos));
        if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) {
            return 0;
        }
        outPos[0] = pos[0];
        outPos[1] = pos[1];
        outPos[2] = pos[2];
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int RunOcclusionRayTraceSeh(const float start[3], const float end[3],
                                   int contentMask, int useServerTrace,
                                   trace_t* outTrace) {
    if (!start || !end || !outTrace) return 0;
    __try {
        alignas(8) std::uint8_t colCtxBuf[40]{};
        kColContextInit(colCtxBuf);

        const float zeroBounds[3]{0.0f, 0.0f, 0.0f};
        std::memset(outTrace, 0, sizeof(*outTrace));
        outTrace->fraction = 1.0f;

        if (useServerTrace) {
            kG_TraceCapsule(outTrace, start, zeroBounds, zeroBounds, end,
                            kLocalPlayerPassEntNum, contentMask, colCtxBuf);
        } else {
            CG_TraceCapsule(outTrace, start, zeroBounds, zeroBounds, end,
                            kLocalPlayerPassEntNum, contentMask,
                            reinterpret_cast<col_context_t*>(colCtxBuf));
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool TraceLineBlocked(const float listenerPos[3], const float voicePos[3], bool useServerTrace) {
    if (!g_colCtxVerified) return false;
    if (useServerTrace && !g_gTraceVerified) return false;

    trace_t tr{};
    if (RunOcclusionRayTraceSeh(listenerPos, voicePos, kContentsSolidMask,
                                useServerTrace ? 1 : 0, &tr) == 0) {
        return false;
    }
    return (tr.fraction < 0.99f) || tr.startsolid || tr.allsolid;
}

bool TracePointUnderwater(const float pos[3], bool useServerTrace) {
    if (!g_colCtxVerified) return false;
    if (useServerTrace && !g_gTraceVerified) return false;

    const float endPos[3]{pos[0], pos[1], pos[2] + 1.0f};
    trace_t tr{};
    if (RunOcclusionRayTraceSeh(pos, endPos, kContentsWaterMask,
                                useServerTrace ? 1 : 0, &tr) == 0) {
        return false;
    }
    return tr.startsolid || tr.allsolid || (tr.fraction < 1.0f) || ((tr.cflags & kContentsWaterMask) != 0);
}

CachedTraceState* FindOrAllocTraceCache(std::uint32_t handle) {
    CachedTraceState* freeSlot = nullptr;
    for (auto& e : g_traceCache) {
        if (e.valid && e.handle == handle) return &e;
        if (!e.valid && !freeSlot) freeSlot = &e;
    }
    if (freeSlot) {
        freeSlot->handle = handle;
        freeSlot->valid = true;
        freeSlot->los_blocked = false;
        freeSlot->voice_underwater = false;
    }
    return freeSlot;
}

void ClearTraceCacheHandle(std::uint32_t handle) {
    for (auto& e : g_traceCache) {
        if (e.valid && e.handle == handle) {
            e = CachedTraceState{};
        }
    }
}

// =========================================================================
// VM Argument & Return Helpers
// =========================================================================

int SafeFloatToInt(float v, int defVal) noexcept {
    if (!std::isfinite(v)) return defVal;
    const double d = static_cast<double>(v);
    if (d >= static_cast<double>((std::numeric_limits<int>::max)())) {
        return (std::numeric_limits<int>::max)();
    }
    if (d <= static_cast<double>((std::numeric_limits<int>::min)())) {
        return (std::numeric_limits<int>::min)();
    }
    return static_cast<int>(d);
}

bool TryReadFiniteNumArg(scriptInstance_t inst, unsigned int idx, float& outVal) {
    if (se::vm::GetNumParam(inst) <= idx) return false;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(idx, inst);
        if (!std::isfinite(v)) return false;
        outVal = v;
        return true;
    }
    if (t == se::vm::kVarInteger) {
        outVal = static_cast<float>(se::vm::GetInt(idx, inst));
        return true;
    }
    return false;
}

bool ReadOptionalFiniteNumArg(scriptInstance_t inst, unsigned int idx, float defVal, float& outVal) {
    if (se::vm::GetNumParam(inst) <= idx || se::vm::GetType(idx, inst) == se::vm::kVarUndefined) {
        outVal = defVal;
        return true;
    }
    return TryReadFiniteNumArg(inst, idx, outVal);
}

int ReadIntArg(scriptInstance_t inst, unsigned int idx, int defVal) {
    if (se::vm::GetNumParam(inst) <= idx) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return SafeFloatToInt(se::vm::GetFloat(idx, inst), defVal);
    return defVal;
}

bool TryReadIntArg(scriptInstance_t inst, unsigned int idx, int& outVal) {
    if (se::vm::GetNumParam(inst) <= idx) return false;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) {
        outVal = se::vm::GetInt(idx, inst);
        return true;
    }
    if (t == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(idx, inst);
        if (!std::isfinite(v)) return false;
        outVal = SafeFloatToInt(v, 0);
        return true;
    }
    return false;
}

template <scriptInstance_t Inst>
void AddArrayKeyFloat(const char* key, float val) {
    se::vm::AddFloat(val, Inst);
    const unsigned int strId = se::vm::SL_GetString(key, 0u, Inst);
    se::vm::AddArrayStringIndexed(strId, Inst);
    se::vm::SL_RemoveRefToString(Inst, strId);
}

// =========================================================================
// GSC & CSC Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioSetOcclusion() {
    if (se::vm::GetNumParam(Inst) < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    int rawHandle = 0;
    int enabledInt = 0;
    if (!TryReadIntArg(Inst, 0u, rawHandle) || rawHandle <= 0 ||
        !TryReadIntArg(Inst, 1u, enabledInt)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    float cutoffHz = se::audio_v3::kDefaultOccludedCutoffHz;
    float gainScale = se::audio_v3::kDefaultOccludedGainScale;
    if (!ReadOptionalFiniteNumArg(Inst, 2u, se::audio_v3::kDefaultOccludedCutoffHz, cutoffHz) ||
        !ReadOptionalFiniteNumArg(Inst, 3u, se::audio_v3::kDefaultOccludedGainScale, gainScale)) {
        se::vm::AddBool(false, Inst);
        return;
    }

    const auto handle = static_cast<std::uint32_t>(rawHandle);
    const bool enabled = (enabledInt != 0);

    const bool ok = se::audio_v3::SetOcclusion(handle, enabled, cutoffHz, gainScale);
    if (!enabled) {
        ClearTraceCacheHandle(handle);
        if (!se::audio_v3::IsInlineDspMode()) {
            se::audio::Engine().ClearFilter(static_cast<int>(handle));
        }
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioSetDoppler() {
    if (se::vm::GetNumParam(Inst) < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    int rawHandle = 0;
    float factor = 0.0f;
    if (!TryReadIntArg(Inst, 0u, rawHandle) || rawHandle <= 0 ||
        !TryReadFiniteNumArg(Inst, 1u, factor)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const auto handle = static_cast<std::uint32_t>(rawHandle);
    const float basePitch = se::audio_v3::GetVoiceBasePitch(handle);

    const bool ok = se::audio_v3::SetDoppler(handle, factor);
    if (ok && factor <= 0.0f) {
        se::audio::Engine().SetPitch(handle, basePitch);
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioGetV3State() {
    // Consume all input params BEFORE calling MakeArray so inparamcount remains intact.
    const int rawHandle = ReadIntArg(Inst, 0u, 0);
    const auto handle = (rawHandle > 0) ? static_cast<std::uint32_t>(rawHandle) : 0u;

    se::audio_v3::VoiceV3Snapshot snap{};
    se::audio_v3::GetVoiceEffectiveParams(handle, snap);

    se::vm::MakeArray(Inst);
    se::vm::AddArrayKeyInt("occlusion_enabled", snap.occlusion_enabled ? 1 : 0, Inst);
    se::vm::AddArrayKeyInt("occluded", snap.occluded ? 1 : 0, Inst);
    AddArrayKeyFloat<Inst>("cutoff_hz", snap.cutoff_hz);
    AddArrayKeyFloat<Inst>("gain_scale", snap.gain_scale);
    AddArrayKeyFloat<Inst>("doppler_factor", snap.doppler_factor);
    AddArrayKeyFloat<Inst>("doppler_pitch", snap.doppler_pitch);
}

} // namespace

void SE_RegisterAudioV3Builtins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };

    regBoth("se_audiosetocclusion",
            reinterpret_cast<void*>(&Builtin_SE_AudioSetOcclusion<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_AudioSetOcclusion<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_audiosetdoppler",
            reinterpret_cast<void*>(&Builtin_SE_AudioSetDoppler<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_AudioSetDoppler<SCRIPTINSTANCE_CLIENT>));
    regBoth("se_audiogetv3state",
            reinterpret_cast<void*>(&Builtin_SE_AudioGetV3State<SCRIPTINSTANCE_SERVER>),
            reinterpret_cast<void*>(&Builtin_SE_AudioGetV3State<SCRIPTINSTANCE_CLIENT>));

    se::script_reg::RegisterFeature("audio_v3");
    se::script_reg::RegisterFeature("audio_occlusion");
    se::script_reg::RegisterFeature("audio_doppler");
}

void SE_AudioV3UpdateOnGameFrame(float dtSec) {
    // Lock-free atomic fast-path skip: zero overhead when no voice uses v3 occlusion/Doppler.
    if (!se::audio_v3::HasActiveVoices()) {
        g_traceAccumSec = kTraceIntervalSec;
        g_v3StepAccumSec = kV3UpdateIntervalSec;
        return;
    }

    if (!std::isfinite(dtSec) || dtSec <= 0.0f) {
        return;
    }
    const float clampedDt = (dtSec > 0.25f) ? 0.25f : dtSec;

    // Accumulate high-frequency poll-loop deltas to a steady 20 Hz geometry/Doppler step
    // so scripts updating 3D emitters at 10-20 Hz never see Doppler velocity decay between ticks.
    g_v3StepAccumSec += clampedDt;
    if (g_v3StepAccumSec < kV3UpdateIntervalSec) {
        return;
    }
    const float stepDt = (g_v3StepAccumSec > 0.25f) ? 0.25f : g_v3StepAccumSec;
    g_v3StepAccumSec = 0.0f;

    float listenerPos[3]{0.0f, 0.0f, 0.0f};
    if (TryReadLiveListenerPosSeh(listenerPos) == 0) {
        return;
    }

    EnsureTraceAddressesVerified();

    g_traceAccumSec += stepDt;
    const bool doRaycastTick = (g_traceAccumSec >= kTraceIntervalSec);
    if (doRaycastTick) {
        g_traceAccumSec = 0.0f;
    }

    const bool useServerTrace = (com_sv_running != nullptr && com_sv_running->current.enabled);
    if (doRaycastTick) {
        g_cachedListenerUnderwater = TracePointUnderwater(listenerPos, useServerTrace);
    }

    std::uint32_t handles[se::audio_v3::kMaxAudioV3Slots]{};
    const std::size_t count = se::audio_v3::GetActiveHandles(handles, se::audio_v3::kMaxAudioV3Slots);
    const bool inlineDsp = se::audio_v3::IsInlineDspMode();

    for (std::size_t i = 0u; i < count; ++i) {
        const std::uint32_t h = handles[i];
        if (!se::audio::Engine().VoiceExists(h)) {
            se::audio_v3::ClearVoice(h);
            ClearTraceCacheHandle(h);
            continue;
        }
        if (!se::audio::Engine().IsPlaying(h)) {
            continue;
        }

        se::audio_v3::VoiceV3Snapshot snap{};
        if (!se::audio_v3::GetVoiceEffectiveParams(h, snap)) {
            continue;
        }

        float voicePos[3]{0.0f, 0.0f, 0.0f};
        if (!se::audio_v3::TryGetVoicePosition(h, voicePos)) {
            continue;
        }

        bool losBlocked = false;
        bool voiceUnderwater = false;
        if (snap.occlusion_enabled) {
            CachedTraceState* cache = FindOrAllocTraceCache(h);
            if (doRaycastTick) {
                losBlocked = TraceLineBlocked(listenerPos, voicePos, useServerTrace);
                voiceUnderwater = TracePointUnderwater(voicePos, useServerTrace);
                if (cache) {
                    cache->los_blocked = losBlocked;
                    cache->voice_underwater = voiceUnderwater;
                }
            } else if (cache) {
                losBlocked = cache->los_blocked;
                voiceUnderwater = cache->voice_underwater;
            }
        }

        se::audio_v3::UpdateVoiceGeometry(
            h, voicePos, listenerPos,
            g_cachedListenerUnderwater, voiceUnderwater, losBlocked,
            stepDt);

        if (!se::audio_v3::GetVoiceEffectiveParams(h, snap)) {
            continue;
        }

        // Push smoothed occlusion LPF onto se_audio_engine/se_audio_dsp unless
        // AudioEngine::MixChunkLocked invokes ProcessVoiceAudioBlock directly.
        if (snap.occlusion_enabled && !inlineDsp) {
            if (snap.cutoff_hz < (se::audio_v3::kOpenCutoffHz - 10.0f)) {
                se::audio::Engine().SetFilter(static_cast<int>(h), "lpf", snap.cutoff_hz, 0.70710678f);
            } else {
                se::audio::Engine().ClearFilter(static_cast<int>(h));
            }
        }

        // Apply Doppler pitch shift to the playing voice.
        if (snap.doppler_factor > 0.0f) {
            const float basePitch = se::audio_v3::GetVoiceBasePitch(h);
            se::audio::Engine().SetPitch(h, basePitch * snap.doppler_pitch);
        }
    }
}

void SE_ShutdownAudioV3() {
    se::audio_v3::ResetAll();
    g_traceCache.fill(CachedTraceState{});
    g_cachedListenerUnderwater = false;
    g_traceAccumSec = kTraceIntervalSec;
    g_v3StepAccumSec = kV3UpdateIntervalSec;
}
