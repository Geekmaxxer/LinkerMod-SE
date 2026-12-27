#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lmse_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LmseNetApi {
    uint32_t structSize;

    int (LMSE_CALL* SendToClientLarge)(int32_t clientNum, const char* channel, const char* payload);
    int (LMSE_CALL* BroadcastToClientsLarge)(const char* channel, const char* payload);
    int (LMSE_CALL* SendToServerLarge)(const char* channel, const char* payload);

    int32_t     (LMSE_CALL* GetClientCount)(void);
    int32_t     (LMSE_CALL* GetMaxClients)(void);
    int32_t     (LMSE_CALL* GetClientPing)(int32_t clientNum);
    const char* (LMSE_CALL* GetClientName)(int32_t clientNum);
    int         (LMSE_CALL* IsHost)(int32_t clientNum);
} LmseNetApi;

#ifdef __cplusplus
}
#endif
