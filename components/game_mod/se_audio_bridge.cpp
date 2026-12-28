#include "stdafx.h"
#include "se_audio_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_stdlib_bridge.hpp"

#include "../se_core/se_audio_engine.hpp"
#include "../se_core/se_audio_v3.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

namespace {

using SND_GetVoiceBaseVolume_t = float(__cdecl*)(int voice);
using SND_GetCinematicVolume_t = float(__cdecl*)();
using SND_StopSounds_t = void(__cdecl*)(int which);

const auto kSND_GetVoiceBaseVolume = reinterpret_cast<SND_GetVoiceBaseVolume_t>(0x004E8430u);
const auto kSND_GetCinematicVolume = reinterpret_cast<SND_GetCinematicVolume_t>(0x005F2AC0u);
const auto kSND_StopSounds = reinterpret_cast<SND_StopSounds_t>(0x004AF2A0u);

bool g_audioHooksInstalled = false;
bool g_stopSoundsVerified = false;

const std::vector<std::string> kAudioExts = {".wav", ".mp3", ".ogg", ".flac", ".aac", ".wma"};

float __cdecl hk_SND_GetVoiceBaseVolume(int voice) {
    if (se::audio::Mixer().GetMasterMute()) {
        return 0.0f;
    }
    const float v = kSND_GetVoiceBaseVolume(voice);
    const float scale = se::audio::Mixer().GetMasterVolumeScale();
    return (scale == 1.0f) ? v : (v * scale);
}

float __cdecl hk_SND_GetCinematicVolume() {
    if (se::audio::Mixer().GetMasterMute()) {
        return 0.0f;
    }
    const float v = kSND_GetCinematicVolume();
    const float scale = se::audio::Mixer().GetCinematicVolumeScale() *
                        se::audio::Mixer().GetMasterVolumeScale();
    return (scale == 1.0f) ? v : (v * scale);
}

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

bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

const char* ReadStringArgSafe(scriptInstance_t inst, unsigned int idx) {
    if (se::vm::GetNumParam(inst) <= idx) return nullptr;
    const int t = se::vm::GetType(idx, inst);
    if (t != se::vm::kVarString && t != se::vm::kVarIString) return nullptr;
    return se::vm::GetString(idx, inst);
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

// =========================================================================
// Retail Mixer Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetMasterMute() {
    int muted = 0;
    if (!TryReadIntArg(Inst, 0, muted)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::audio::Mixer().SetMasterMute(muted != 0);
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetMasterMute() {
    se::vm::AddInt(se::audio::Mixer().GetMasterMute() ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetMasterVolumeScale() {
    float scale = 1.0f;
    if (!TryReadFiniteNumArg(Inst, 0, scale)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::audio::Mixer().SetMasterVolumeScale(scale);
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetMasterVolumeScale() {
    se::vm::AddFloat(se::audio::Mixer().GetMasterVolumeScale(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetCinematicVolumeScale() {
    float scale = 1.0f;
    if (!TryReadFiniteNumArg(Inst, 0, scale)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::audio::Mixer().SetCinematicVolumeScale(scale);
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetCinematicVolumeScale() {
    se::vm::AddFloat(se::audio::Mixer().GetCinematicVolumeScale(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_StopAllSounds() {
    if (g_stopSoundsVerified) {
        kSND_StopSounds(2); // 2 = SND_STOP_ALL
    }
    se::audio::Engine().StopAll();
    se::vm::AddInt(g_stopSoundsVerified ? 1 : 0, Inst);
}

// =========================================================================
// External 2D & 3D Audio Stream Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioPlayFile() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(Inst) < 1) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* relPath = ReadStringArgSafe(Inst, 0);
    if (!relPath || !*relPath) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float vol = 1.0f;
    float pitch = 1.0f;
    if (!ReadOptionalFiniteNumArg(Inst, 1, 1.0f, vol) ||
        !ReadOptionalFiniteNumArg(Inst, 3, 1.0f, pitch)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, kAudioExts, absPath, &reason)) {
        se::log::Warn("audio", "SE_AudioPlayFile rejected '%s': %s", relPath, reason.c_str());
        se::vm::AddInt(0, Inst);
        return;
    }
    const bool loop = ReadIntArg(Inst, 2, 0) != 0;
    const std::uint32_t h = se::audio::Engine().PlayFile2D(absPath, vol, loop, pitch);
    se::vm::AddInt(static_cast<int>(h), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioPlay3D() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* relPath = ReadStringArgSafe(Inst, 0);
    if (!relPath || !*relPath || se::vm::GetType(1, Inst) != se::vm::kVarVector) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float pos[3]{};
    se::vm::GetVector(1, pos, Inst);
    float vol = 1.0f;
    float minDist = 64.0f;
    float maxDist = 1200.0f;
    float pitch = 1.0f;
    if (!IsFiniteVec3(pos) ||
        !ReadOptionalFiniteNumArg(Inst, 2, 1.0f, vol) ||
        !ReadOptionalFiniteNumArg(Inst, 3, 64.0f, minDist) ||
        !ReadOptionalFiniteNumArg(Inst, 4, 1200.0f, maxDist) ||
        !ReadOptionalFiniteNumArg(Inst, 6, 1.0f, pitch)) {
        se::vm::AddInt(0, Inst);
        return;
    }

    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, kAudioExts, absPath, &reason)) {
        se::log::Warn("audio", "SE_AudioPlay3D rejected '%s': %s", relPath, reason.c_str());
        se::vm::AddInt(0, Inst);
        return;
    }
    const bool loop = ReadIntArg(Inst, 5, 0) != 0;
    const std::uint32_t h = se::audio::Engine().PlayFile3D(absPath, pos, vol, minDist, maxDist, loop, pitch);
    if (h != 0u) {
        se::audio_v3::SetVoicePosition(h, pos);
        se::audio_v3::SetVoiceBasePitch(h, pitch);
    }
    se::vm::AddInt(static_cast<int>(h), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioUpdate3D() {
    if (se::vm::GetNumParam(Inst) < 2 || se::vm::GetType(1, Inst) != se::vm::kVarVector) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int rawH = ReadIntArg(Inst, 0, 0);
    if (rawH <= 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float pos[3]{};
    se::vm::GetVector(1, pos, Inst);
    float minDist = -1.0f;
    float maxDist = -1.0f;
    if (!IsFiniteVec3(pos) ||
        !ReadOptionalFiniteNumArg(Inst, 2, -1.0f, minDist) ||
        !ReadOptionalFiniteNumArg(Inst, 3, -1.0f, maxDist)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const auto h = static_cast<std::uint32_t>(rawH);
    const bool ok = se::audio::Engine().Update3D(h, pos, minDist, maxDist);
    if (ok) {
        se::audio_v3::SetVoicePosition(h, pos);
    }
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioStop() {
    const int rawH = ReadIntArg(Inst, 0, 0);
    if (rawH <= 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const auto h = static_cast<std::uint32_t>(rawH);
    se::audio_v3::ClearVoice(h);
    se::vm::AddInt(se::audio::Engine().Stop(h) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioStopAll() {
    se::audio_v3::ResetAll();
    se::audio::Engine().StopAll();
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioPause() {
    const int rawH = ReadIntArg(Inst, 0, 0);
    if (rawH <= 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::audio::Engine().Pause(static_cast<std::uint32_t>(rawH)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioResume() {
    const int rawH = ReadIntArg(Inst, 0, 0);
    if (rawH <= 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::audio::Engine().Resume(static_cast<std::uint32_t>(rawH)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioSetVolume() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int rawH = ReadIntArg(Inst, 0, 0);
    float vol = 1.0f;
    if (rawH <= 0 || !TryReadFiniteNumArg(Inst, 1, vol)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::audio::Engine().SetVolume(static_cast<std::uint32_t>(rawH), vol) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioSetPitch() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int rawH = ReadIntArg(Inst, 0, 0);
    float pitch = 1.0f;
    if (rawH <= 0 || !TryReadFiniteNumArg(Inst, 1, pitch)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const auto h = static_cast<std::uint32_t>(rawH);
    se::audio_v3::SetVoiceBasePitch(h, pitch);
    se::vm::AddInt(se::audio::Engine().SetPitch(h, pitch) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioSeekMs() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int rawH = ReadIntArg(Inst, 0, 0);
    int ms = 0;
    if (rawH <= 0 || !TryReadIntArg(Inst, 1, ms)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::audio::Engine().SeekMs(
        static_cast<std::uint32_t>(rawH), static_cast<std::uint32_t>(ms < 0 ? 0 : ms)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioGetPositionMs() {
    const int rawH = ReadIntArg(Inst, 0, 0);
    if (rawH <= 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(static_cast<int>(se::audio::Engine().GetPositionMs(static_cast<std::uint32_t>(rawH))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioIsPlaying() {
    const int rawH = ReadIntArg(Inst, 0, 0);
    if (rawH <= 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::audio::Engine().IsPlaying(static_cast<std::uint32_t>(rawH)) ? 1 : 0, Inst);
}

// =========================================================================
// Wave 11 DSP Engine v2 & Synchronized Interactive Music Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioSetFilter() {
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int handleOrMaster = ReadIntArg(Inst, 0, 0);
    const char* typeStr = ReadStringArgSafe(Inst, 1);
    float cutoffHz = 1000.0f;
    float q = 0.70710678f;
    if (!typeStr || !TryReadFiniteNumArg(Inst, 2, cutoffHz) ||
        !ReadOptionalFiniteNumArg(Inst, 3, 0.70710678f, q)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const bool ok = se::audio::Engine().SetFilter(handleOrMaster, typeStr, cutoffHz, q);
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioClearFilter() {
    const int handleOrMaster = ReadIntArg(Inst, 0, 0);
    se::vm::AddInt(se::audio::Engine().ClearFilter(handleOrMaster) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioSetReverb() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float wetMix = 0.0f;
    float roomSize = 0.5f;
    float damping = 0.4f;
    if (!TryReadFiniteNumArg(Inst, 0, wetMix) ||
        !TryReadFiniteNumArg(Inst, 1, roomSize) ||
        !ReadOptionalFiniteNumArg(Inst, 2, 0.4f, damping)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::audio::Engine().SetReverb(wetMix, roomSize, damping) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioClearReverb() {
    se::audio::Engine().ClearReverb();
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioAddReverbZone() {
    if (se::vm::GetNumParam(Inst) < 5 ||
        se::vm::GetType(1, Inst) != se::vm::kVarVector ||
        se::vm::GetType(2, Inst) != se::vm::kVarVector) {
        se::vm::AddInt(0, Inst);
        return;
    }
    std::string zoneId;
    const int idType = se::vm::GetType(0, Inst);
    if (idType == se::vm::kVarString || idType == se::vm::kVarIString) {
        const char* s = se::vm::GetString(0, Inst);
        if (s) zoneId = s;
    } else if (idType == se::vm::kVarInteger || idType == se::vm::kVarFloat) {
        zoneId = std::to_string(ReadIntArg(Inst, 0, 0));
    }
    if (zoneId.empty()) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float mins[3]{};
    float maxs[3]{};
    se::vm::GetVector(1, mins, Inst);
    se::vm::GetVector(2, maxs, Inst);
    float wet = 0.35f;
    float roomSize = 0.6f;
    float damping = 0.4f;
    if (!IsFiniteVec3(mins) || !IsFiniteVec3(maxs) ||
        !TryReadFiniteNumArg(Inst, 3, wet) ||
        !TryReadFiniteNumArg(Inst, 4, roomSize) ||
        !ReadOptionalFiniteNumArg(Inst, 5, 0.4f, damping)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::audio::Engine().AddReverbZone(zoneId, mins, maxs, wet, roomSize, damping) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioClearReverbZones() {
    se::audio::Engine().ClearReverbZones();
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioFadeVolume() {
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int handle = ReadIntArg(Inst, 0, 0);
    float targetVol = 0.0f;
    int durMs = 0;
    if (!TryReadFiniteNumArg(Inst, 1, targetVol) || !TryReadIntArg(Inst, 2, durMs)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const bool stopAtEnd = ReadIntArg(Inst, 3, 0) != 0;
    const auto safeDur = static_cast<std::uint32_t>(durMs < 0 ? 0 : durMs);
    se::vm::AddInt(se::audio::Engine().FadeVolume(handle, targetVol, safeDur, stopAtEnd) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioFadePitch() {
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int handle = ReadIntArg(Inst, 0, 0);
    float targetPitch = 1.0f;
    int durMs = 0;
    if (!TryReadFiniteNumArg(Inst, 1, targetPitch) || !TryReadIntArg(Inst, 2, durMs)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const auto safeDur = static_cast<std::uint32_t>(durMs < 0 ? 0 : durMs);
    se::vm::AddInt(se::audio::Engine().FadePitch(handle, targetPitch, safeDur) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioMusicCreateGroup() {
    SE_EnsureSandboxRootConfigured();
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 1u) {
        se::vm::AddInt(0, Inst);
        return;
    }

    const int firstType = se::vm::GetType(0, Inst);
    if (firstType == se::vm::kVarString || firstType == se::vm::kVarIString) {
        std::vector<std::filesystem::path> paths;
        const unsigned int maxStems = (argc > static_cast<unsigned int>(se::audio::kMaxStemsPerGroup))
            ? static_cast<unsigned int>(se::audio::kMaxStemsPerGroup) : argc;
        for (unsigned int i = 0; i < maxStems; ++i) {
            const int ti = se::vm::GetType(i, Inst);
            if (ti != se::vm::kVarString && ti != se::vm::kVarIString) break;
            const char* relPath = se::vm::GetString(i, Inst);
            if (!relPath || !*relPath) {
                se::vm::AddInt(0, Inst);
                return;
            }
            std::filesystem::path absPath;
            std::string reason;
            if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, kAudioExts, absPath, &reason)) {
                se::log::Warn("audio", "SE_AudioMusicCreateGroup rejected '%s': %s", relPath, reason.c_str());
                se::vm::AddInt(0, Inst);
                return;
            }
            paths.push_back(std::move(absPath));
        }
        const std::uint32_t gid = se::audio::Engine().CreateMusicGroupFromFiles(paths, 1.0f, true);
        se::vm::AddInt(static_cast<int>(gid), Inst);
        return;
    }

    if (firstType == se::vm::kVarInteger) {
        std::vector<std::uint32_t> handles;
        const unsigned int maxStems = (argc > static_cast<unsigned int>(se::audio::kMaxStemsPerGroup))
            ? static_cast<unsigned int>(se::audio::kMaxStemsPerGroup) : argc;
        for (unsigned int i = 0; i < maxStems; ++i) {
            if (se::vm::GetType(i, Inst) != se::vm::kVarInteger) break;
            const int h = se::vm::GetInt(i, Inst);
            if (h <= 0) {
                se::vm::AddInt(0, Inst);
                return;
            }
            handles.push_back(static_cast<std::uint32_t>(h));
        }
        const std::uint32_t gid = se::audio::Engine().CreateMusicGroup(handles, true);
        se::vm::AddInt(static_cast<int>(gid), Inst);
        return;
    }

    se::vm::AddInt(0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioMusicSetStemVolume() {
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int rawGid = ReadIntArg(Inst, 0, 0);
    const int stemIdx = ReadIntArg(Inst, 1, -1);
    float vol = 1.0f;
    if (rawGid <= 0 || stemIdx < 0 || !TryReadFiniteNumArg(Inst, 2, vol)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int fadeMs = ReadIntArg(Inst, 3, 0);
    const auto safeFade = static_cast<std::uint32_t>(fadeMs < 0 ? 0 : fadeMs);
    se::vm::AddInt(se::audio::Engine().SetMusicStemVolume(
        static_cast<std::uint32_t>(rawGid), static_cast<std::size_t>(stemIdx), vol, safeFade) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioMusicCrossfade() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int rawGid = ReadIntArg(Inst, 0, 0);
    const int activeStemIdx = ReadIntArg(Inst, 1, -1);
    if (rawGid <= 0 || activeStemIdx < 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int fadeMs = ReadIntArg(Inst, 2, 500);
    const auto safeFade = static_cast<std::uint32_t>(fadeMs < 0 ? 0 : fadeMs);
    se::vm::AddInt(se::audio::Engine().CrossfadeMusicGroup(
        static_cast<std::uint32_t>(rawGid), static_cast<std::size_t>(activeStemIdx), safeFade) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioMusicStop() {
    const int rawGid = ReadIntArg(Inst, 0, 0);
    if (rawGid <= 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::audio::Engine().StopMusicGroup(static_cast<std::uint32_t>(rawGid)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioGetPeakLevel() {
    const int handleOrMaster = ReadIntArg(Inst, 0, 0);
    se::vm::AddFloat(se::audio::Engine().GetPeakLevel(handleOrMaster), Inst);
}

} // namespace

void SE_InstallAudioHooks() {
    if (g_audioHooksInstalled) return;
    g_audioHooksInstalled = true;

    auto& guard = se::GlobalPatchGuard();

    static constexpr std::uint8_t kExpDry[8] = {0xE8, 0x71, 0x57, 0x00, 0x00, 0xD8, 0x8E, 0xC8};
    static constexpr std::uint8_t kExpWet[8] = {0xE8, 0x8D, 0x25, 0xFA, 0xFF, 0xD8, 0x8E, 0xCC};
    static constexpr std::uint8_t kExpCin1[8] = {0xE8, 0x48, 0x6B, 0x18, 0x00, 0x51, 0x8B, 0xD6};
    static constexpr std::uint8_t kExpCin2[8] = {0xE8, 0xEB, 0x02, 0x11, 0x00, 0x51, 0xBA, 0x7C};
    static constexpr std::uint8_t kExpStopSounds[16] = {
        0x51, 0xE8, 0xEA, 0xC1, 0xFA, 0xFF, 0x85, 0xC0,
        0x74, 0x5F, 0xE8, 0x51, 0xC1, 0x0E, 0x00, 0x85
    };

    const bool ok1 = guard.VerifyAndPatchCall("SND_GetVoiceBaseVolume_Dry", 0x004E2CBAu,
        kExpDry, sizeof(kExpDry), reinterpret_cast<const void*>(&hk_SND_GetVoiceBaseVolume));
    const bool ok2 = guard.VerifyAndPatchCall("SND_GetVoiceBaseVolume_Wet", 0x00545E9Eu,
        kExpWet, sizeof(kExpWet), reinterpret_cast<const void*>(&hk_SND_GetVoiceBaseVolume));
    const bool ok3 = guard.VerifyAndPatchCall("SND_GetCinematicVolume_1", 0x0046BF73u,
        kExpCin1, sizeof(kExpCin1), reinterpret_cast<const void*>(&hk_SND_GetCinematicVolume));
    const bool ok4 = guard.VerifyAndPatchCall("SND_GetCinematicVolume_2", 0x004E27D0u,
        kExpCin2, sizeof(kExpCin2), reinterpret_cast<const void*>(&hk_SND_GetCinematicVolume));
    g_stopSoundsVerified = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(0x004AF2A0u), kExpStopSounds, sizeof(kExpStopSounds));

    se::log::Info("audio", "audio hooks installed dry=%d wet=%d cin1=%d cin2=%d stop_verified=%d",
                  ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0, g_stopSoundsVerified ? 1 : 0);
}

void SE_RegisterAudioBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };

    regBoth("se_setmastermute",          (void*)&Builtin_SE_SetMasterMute<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_SetMasterMute<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getmastermute",          (void*)&Builtin_SE_GetMasterMute<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_GetMasterMute<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setmastervolumescale",   (void*)&Builtin_SE_SetMasterVolumeScale<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_SetMasterVolumeScale<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getmastervolumescale",   (void*)&Builtin_SE_GetMasterVolumeScale<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_GetMasterVolumeScale<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setcinematicvolumescale",(void*)&Builtin_SE_SetCinematicVolumeScale<SCRIPTINSTANCE_SERVER>,(void*)&Builtin_SE_SetCinematicVolumeScale<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getcinematicvolumescale",(void*)&Builtin_SE_GetCinematicVolumeScale<SCRIPTINSTANCE_SERVER>,(void*)&Builtin_SE_GetCinematicVolumeScale<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_stopallsounds",          (void*)&Builtin_SE_StopAllSounds<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_StopAllSounds<SCRIPTINSTANCE_CLIENT>);

    regBoth("se_audioplayfile",          (void*)&Builtin_SE_AudioPlayFile<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_AudioPlayFile<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audioplay3d",            (void*)&Builtin_SE_AudioPlay3D<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_SE_AudioPlay3D<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audioupdate3d",          (void*)&Builtin_SE_AudioUpdate3D<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_AudioUpdate3D<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiostop",              (void*)&Builtin_SE_AudioStop<SCRIPTINSTANCE_SERVER>,              (void*)&Builtin_SE_AudioStop<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiostopall",           (void*)&Builtin_SE_AudioStopAll<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_SE_AudioStopAll<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiopause",             (void*)&Builtin_SE_AudioPause<SCRIPTINSTANCE_SERVER>,             (void*)&Builtin_SE_AudioPause<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audioresume",            (void*)&Builtin_SE_AudioResume<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_SE_AudioResume<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiosetvolume",         (void*)&Builtin_SE_AudioSetVolume<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_AudioSetVolume<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiosetpitch",          (void*)&Builtin_SE_AudioSetPitch<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_AudioSetPitch<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audioseekms",            (void*)&Builtin_SE_AudioSeekMs<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_SE_AudioSeekMs<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiogetpositionms",     (void*)&Builtin_SE_AudioGetPositionMs<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_AudioGetPositionMs<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audioisplaying",         (void*)&Builtin_SE_AudioIsPlaying<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_AudioIsPlaying<SCRIPTINSTANCE_CLIENT>);

    regBoth("se_audiosetfilter",         (void*)&Builtin_SE_AudioSetFilter<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_AudioSetFilter<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audioclearfilter",       (void*)&Builtin_SE_AudioClearFilter<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_AudioClearFilter<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiosetreverb",         (void*)&Builtin_SE_AudioSetReverb<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_AudioSetReverb<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audioclearreverb",       (void*)&Builtin_SE_AudioClearReverb<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_AudioClearReverb<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audioaddreverbzone",     (void*)&Builtin_SE_AudioAddReverbZone<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_AudioAddReverbZone<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audioclearreverbzones",  (void*)&Builtin_SE_AudioClearReverbZones<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_AudioClearReverbZones<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiofadevolume",        (void*)&Builtin_SE_AudioFadeVolume<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_AudioFadeVolume<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiofadepitch",         (void*)&Builtin_SE_AudioFadePitch<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_AudioFadePitch<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiomusiccreategroup",  (void*)&Builtin_SE_AudioMusicCreateGroup<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_AudioMusicCreateGroup<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiomusicsetstemvolume",(void*)&Builtin_SE_AudioMusicSetStemVolume<SCRIPTINSTANCE_SERVER>,(void*)&Builtin_SE_AudioMusicSetStemVolume<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiomusiccrossfade",    (void*)&Builtin_SE_AudioMusicCrossfade<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_AudioMusicCrossfade<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiomusicstop",         (void*)&Builtin_SE_AudioMusicStop<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_AudioMusicStop<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_audiogetpeaklevel",      (void*)&Builtin_SE_AudioGetPeakLevel<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_AudioGetPeakLevel<SCRIPTINSTANCE_CLIENT>);

    se::script_reg::RegisterFeature("audio_mixer");
    se::script_reg::RegisterFeature("external_audio");
    se::script_reg::RegisterFeature("spatial_audio_3d");
    se::script_reg::RegisterFeature("audio_dsp");
    se::script_reg::RegisterFeature("audio_music_stems");
}

void SE_ShutdownAudio(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER) return;
    se::audio::Engine().StopAll();
    se::audio::Mixer().Reset();
}
