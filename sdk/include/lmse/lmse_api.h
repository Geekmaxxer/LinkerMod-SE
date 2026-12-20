#pragma once

#include <stddef.h>
#include <stdint.h>

#include "lmse_plugin.h"
#include "lmse_script.h"
#include "lmse_events.h"
#include "lmse_render.h"
#include "lmse_audio.h"
#include "lmse_assets.h"
#include "lmse_dvar.h"
#include "lmse_memory.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum LmseLogLevel {
    LMSE_LOG_DEBUG = 0,
    LMSE_LOG_INFO  = 1,
    LMSE_LOG_WARN  = 2,
    LMSE_LOG_ERROR = 3
} LmseLogLevel;

typedef struct LmseHostApi {
    uint32_t    structSize;         /* sizeof(LmseHostApi) */
    uint32_t    apiVersion;         /* LMSE_API_VERSION (1) */
    uint32_t    lmseVersionPacked;  /* LMSE_VERSION_PACKED */
    const char* lmseVersionString;  /* e.g. "1.0.0" */
    const char* gameRoot;           /* Active Black Ops root directory */
    const char* activeModDir;       /* Active mod directory, or "" if base game */

    void (LMSE_CALL* Log)(int level, const char* subsystem, const char* message);

    const LmseScriptApi* script;
    const LmseEventApi*  events;
    const LmseRenderApi* render;
    const LmseAudioApi*  audio;
    const LmseAssetApi*  assets;
    const LmseDvarApi*   dvar;
    const LmseMemoryApi* memory;
} LmseHostApi;

#ifdef __cplusplus
}
#endif
