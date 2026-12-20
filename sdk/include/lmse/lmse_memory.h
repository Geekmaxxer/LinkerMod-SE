#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lmse_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LmseMemoryApi {
    uint32_t structSize;

    int       (LMSE_CALL* VerifyBytes)(uintptr_t address, const uint8_t* expected, size_t len);
    int       (LMSE_CALL* PatchBytes)(const char* tag, uintptr_t address, const uint8_t* expected, const uint8_t* replacement, size_t len);
    int       (LMSE_CALL* InstallDetour)(const char* tag, uintptr_t address, const uint8_t* expected, size_t expectedLen, void* detourFn, void** outOrig);
    uintptr_t (LMSE_CALL* GetRetailBaseAddress)(void);
    int       (LMSE_CALL* IsVerifiedRetailExe)(void);
} LmseMemoryApi;

#ifdef __cplusplus
}
#endif
