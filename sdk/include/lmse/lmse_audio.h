#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lmse_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LmseAudioApi {
    uint32_t structSize;

    void (LMSE_CALL* SetMasterMute)(int muted);
    void (LMSE_CALL* SetMasterVolumeScale)(float scale);
    void (LMSE_CALL* SetCinematicVolumeScale)(float scale);
    void (LMSE_CALL* StopAllRetailSounds)(void);

    int  (LMSE_CALL* PlayFile2D)(const char* relPath, float volume, int loop);
    int  (LMSE_CALL* PlayFile3D)(const char* relPath, const float pos[3], float volume, float minDist, float maxDist, int loop);
    int  (LMSE_CALL* Update3D)(int handle, const float pos[3]);
    int  (LMSE_CALL* SetVolume)(int handle, float volume);
    int  (LMSE_CALL* SetPitch)(int handle, float pitch);
    int  (LMSE_CALL* Stop)(int handle);
    int  (LMSE_CALL* Pause)(int handle);
    int  (LMSE_CALL* Resume)(int handle);
    int  (LMSE_CALL* IsPlaying)(int handle);

    /* v2 DSP & interactive music helpers (tail-appended; check structSize) */
    int   (LMSE_CALL* SetFilter)(int handleOrMaster, const char* type, float cutoffHz, float q);
    int   (LMSE_CALL* ClearFilter)(int handleOrMaster);
    int   (LMSE_CALL* SetReverb)(float wetMix, float roomSize, float damping);
    void  (LMSE_CALL* ClearReverb)(void);
    int   (LMSE_CALL* FadeVolume)(int handle, float targetVol, uint32_t durationMs, int stopAtEnd);
    int   (LMSE_CALL* FadePitch)(int handle, float targetPitch, uint32_t durationMs);
    float (LMSE_CALL* GetPeakLevel)(int handleOrMaster);
} LmseAudioApi;

#ifdef __cplusplus
}
#endif
