#include "se_log.hpp"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <mutex>
#include <string>

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace se::log {
namespace {

std::mutex g_log_mutex;
std::ofstream g_log_file;
std::atomic<bool> g_enabled{false};
std::atomic<bool> g_verbose{false};
std::atomic<bool> g_mirror_console{false};
ConsolePrintFn g_console_fn = nullptr;

std::string FormatTimestamp() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t t = system_clock::to_time_t(now);
    std::tm tm_local{};
#if defined(_WIN32)
    localtime_s(&tm_local, &t);
#else
    localtime_r(&t, &tm_local);
#endif
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
        tm_local.tm_year + 1900, tm_local.tm_mon + 1, tm_local.tm_mday,
        tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec,
        static_cast<int>(ms.count()));
    return buf;
}

void WriteLine(const char* level, const char* subsystem, const char* fmt, va_list args) {
    if (!g_enabled.load(std::memory_order_acquire)) return;

    char msg[2048]{};
    std::vsnprintf(msg, sizeof(msg), fmt ? fmt : "", args);

    const std::string line = "[" + FormatTimestamp() + "] [" + level + "] [" +
        (subsystem ? subsystem : "core") + "] " + msg + "\n";

    ConsolePrintFn console_cb = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_log_mutex);
        if (g_log_file.is_open()) {
            g_log_file.write(line.data(), static_cast<std::streamsize>(line.size()));
            g_log_file.flush();
        }
        if (g_mirror_console.load(std::memory_order_relaxed)) {
            console_cb = g_console_fn;
        }
    }

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
    OutputDebugStringA(line.c_str());
#endif
    if (console_cb) {
        console_cb(0, line.c_str());
    }
}

} // namespace

void Init(const std::filesystem::path& game_root, const Config& cfg) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    g_enabled.store(cfg.log_enabled, std::memory_order_release);
    g_verbose.store(cfg.log_verbose, std::memory_order_release);
    g_mirror_console.store(cfg.log_mirror_console, std::memory_order_release);

    if (!cfg.log_enabled) {
        if (g_log_file.is_open()) g_log_file.close();
        return;
    }

    std::error_code ec;
    const std::filesystem::path log_dir = game_root / "logs";
    std::filesystem::create_directories(log_dir, ec);
    const std::filesystem::path log_path = log_dir / "linkermod-se.log";

    if (g_log_file.is_open()) g_log_file.close();
    g_log_file.open(log_path, std::ios::out | std::ios::trunc);
}

void SetConsoleMirrorCallback(ConsolePrintFn fn) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    g_console_fn = fn;
}

void Info(const char* subsystem, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteLine("INFO", subsystem, fmt, args);
    va_end(args);
}

void Warn(const char* subsystem, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteLine("WARN", subsystem, fmt, args);
    va_end(args);
}

void Error(const char* subsystem, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteLine("ERROR", subsystem, fmt, args);
    va_end(args);
}

void Debug(const char* subsystem, const char* fmt, ...) {
    if (!g_verbose.load(std::memory_order_acquire)) return;
    va_list args;
    va_start(args, fmt);
    WriteLine("DEBUG", subsystem, fmt, args);
    va_end(args);
}

void Flush() {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_file.is_open()) g_log_file.flush();
}

void Shutdown() {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_file.is_open()) {
        g_log_file.flush();
        g_log_file.close();
    }
    g_enabled.store(false, std::memory_order_release);
}

} // namespace se::log
