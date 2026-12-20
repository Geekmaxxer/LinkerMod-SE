#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lmse_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (LMSE_CALL* LmseCommandCb)(const char* args, void* userData);

typedef struct LmseDvarApi {
    uint32_t structSize;

    int         (LMSE_CALL* Exists)(const char* name);
    int         (LMSE_CALL* GetBool)(const char* name, int fallback);
    int32_t     (LMSE_CALL* GetInt)(const char* name, int32_t fallback);
    float       (LMSE_CALL* GetFloat)(const char* name, float fallback);
    const char* (LMSE_CALL* GetString)(const char* name, const char* fallback);
    int         (LMSE_CALL* SetString)(const char* name, const char* value);

    int (LMSE_CALL* RegisterBool)(const char* name, int defaultVal, int archive);
    int (LMSE_CALL* RegisterInt)(const char* name, int32_t defaultVal, int32_t minVal, int32_t maxVal, int archive);
    int (LMSE_CALL* RegisterFloat)(const char* name, float defaultVal, float minVal, float maxVal, int archive);
    int (LMSE_CALL* RegisterString)(const char* name, const char* defaultVal, int archive);
    int (LMSE_CALL* Reset)(const char* name);

    int (LMSE_CALL* RegisterCommand)(const char* name, LmseCommandCb cb, void* userData);
} LmseDvarApi;

#ifdef __cplusplus
}
#endif
