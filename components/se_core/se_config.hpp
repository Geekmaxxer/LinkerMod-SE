#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

namespace se {

struct Config {
    // [General]
    bool enabled = true;
    bool enable_zone_routing = true;
    bool enable_glass_snapshot_fix = true;
    bool enable_borderless_snap = true;
    bool enable_crash_dumps = true;

    // [Compiler]
    std::uint32_t debug_arena_mb = 64; // Clamped to [32, 128]

    // [Logging]
    bool log_enabled = true;
    bool log_verbose = false;
    bool log_mirror_console = false;

    // [Plugins]
    bool plugins_enabled = true;

    // [Pools]
    std::unordered_map<std::string, std::uint32_t> pool_overrides;
};

Config ParseConfigText(std::string_view text);
Config LoadConfigFile(const std::filesystem::path& path);

} // namespace se
