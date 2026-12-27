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

#include <cstdint>
#include <filesystem>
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

float ReadNumArg(scriptInstance_t inst, unsigned int idx, float defVal) {
    if (se::vm::GetNumParam(inst) <= idx) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarFloat) return se::vm::GetFloat(idx, inst);
    if (t == se::vm::kVarInteger) return static_cast<float>(se::vm::GetInt(idx, inst));
    return defVal;
}

int ReadIntArg(scriptInstance_t inst, unsigned int idx, int defVal) {
    if (se::vm::GetNumParam(inst) <= idx) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return static_cast<int>(se::vm::GetFloat(idx, inst));
    return defVal;
}

// =========================================================================
// Retail Mixer Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetMasterMute() {
    if (se::vm::GetNumParam(Inst) < 1) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::audio::Mixer().SetMasterMute(ReadIntArg(Inst, 0, 0) != 0);
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetMasterMute() {
    se::vm::AddInt(se::audio::Mixer().GetMasterMute() ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetMasterVolumeScale() {
    if (se::vm::GetNumParam(Inst) < 1) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::audio::Mixer().SetMasterVolumeScale(ReadNumArg(Inst, 0, 1.0f));
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetMasterVolumeScale() {
    se::vm::AddFloat(se::audio::Mixer().GetMasterVolumeScale(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetCinematicVolumeScale() {
    if (se::vm::GetNumParam(Inst) < 1) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::audio::Mixer().SetCinematicVolumeScale(ReadNumArg(Inst, 0, 1.0f));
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
    const char* relPath = se::vm::GetString(0, Inst);
    if (!relPath || !*relPath) {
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
    const float vol = ReadNumArg(Inst, 1, 1.0f);
    const bool loop = ReadIntArg(Inst, 2, 0) != 0;
    const float pitch = ReadNumArg(Inst, 3, 1.0f);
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
    const char* relPath = se::vm::GetString(0, Inst);
    if (!relPath || !*relPath || se::vm::GetType(1, Inst) != se::vm::kVarVector) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float pos[3]{};
    se::vm::GetVector(1, pos, Inst);

    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, kAudioExts, absPath, &reason)) {
        se::log::Warn("audio", "SE_AudioPlay3D rejected '%s': %s", relPath, reason.c_str());
        se::vm::AddInt(0, Inst);
        return;
    }
    const float vol = ReadNumArg(Inst, 2, 1.0f);
    const float minDist = ReadNumArg(Inst, 3, 64.0f);
    const float maxDist = ReadNumArg(Inst, 4, 1200.0f);
    const bool loop = ReadIntArg(Inst, 5, 0) != 0;
    const float pitch = ReadNumArg(Inst, 6, 1.0f);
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
    const auto h = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
    float pos[3]{};
    se::vm::GetVector(1, pos, Inst);
    const float minDist = ReadNumArg(Inst, 2, -1.0f);
    const float maxDist = ReadNumArg(Inst, 3, -1.0f);
    const bool ok = se::audio::Engine().Update3D(h, pos, minDist, maxDist);
    if (ok) {
        se::audio_v3::SetVoicePosition(h, pos);
    }
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioStop() {
    const auto h = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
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
    const auto h = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
    se::vm::AddInt(se::audio::Engine().Pause(h) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioResume() {
    const auto h = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
    se::vm::AddInt(se::audio::Engine().Resume(h) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioSetVolume() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const auto h = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
    const float vol = ReadNumArg(Inst, 1, 1.0f);
    se::vm::AddInt(se::audio::Engine().SetVolume(h, vol) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioSetPitch() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const auto h = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
    const float pitch = ReadNumArg(Inst, 1, 1.0f);
    se::audio_v3::SetVoiceBasePitch(h, pitch);
    se::vm::AddInt(se::audio::Engine().SetPitch(h, pitch) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioSeekMs() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const auto h = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
    const int ms = ReadIntArg(Inst, 1, 0);
    se::vm::AddInt(se::audio::Engine().SeekMs(h, static_cast<std::uint32_t>(ms < 0 ? 0 : ms)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioGetPositionMs() {
    const auto h = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
    se::vm::AddInt(static_cast<int>(se::audio::Engine().GetPositionMs(h)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioIsPlaying() {
    const auto h = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
    se::vm::AddInt(se::audio::Engine().IsPlaying(h) ? 1 : 0, Inst);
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
    const char* typeStr = se::vm::GetString(1, Inst);
    const float cutoffHz = ReadNumArg(Inst, 2, 1000.0f);
    const float q = ReadNumArg(Inst, 3, 0.70710678f);
    const bool ok = (typeStr && se::audio::Engine().SetFilter(handleOrMaster, typeStr, cutoffHz, q));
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
    const float wetMix = ReadNumArg(Inst, 0, 0.0f);
    const float roomSize = ReadNumArg(Inst, 1, 0.5f);
    const float damping = ReadNumArg(Inst, 2, 0.4f);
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
    if (se::vm::GetType(0, Inst) == se::vm::kVarString) {
        const char* s = se::vm::GetString(0, Inst);
        if (s) zoneId = s;
    } else {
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
    const float wet = ReadNumArg(Inst, 3, 0.35f);
    const float roomSize = ReadNumArg(Inst, 4, 0.6f);
    const float damping = ReadNumArg(Inst, 5, 0.4f);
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
    const float targetVol = ReadNumArg(Inst, 1, 0.0f);
    const int durMs = ReadIntArg(Inst, 2, 0);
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
    const float targetPitch = ReadNumArg(Inst, 1, 1.0f);
    const int durMs = ReadIntArg(Inst, 2, 0);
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
    if (firstType == se::vm::kVarString) {
        std::vector<std::filesystem::path> paths;
        const unsigned int maxStems = (argc > static_cast<unsigned int>(se::audio::kMaxStemsPerGroup))
            ? static_cast<unsigned int>(se::audio::kMaxStemsPerGroup) : argc;
        for (unsigned int i = 0; i < maxStems; ++i) {
            if (se::vm::GetType(i, Inst) != se::vm::kVarString) break;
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
    const auto gid = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
    const int stemIdx = ReadIntArg(Inst, 1, -1);
    if (stemIdx < 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float vol = ReadNumArg(Inst, 2, 1.0f);
    const int fadeMs = ReadIntArg(Inst, 3, 0);
    const auto safeFade = static_cast<std::uint32_t>(fadeMs < 0 ? 0 : fadeMs);
    se::vm::AddInt(se::audio::Engine().SetMusicStemVolume(
        gid, static_cast<std::size_t>(stemIdx), vol, safeFade) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioMusicCrossfade() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const auto gid = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
    const int activeStemIdx = ReadIntArg(Inst, 1, -1);
    if (activeStemIdx < 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int fadeMs = ReadIntArg(Inst, 2, 500);
    const auto safeFade = static_cast<std::uint32_t>(fadeMs < 0 ? 0 : fadeMs);
    se::vm::AddInt(se::audio::Engine().CrossfadeMusicGroup(
        gid, static_cast<std::size_t>(activeStemIdx), safeFade) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AudioMusicStop() {
    const auto gid = static_cast<std::uint32_t>(ReadIntArg(Inst, 0, 0));
    se::vm::AddInt(se::audio::Engine().StopMusicGroup(gid) ? 1 : 0, Inst);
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
