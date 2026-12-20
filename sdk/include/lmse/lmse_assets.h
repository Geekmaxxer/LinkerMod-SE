#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lmse_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LmsePoolStats {
    uint32_t    structSize;
    int32_t     type;
    const char* name;
    uint32_t    used;
    uint32_t    cap;
    uint32_t    stockCap;
} LmsePoolStats;

typedef struct LmseAssetApi {
    uint32_t structSize;

    void*    (LMSE_CALL* FindAssetHeader)(int32_t assetType, const char* name);
    int      (LMSE_CALL* GetPoolStats)(int32_t assetType, LmsePoolStats* outStats);
    uint32_t (LMSE_CALL* GetExpandedPoolCount)(void);
} LmseAssetApi;

#ifdef __cplusplus
}
#endif
