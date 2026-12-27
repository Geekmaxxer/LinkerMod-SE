#pragma once

#include "cscr_main.h"

void SE_RegisterProjectileV2Builtins();
void SE_InstallProjectileV2Hooks();
void SE_UninstallProjectileV2Hooks();
void SE_ProjectileV2TickServer(float dtSec);
void SE_ShutdownProjectileV2(scriptInstance_t inst);
