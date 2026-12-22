#pragma once

#include "cscr_main.h"

struct GfxCmdBufContext;
struct XSurface;

void SE_InstallRenderHooks();
void SE_RegisterRenderBuiltins();
void SE_ShutdownRender(scriptInstance_t inst);

bool SE_HasActiveOutlineDraws();
void SE_OnPostDrawXModelSurf(GfxCmdBufContext context, const XSurface* xsurf, bool isSkinned, bool uncached);
void SE_ClearTagAtomCache();
