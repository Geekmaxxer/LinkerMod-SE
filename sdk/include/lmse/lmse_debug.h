#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lmse_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LmseDebugThreadInfo {
    uint32_t structSize;
    int32_t  scriptInstance; /* 0 = server GSC, 1 = client CSC */
    uint32_t threadId;
    int32_t  isActive;
    uint32_t stackDepth;
    uint32_t codePosOffset;
    uint32_t line;
    uint32_t column;
    char     file[260];
} LmseDebugThreadInfo;

typedef struct LmseDebugVarInfo {
    uint32_t structSize;
    int32_t  varType;        /* LmseVarType or engine VM type */
    int32_t  intValue;
    float    floatValue;
    float    vecValue[3];
    uint32_t arraySize;
    int32_t  entNum;
    char     name[128];
    char     stringValue[256];
} LmseDebugVarInfo;

typedef struct LmseBreakpointInfo {
    uint32_t structSize;
    uint32_t id;
    int32_t  scriptInstance; /* 0 = server, 1 = client */
    uint32_t line;
    uint32_t hitCount;
    int32_t  enabled;
    char     file[260];
} LmseBreakpointInfo;

typedef struct LmseDebugPoolInfo {
    uint32_t structSize;
    int32_t  type;
    uint32_t used;
    uint32_t cap;
    uint32_t stockCap;
    char     name[48];
} LmseDebugPoolInfo;

typedef struct LmseDebugTelemetrySnapshot {
    uint32_t          structSize;
    uint32_t          poolCount;
    LmseDebugPoolInfo pools[43];
    uint32_t          entryPoolUsed;
    uint32_t          entryPoolCap;
    uint32_t          entryPoolPeak;
    uint32_t          activeEntities;
    uint32_t          peakEntities;
    uint32_t          maxEntities;
    uint32_t          slServer;
    uint32_t          slServerCap;
    uint32_t          slClient;
    uint32_t          slClientCap;
    uint32_t          configStrings;
    uint32_t          configStringsCap;
    float             pmemUsedMiB;
    float             pmemCapMiB;
    float             compilerArenaMiB;
    uint32_t          vmSrvVars;
    uint32_t          vmSrvThreads;
    uint32_t          vmCliVars;
    float             fps;
    int32_t           connState;
    int32_t           isPaused;
    float             playerOrigin[3];
    float             playerAngles[3];
    char              mapName[64];
    char              activeMod[128];
} LmseDebugTelemetrySnapshot;

typedef void (LMSE_CALL* LmseBreakpointHitCb)(int32_t scriptInstance, uint32_t breakpointId,
                                              const char* file, uint32_t line, uint32_t column,
                                              void* userData);
typedef void (LMSE_CALL* LmseConsoleOutputCb)(int32_t channel, const char* message, void* userData);
typedef void (LMSE_CALL* LmseScriptReloadCb)(int32_t scriptInstance, const char* scriptPath,
                                             uint32_t reboundFuncCount, int32_t succeeded,
                                             const char* errorMessage, void* userData);

typedef struct LmseDebugApi {
    uint32_t structSize;

    int      (LMSE_CALL* ReloadScript)(const char* scriptPath, char* outErrorBuf, uint32_t outErrorCap);
    uint32_t (LMSE_CALL* ListThreads)(int32_t scriptInstance, LmseDebugThreadInfo* outThreads, uint32_t maxThreads);
    uint32_t (LMSE_CALL* GetStackTrace)(int32_t scriptInstance, LmseDebugThreadInfo* outFrames, uint32_t maxFrames);
    uint32_t (LMSE_CALL* InspectLocalVars)(int32_t scriptInstance, uint32_t frameIndex, LmseDebugVarInfo* outVars, uint32_t maxVars);
    uint32_t (LMSE_CALL* InspectEntityFields)(int32_t entNum, LmseDebugVarInfo* outFields, uint32_t maxFields);

    uint32_t (LMSE_CALL* SetBreakpoint)(int32_t scriptInstance, const char* file, uint32_t line);
    int      (LMSE_CALL* ClearBreakpoint)(uint32_t breakpointId);
    void     (LMSE_CALL* ClearAllBreakpoints)(void);
    uint32_t (LMSE_CALL* ListBreakpoints)(LmseBreakpointInfo* outList, uint32_t maxCount);

    int      (LMSE_CALL* Continue)(void);
    int      (LMSE_CALL* StepOver)(void);
    int      (LMSE_CALL* StepInto)(void);
    int      (LMSE_CALL* StepOut)(void);
    int      (LMSE_CALL* IsPaused)(void);

    uint32_t (LMSE_CALL* RegisterBreakpointHitCallback)(LmseBreakpointHitCb cb, void* userData);
    uint32_t (LMSE_CALL* RegisterConsoleOutputCallback)(LmseConsoleOutputCb cb, void* userData);
    uint32_t (LMSE_CALL* RegisterScriptReloadCallback)(LmseScriptReloadCb cb, void* userData);
    int      (LMSE_CALL* UnregisterCallback)(uint32_t handle);

    int      (LMSE_CALL* GetTelemetrySnapshot)(LmseDebugTelemetrySnapshot* outSnapshot);
} LmseDebugApi;

#ifdef __cplusplus
}
#endif
