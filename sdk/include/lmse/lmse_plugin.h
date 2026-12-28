#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LMSE_API_VERSION_MIN 1u
#define LMSE_API_VERSION     3u
#define LMSE_VERSION_MAJOR   2u
#define LMSE_VERSION_MINOR   1u
#define LMSE_VERSION_PATCH   1u
#define LMSE_VERSION_PACKED  ((LMSE_VERSION_MAJOR << 16) | (LMSE_VERSION_MINOR << 8) | (LMSE_VERSION_PATCH))

#if defined(_WIN32)
#define LMSE_EXPORT __declspec(dllexport)
#define LMSE_CALL   __cdecl
#else
#define LMSE_EXPORT __attribute__((visibility("default")))
#define LMSE_CALL
#endif

#define LMSE_PLUGIN_FLAG_NONE        0u
#define LMSE_PLUGIN_FLAG_OPTIONAL    (1u << 0)

struct LmseHostApi;

typedef struct LmsePluginInfo {
    uint32_t    structSize;   /* Must be set to sizeof(LmsePluginInfo) */
    uint32_t    apiVersion;   /* 1 (v1 compat shim) or LMSE_API_VERSION (2) */
    const char* name;         /* Unique ASCII identifier (required) */
    const char* author;       /* Optional author string */
    const char* version;      /* Optional semver string, e.g. "2.0.0" */
    const char* description;  /* Optional short description */
    uint32_t    flags;        /* Bitmask of LMSE_PLUGIN_FLAG_* */
} LmsePluginInfo;

typedef int  (LMSE_CALL* LmsePluginQueryFn)(LmsePluginInfo* outInfo);
typedef int  (LMSE_CALL* LmsePluginLoadFn)(const struct LmseHostApi* api);
typedef void (LMSE_CALL* LmsePluginUnloadFn)(void);

/* Plugins export these symbols using LMSE_EXPORT and LMSE_CALL:
 *   LMSE_EXPORT int  LMSE_CALL LMSE_PluginQuery(LmsePluginInfo* outInfo);
 *   LMSE_EXPORT int  LMSE_CALL LMSE_PluginLoad(const struct LmseHostApi* api);
 *   LMSE_EXPORT void LMSE_CALL LMSE_PluginUnload(void);  // optional
 */

#ifdef __cplusplus
}
#endif
