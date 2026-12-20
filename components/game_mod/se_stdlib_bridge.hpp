#pragma once

#include "cscr_main.h"

// Registers all Wave 3A Standard Library builtins & methods (Server GSC + Client CSC).
void SE_RegisterStdlibBuiltins();

// Ensures se::sfs::GlobalFs() is pointed at the active mod's userdata root.
void SE_EnsureSandboxRootConfigured();

// Cleans up per-match stdlib handles/commands and flushes persistent storage on shutdown.
void SE_ShutdownStdlib(scriptInstance_t inst);
