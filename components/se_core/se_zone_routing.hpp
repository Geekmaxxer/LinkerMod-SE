#pragma once

#include <cctype>
#include <cstddef>
#include <string_view>

namespace se::zone_routing {

// Retail BO1 opens zone/Common/mod.ff before GameMod's mod-directory fallback.
// Routing active mod zones through distinct logical names prevents any global
// zone/Common/mod.ff from silently shadowing mods/<fs_game>/mod.ff..mod15.ff.
inline constexpr int kMaxModZones = 16;

inline constexpr const char* kPhysicalModZones[kMaxModZones] = {
    "mod", "mod1", "mod2", "mod3", "mod4", "mod5", "mod6", "mod7",
    "mod8", "mod9", "mod10", "mod11", "mod12", "mod13", "mod14", "mod15"
};

inline constexpr const char* kLogicalModZones[kMaxModZones] = {
    "lmse_mod0", "lmse_mod1", "lmse_mod2", "lmse_mod3",
    "lmse_mod4", "lmse_mod5", "lmse_mod6", "lmse_mod7",
    "lmse_mod8", "lmse_mod9", "lmse_mod10", "lmse_mod11",
    "lmse_mod12", "lmse_mod13", "lmse_mod14", "lmse_mod15"
};

inline bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

inline bool IsActiveModDirectory(std::string_view fs_game) {
    while (!fs_game.empty() && (fs_game.front() == '/' || fs_game.front() == '\\' || fs_game.front() == ' ')) {
        fs_game.remove_prefix(1);
    }
    while (!fs_game.empty() && (fs_game.back() == '/' || fs_game.back() == '\\' || fs_game.back() == ' ')) {
        fs_game.remove_suffix(1);
    }
    if (fs_game.empty() || EqualsIgnoreCase(fs_game, "raw")) return false;
    if (fs_game.size() <= 5) return false;
    // Must begin with "mods/" or "mods\" followed by a non-empty mod name
    if (!EqualsIgnoreCase(fs_game.substr(0, 4), "mods")) return false;
    if (fs_game[4] != '/' && fs_game[4] != '\\') return false;
    return fs_game.substr(5).find_first_not_of("/\\ ") != std::string_view::npos;
}

inline const char* LogicalModZone(int index, std::string_view fs_game, bool enabled = true) {
    if (index < 0 || index >= kMaxModZones) return nullptr;
    if (enabled && IsActiveModDirectory(fs_game)) {
        return kLogicalModZones[index];
    }
    return kPhysicalModZones[index];
}

// Empty means no special logical-to-physical translation applies.
inline std::string_view PhysicalModZone(std::string_view logical_name, std::string_view fs_game, bool enabled = true) {
    if (!enabled || !IsActiveModDirectory(fs_game)) return {};
    for (int i = 0; i < kMaxModZones; ++i) {
        if (logical_name == kLogicalModZones[i]) {
            return kPhysicalModZones[i];
        }
    }
    return {};
}

} // namespace se::zone_routing
