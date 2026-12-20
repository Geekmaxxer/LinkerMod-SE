#pragma once

#include "se_config.hpp"

#include <filesystem>

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace se {

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
void EarlyInit(HMODULE game_mod_module);
#endif

void PostComInit(const char* active_fs_game);
void PostLevelFastFilesLoad(const char* map_name, const char* active_fs_game);
void Shutdown();

const Config& GetConfig();
const std::filesystem::path& GetGameRoot();

} // namespace se
