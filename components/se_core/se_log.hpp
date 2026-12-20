#pragma once

#include "se_config.hpp"

#include <filesystem>

namespace se::log {

using ConsolePrintFn = void(__cdecl*)(int channel, const char* msg);

void Init(const std::filesystem::path& game_root, const Config& cfg);
void SetConsoleMirrorCallback(ConsolePrintFn fn);
void Info(const char* subsystem, const char* fmt, ...);
void Warn(const char* subsystem, const char* fmt, ...);
void Error(const char* subsystem, const char* fmt, ...);
void Debug(const char* subsystem, const char* fmt, ...);
void Flush();
void Shutdown();

} // namespace se::log
