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
#include "lmse_debug.h"
#include "lmse_ui.h"
#include "lmse_net.h"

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
    uint32_t    apiVersion;         /* 1 for v1 compat shim, LMSE_API_VERSION (2) for v2 plugins */
    uint32_t    lmseVersionPacked;  /* LMSE_VERSION_PACKED */
    const char* lmseVersionString;  /* e.g. "2.0.0" */
    const char* gameRoot;           /* Active Black Ops root directory */
    const char* activeModDir;       /* Active mod directory, or "" if base game */

    void (LMSE_CALL* Log)(int level, const char* subsystem, const char* message);

    /* v1 sub-APIs (binary-compatible offsets preserved) */
    const LmseScriptApi* script;
    const LmseEventApi*  events;
    const LmseRenderApi* render;
    const LmseAudioApi*  audio;
    const LmseAssetApi*  assets;
    const LmseDvarApi*   dvar;
    const LmseMemoryApi* memory;

    /* v2 sub-APIs (tail-appended; check structSize >= sizeof(LmseHostApi)) */
    const LmseDebugApi*  debug;
    const LmseUiApi*     ui;
    const LmseNetApi*    net;
} LmseHostApi;

#ifdef __cplusplus
}
#endif
