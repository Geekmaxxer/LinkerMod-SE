#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lmse_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum LmseScriptInstance {
    LMSE_SCRIPT_SERVER = 0,
    LMSE_SCRIPT_CLIENT = 1
} LmseScriptInstance;

typedef enum LmseVarType {
    LMSE_VAR_UNDEFINED = 0,
    LMSE_VAR_POINTER   = 1,
    LMSE_VAR_STRING    = 2,
    LMSE_VAR_ISTRING   = 3,
    LMSE_VAR_VECTOR    = 4,
    LMSE_VAR_FLOAT     = 5,
    LMSE_VAR_INTEGER   = 6
} LmseVarType;

typedef struct LmseEntRef {
    uint16_t entnum;
    uint16_t classnum;
} LmseEntRef;

typedef void (LMSE_CALL* LmseScriptFunc)(void);
typedef void (LMSE_CALL* LmseScriptMethod)(LmseEntRef entref);

typedef struct LmseScriptApi {
    uint32_t structSize;

    int  (LMSE_CALL* RegisterServerFunction)(const char* name, LmseScriptFunc fn);
    int  (LMSE_CALL* RegisterClientFunction)(const char* name, LmseScriptFunc fn);
    int  (LMSE_CALL* RegisterServerMethod)(const char* name, LmseScriptMethod fn);
    int  (LMSE_CALL* RegisterClientMethod)(const char* name, LmseScriptMethod fn);

    uint32_t    (LMSE_CALL* GetNumParam)(int inst);
    int         (LMSE_CALL* GetParamType)(uint32_t index, int inst);
    int32_t     (LMSE_CALL* GetInt)(uint32_t index, int inst);
    float       (LMSE_CALL* GetFloat)(uint32_t index, int inst);
    const char* (LMSE_CALL* GetString)(uint32_t index, int inst);
    void        (LMSE_CALL* GetVector)(uint32_t index, float outVec[3], int inst);

    void (LMSE_CALL* AddInt)(int32_t value, int inst);
    void (LMSE_CALL* AddFloat)(float value, int inst);
    void (LMSE_CALL* AddBool)(int value, int inst);
    void (LMSE_CALL* AddString)(const char* value, int inst);
    void (LMSE_CALL* AddVector)(const float vec[3], int inst);
    void (LMSE_CALL* AddUndefined)(int inst);
    void (LMSE_CALL* MakeArray)(int inst);
    void (LMSE_CALL* AddArray)(int inst);

    int  (LMSE_CALL* HasFeature)(const char* name);
    void (LMSE_CALL* RegisterFeature)(const char* name);
} LmseScriptApi;

#ifdef __cplusplus
}
#endif
