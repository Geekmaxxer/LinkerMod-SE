#include "se_config.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <sstream>

namespace se {
namespace {

std::string_view Trim(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return sv;
}

std::string ToLower(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool ParseBool(std::string_view val, bool& out) {
    const std::string lower = ToLower(Trim(val));
    if (lower == "1" || lower == "true" || lower == "yes" || lower == "on") {
        out = true;
        return true;
    }
    if (lower == "0" || lower == "false" || lower == "no" || lower == "off") {
        out = false;
        return true;
    }
    return false;
}

bool ParseUint32(std::string_view val, std::uint32_t& out) {
    val = Trim(val);
    if (val.empty()) return false;
    std::uint32_t parsed = 0;
    const auto res = std::from_chars(val.data(), val.data() + val.size(), parsed, 10);
    if (res.ec != std::errc{} || res.ptr != val.data() + val.size()) return false;
    out = parsed;
    return true;
}

std::string_view StripInlineComment(std::string_view sv) {
    for (std::size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '#' || sv[i] == ';') {
            return sv.substr(0, i);
        }
    }
    return sv;
}

} // namespace

Config ParseConfigText(std::string_view text) {
    Config cfg{};
    std::string section;

    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view line = text.substr(pos, nl - pos);
        pos = (nl < text.size()) ? nl + 1 : text.size();

        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        // Strip UTF-8 BOM if present on first line
        if (line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF) {
            line.remove_prefix(3);
        }

        line = Trim(StripInlineComment(line));
        if (line.empty()) continue;

        if (line.front() == '[' && line.back() == ']' && line.size() >= 2) {
            section = ToLower(Trim(line.substr(1, line.size() - 2)));
            continue;
        }

        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;

        const std::string key = ToLower(Trim(line.substr(0, eq)));
        const std::string_view val = Trim(line.substr(eq + 1));
        if (key.empty()) continue;

        bool bval = false;
        std::uint32_t uval = 0;

        if (section == "general") {
            if (key == "enabled" && ParseBool(val, bval)) cfg.enabled = bval;
            else if (key == "enablezonerouting" && ParseBool(val, bval)) cfg.enable_zone_routing = bval;
            else if (key == "enableglasssnapshotfix" && ParseBool(val, bval)) cfg.enable_glass_snapshot_fix = bval;
            else if (key == "enableborderlesssnap" && ParseBool(val, bval)) cfg.enable_borderless_snap = bval;
            else if (key == "enablecrashdumps" && ParseBool(val, bval)) cfg.enable_crash_dumps = bval;
        } else if (section == "compiler") {
            if ((key == "debugarenamb" || key == "se_compiler_arena_mb") && ParseUint32(val, uval)) {
                cfg.debug_arena_mb = std::clamp<std::uint32_t>(uval, 32u, 128u);
            }
        } else if (section == "logging") {
            if (key == "enabled" && ParseBool(val, bval)) cfg.log_enabled = bval;
            else if (key == "verbose" && ParseBool(val, bval)) cfg.log_verbose = bval;
            else if (key == "mirrorconsole" && ParseBool(val, bval)) cfg.log_mirror_console = bval;
        } else if (section == "plugins") {
            if (key == "enabled" && ParseBool(val, bval)) cfg.plugins_enabled = bval;
        } else if (section == "pools") {
            if (ParseUint32(val, uval) && uval > 0) {
                cfg.pool_overrides[key] = uval;
            }
        }
    }

    return cfg;
}

Config LoadConfigFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) return Config{};
    std::ostringstream ss;
    ss << file.rdbuf();
    return ParseConfigText(ss.str());
}

} // namespace se
