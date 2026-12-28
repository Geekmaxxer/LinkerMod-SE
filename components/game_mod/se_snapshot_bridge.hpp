#pragma once

#include "cscr_main.h"
#include "../../sdk/include/lmse/lmse_snapshot.h"

void SE_InstallSnapshotHooks();
void SE_UninstallSnapshotHooks();
void SE_RegisterSnapshotBuiltins();
void SE_ShutdownSnapshot(scriptInstance_t inst);
const LmseSnapshotApi* SE_GetSnapshotApi();
