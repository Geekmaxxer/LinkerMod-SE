#pragma once

#include <stddef.h>
#include <stdint.h>
#include "lmse_plugin.h"
#include "lmse_render.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Shared Dear ImGui draw callback invoked inside LinkerMod-SE's single D3D9 ImGui frame
 * strictly AFTER mode=0 clean screenshots and HLSL post-process shaders. */
typedef void (LMSE_CALL* LmseUiDrawCb)(void* imguiContext, const LmseRenderDrawInfo* info, void* userData);

typedef struct LmseUiApi {
    uint32_t structSize;

    void*    (LMSE_CALL* GetImGuiContext)(void);
    uint32_t (LMSE_CALL* RegisterUiDrawCallback)(LmseUiDrawCb cb, void* userData);
    int      (LMSE_CALL* UnregisterUiDrawCallback)(uint32_t handle);
    int      (LMSE_CALL* IsCapturingMouse)(void);
    int      (LMSE_CALL* IsCapturingKeyboard)(void);
    int      (LMSE_CALL* RequestCursor)(int enabled);
} LmseUiApi;

#ifdef __cplusplus
}
#endif
