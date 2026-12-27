#include "se_weapon_profiles.hpp"
#include "se_json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace se::weapon_profiles {

namespace detail {
std::atomic<std::uint32_t> g_active_count{0u};
} // namespace detail

namespace {

std::shared_mutex g_mutex;
std::unordered_map<std::string, WeaponProfileSpec> g_profiles;
std::array<std::unordered_map<std::string, std::string>, kMaxClients> g_playerBindings;
std::atomic<std::uint32_t> g_profile_count{0u};
std::atomic<std::uint32_t> g_binding_count{0u};

bool IsAsciiSpace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string TrimAscii(std::string_view s) {
    std::size_t start = 0u;
    std::size_t end = s.size();
    while (start < end && IsAsciiSpace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    while (end > start && IsAsciiSpace(static_cast<unsigned char>(s[end - 1u]))) {
        --end;
    }
    return std::string(s.substr(start, end - start));
}

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool ValidateSafeRelAssetPath(std::string_view relPath, std::string& outNormalized, std::string* outError) {
    outNormalized.clear();
    if (relPath.empty() || relPath.size() > 240u) {
        if (outError) *outError = "asset path empty or too long";
        return false;
    }
    if (relPath[0] == '/' || relPath[0] == '\\') {
        if (outError) *outError = "absolute or UNC asset path rejected";
        return false;
    }
    if (relPath.back() == '/' || relPath.back() == '\\') {
        if (outError) *outError = "trailing separator in asset path rejected";
        return false;
    }
    for (unsigned char ch : relPath) {
        if (ch < 0x20u || ch == 0x7Fu) {
            if (outError) *outError = "control character in asset path rejected";
            return false;
        }
        if (ch == ':' || ch == '*' || ch == '?' || ch == '"' ||
            ch == '<' || ch == '>' || ch == '|') {
            if (outError) *outError = "forbidden character in asset path rejected";
            return false;
        }
    }

    std::size_t pos = 0u;
    std::vector<std::string> segments;
    while (pos < relPath.size()) {
        std::size_t sep = relPath.find_first_of("/\\", pos);
        if (sep == std::string_view::npos) sep = relPath.size();
        const std::string_view seg = relPath.substr(pos, sep - pos);
        pos = (sep < relPath.size()) ? (sep + 1u) : relPath.size();

        if (seg.empty() || seg == "." || seg == "..") {
            if (outError) *outError = "traversal or empty segment in asset path rejected";
            return false;
        }
        if (seg.back() == ' ' || seg.back() == '.') {
            if (outError) *outError = "trailing dot or space in asset path rejected";
            return false;
        }
        segments.emplace_back(seg);
    }

    for (std::size_t i = 0u; i < segments.size(); ++i) {
        if (i > 0u) outNormalized.push_back('/');
        outNormalized.append(segments[i]);
    }
    return true;
}

bool ValidateAndSanitizeSpec(const WeaponProfileSpec& in, WeaponProfileSpec& out, std::string* outError) {
    out = WeaponProfileSpec{};

    auto sanitizeScale = [&](const std::optional<float>& opt, float lo, float hi,
                             const char* fieldName, std::optional<float>& dst) -> bool {
        if (!opt.has_value()) return true;
        if (!std::isfinite(*opt)) {
            if (outError) *outError = std::string("non-finite value for ") + fieldName;
            return false;
        }
        dst = std::clamp(*opt, lo, hi);
        return true;
    };

    auto sanitizeInt = [&](const std::optional<int>& opt, int lo, int hi,
                           std::optional<int>& dst) {
        if (!opt.has_value()) return;
        dst = std::clamp(*opt, lo, hi);
    };

    if (in.displayName.has_value()) {
        std::string trimmed = TrimAscii(*in.displayName);
        if (trimmed.size() > 128u) {
            trimmed.resize(128u);
        }
        for (unsigned char c : trimmed) {
            if (c < 0x20u || c == 0x7Fu) {
                if (outError) *outError = "control character in displayName";
                return false;
            }
        }
        if (!trimmed.empty()) {
            out.displayName = std::move(trimmed);
        }
    }

    if (!sanitizeScale(in.damageScale, 0.05f, 100.0f, "damageScale", out.damageScale)) return false;
    sanitizeInt(in.damageFlat, 0, 100000, out.damageFlat);
    sanitizeInt(in.minDamage, 0, 100000, out.minDamage);
    if (!sanitizeScale(in.fireRateScale, 0.05f, 20.0f, "fireRateScale", out.fireRateScale)) return false;
    sanitizeInt(in.fireTimeMs, 1, 30000, out.fireTimeMs);
    if (!sanitizeScale(in.reloadScale, 0.05f, 20.0f, "reloadScale", out.reloadScale)) return false;
    sanitizeInt(in.reloadTimeMs, 1, 30000, out.reloadTimeMs);
    sanitizeInt(in.adsTimeMs, 1, 10000, out.adsTimeMs);
    if (!sanitizeScale(in.clipSizeScale, 0.05f, 20.0f, "clipSizeScale", out.clipSizeScale)) return false;
    sanitizeInt(in.clipSize, 1, 9999, out.clipSize);
    if (!sanitizeScale(in.maxAmmoScale, 0.05f, 20.0f, "maxAmmoScale", out.maxAmmoScale)) return false;
    sanitizeInt(in.maxAmmo, 1, 99999, out.maxAmmo);
    if (!sanitizeScale(in.spreadScale, 0.0f, 10.0f, "spreadScale", out.spreadScale)) return false;
    if (!sanitizeScale(in.recoilScale, 0.0f, 10.0f, "recoilScale", out.recoilScale)) return false;
    if (!sanitizeScale(in.moveSpeedScale, 0.1f, 5.0f, "moveSpeedScale", out.moveSpeedScale)) return false;

    if (in.camoPath.has_value() && !in.camoPath->empty()) {
        std::string norm;
        if (!ValidateSafeRelAssetPath(*in.camoPath, norm, outError)) return false;
        out.camoPath = std::move(norm);
    }
    if (in.fireSoundPath.has_value() && !in.fireSoundPath->empty()) {
        std::string norm;
        if (!ValidateSafeRelAssetPath(*in.fireSoundPath, norm, outError)) return false;
        out.fireSoundPath = std::move(norm);
    }
    if (in.reloadSoundPath.has_value() && !in.reloadSoundPath->empty()) {
        std::string norm;
        if (!ValidateSafeRelAssetPath(*in.reloadSoundPath, norm, outError)) return false;
        out.reloadSoundPath = std::move(norm);
    }

    for (const auto& tag : in.hideTags) {
        if (out.hideTags.size() >= kMaxHideTags) break;
        std::string normTag = NormalizeId(tag);
        if (!normTag.empty()) {
            out.hideTags.push_back(std::move(normTag));
        }
    }

    for (const auto& kv : in.attachModels) {
        if (out.attachModels.size() >= kMaxAttachModels) break;
        std::string normTag = NormalizeId(kv.first);
        std::string normModel = TrimAscii(kv.second);
        if (!normTag.empty() && !normModel.empty() && normModel.size() <= kMaxIdLen) {
            out.attachModels.emplace_back(std::move(normTag), std::move(normModel));
        }
    }

    return true;
}

void UpdateActiveCountsLocked() {
    const auto profCount = static_cast<std::uint32_t>(g_profiles.size());
    std::uint32_t bindCount = 0u;
    for (const auto& m : g_playerBindings) {
        bindCount += static_cast<std::uint32_t>(m.size());
    }
    g_profile_count.store(profCount, std::memory_order_release);
    g_binding_count.store(bindCount, std::memory_order_release);
    detail::g_active_count.store(profCount + bindCount, std::memory_order_release);
}

bool ExtractNumber(const se::json::JsonValue& val, double& outNum) {
    if (val.type == se::json::Type::Int) {
        outNum = static_cast<double>(val.intVal);
        return true;
    }
    if (val.type == se::json::Type::Double && std::isfinite(val.doubleVal)) {
        outNum = val.doubleVal;
        return true;
    }
    return false;
}

} // namespace

std::string NormalizeId(std::string_view id) {
    std::size_t start = 0u;
    std::size_t end = id.size();
    while (start < end && IsAsciiSpace(static_cast<unsigned char>(id[start]))) {
        ++start;
    }
    while (end > start && IsAsciiSpace(static_cast<unsigned char>(id[end - 1u]))) {
        --end;
    }

    const std::string_view trimmed = id.substr(start, end - start);
    if (trimmed.empty() || trimmed.size() > kMaxIdLen) {
        return {};
    }

    std::string out;
    out.reserve(trimmed.size());
    for (unsigned char c : trimmed) {
        if (c < 0x20u || c == 0x7Fu) {
            return {};
        }
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool CreateProfile(std::string_view profileId,
                   const WeaponProfileSpec& spec,
                   std::string* outError) {
    const std::string id = NormalizeId(profileId);
    if (id.empty()) {
        if (outError) *outError = "invalid or empty profileId";
        return false;
    }

    WeaponProfileSpec sanitized;
    if (!ValidateAndSanitizeSpec(spec, sanitized, outError)) {
        return false;
    }

    std::unique_lock<std::shared_mutex> lock(g_mutex);
    if (g_profiles.find(id) == g_profiles.end() && g_profiles.size() >= kMaxProfiles) {
        if (outError) *outError = "weapon profile capacity reached";
        return false;
    }
    g_profiles[id] = std::move(sanitized);
    UpdateActiveCountsLocked();
    return true;
}

bool DeleteProfile(std::string_view profileId) {
    if (!HasActiveProfiles()) return false;
    const std::string id = NormalizeId(profileId);
    if (id.empty()) return false;

    std::unique_lock<std::shared_mutex> lock(g_mutex);
    if (g_profiles.erase(id) == 0u) {
        return false;
    }
    for (auto& m : g_playerBindings) {
        for (auto it = m.begin(); it != m.end();) {
            if (it->second == id) {
                it = m.erase(it);
            } else {
                ++it;
            }
        }
    }
    UpdateActiveCountsLocked();
    return true;
}

bool GetProfile(std::string_view profileId, WeaponProfileSpec& out) {
    if (!HasActiveProfiles()) return false;
    const std::string id = NormalizeId(profileId);
    if (id.empty()) return false;

    std::shared_lock<std::shared_mutex> lock(g_mutex);
    const auto it = g_profiles.find(id);
    if (it == g_profiles.end()) {
        return false;
    }
    out = it->second;
    return true;
}

bool ApplyPlayerProfile(int clientNum,
                        std::string_view weaponName,
                        std::string_view profileId) {
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) {
        return false;
    }
    const std::string weapKey = NormalizeId(weaponName);
    const std::string profKey = NormalizeId(profileId);
    if (weapKey.empty() || profKey.empty()) {
        return false;
    }

    std::unique_lock<std::shared_mutex> lock(g_mutex);
    if (g_profiles.find(profKey) == g_profiles.end()) {
        return false;
    }
    g_playerBindings[static_cast<std::size_t>(clientNum)][weapKey] = profKey;
    UpdateActiveCountsLocked();
    return true;
}

bool ClearPlayerProfile(int clientNum, std::string_view weaponName) {
    if (!HasActiveProfiles()) return false;
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) {
        return false;
    }
    const std::string weapKey = NormalizeId(weaponName);
    if (weapKey.empty()) {
        return false;
    }

    std::unique_lock<std::shared_mutex> lock(g_mutex);
    auto& bindings = g_playerBindings[static_cast<std::size_t>(clientNum)];
    const std::size_t erased = bindings.erase(weapKey);
    if (erased > 0u) {
        UpdateActiveCountsLocked();
        return true;
    }
    return false;
}

void ClearAllPlayerProfiles(int clientNum) {
    if (!HasActiveProfiles()) return;
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) {
        return;
    }
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    g_playerBindings[static_cast<std::size_t>(clientNum)].clear();
    UpdateActiveCountsLocked();
}

std::string GetPlayerProfileId(int clientNum, std::string_view weaponName) {
    if (!HasActiveProfiles()) return {};
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) {
        return {};
    }
    const std::string weapKey = NormalizeId(weaponName);
    if (weapKey.empty()) {
        return {};
    }

    std::shared_lock<std::shared_mutex> lock(g_mutex);
    const auto& bindings = g_playerBindings[static_cast<std::size_t>(clientNum)];
    const auto it = bindings.find(weapKey);
    if (it == bindings.end()) {
        return {};
    }
    return it->second;
}

bool GetPlayerProfileSpec(int clientNum,
                          std::string_view weaponName,
                          WeaponProfileSpec& out) {
    if (!HasActiveProfiles()) return false;
    if (clientNum < 0 || static_cast<std::size_t>(clientNum) >= kMaxClients) {
        return false;
    }
    const std::string weapKey = NormalizeId(weaponName);
    if (weapKey.empty()) {
        return false;
    }

    std::shared_lock<std::shared_mutex> lock(g_mutex);
    const auto& bindings = g_playerBindings[static_cast<std::size_t>(clientNum)];
    const auto bIt = bindings.find(weapKey);
    if (bIt == bindings.end()) {
        return false;
    }
    const auto pIt = g_profiles.find(bIt->second);
    if (pIt == g_profiles.end()) {
        return false;
    }
    out = pIt->second;
    return true;
}

bool ParseWeaponOverrideJson(std::string_view jsonText,
                             WeaponProfileSpec& outSpec,
                             std::string* outError) {
    outSpec = WeaponProfileSpec{};
    se::json::JsonValue root;
    std::string parseErr;
    if (!se::json::Parse(jsonText, root, &parseErr)) {
        if (outError) *outError = parseErr.empty() ? "invalid JSON" : parseErr;
        return false;
    }
    if (root.type != se::json::Type::Object) {
        if (outError) *outError = "weapon override JSON root must be an object";
        return false;
    }

    WeaponProfileSpec raw;
    for (const auto& [rawKey, val] : root.objectVal) {
        const std::string key = ToLowerAscii(rawKey);
        if (val.type == se::json::Type::Null) {
            continue;
        }

        auto readFloat = [&](std::optional<float>& dst) -> bool {
            double num = 0.0;
            if (!ExtractNumber(val, num)) {
                if (outError) *outError = "expected numeric value for field '" + rawKey + "'";
                return false;
            }
            dst = static_cast<float>(num);
            return true;
        };

        auto readInt = [&](std::optional<int>& dst) -> bool {
            double num = 0.0;
            if (!ExtractNumber(val, num)) {
                if (outError) *outError = "expected integer value for field '" + rawKey + "'";
                return false;
            }
            dst = static_cast<int>(std::llround(num));
            return true;
        };

        auto readStr = [&](std::optional<std::string>& dst) -> bool {
            if (val.type != se::json::Type::String) {
                if (outError) *outError = "expected string value for field '" + rawKey + "'";
                return false;
            }
            dst = val.strVal;
            return true;
        };

        if (key == "displayname" || key == "display_name") {
            if (!readStr(raw.displayName)) return false;
        } else if (key == "damagescale" || key == "damage_scale") {
            if (!readFloat(raw.damageScale)) return false;
        } else if (key == "damageflat" || key == "damage_flat" || key == "damage") {
            if (!readInt(raw.damageFlat)) return false;
        } else if (key == "mindamage" || key == "min_damage") {
            if (!readInt(raw.minDamage)) return false;
        } else if (key == "fireratescale" || key == "fire_rate_scale") {
            if (!readFloat(raw.fireRateScale)) return false;
        } else if (key == "firetimems" || key == "fire_time_ms" || key == "firetime" || key == "fire_time") {
            if (!readInt(raw.fireTimeMs)) return false;
        } else if (key == "reloadscale" || key == "reload_scale") {
            if (!readFloat(raw.reloadScale)) return false;
        } else if (key == "reloadtimems" || key == "reload_time_ms" || key == "reloadtime" || key == "reload_time") {
            if (!readInt(raw.reloadTimeMs)) return false;
        } else if (key == "adstimems" || key == "ads_time_ms" || key == "adstime" || key == "ads_time") {
            if (!readInt(raw.adsTimeMs)) return false;
        } else if (key == "clipsizescale" || key == "clip_size_scale") {
            if (!readFloat(raw.clipSizeScale)) return false;
        } else if (key == "clipsize" || key == "clip_size") {
            if (!readInt(raw.clipSize)) return false;
        } else if (key == "maxammoscale" || key == "max_ammo_scale") {
            if (!readFloat(raw.maxAmmoScale)) return false;
        } else if (key == "maxammo" || key == "max_ammo") {
            if (!readInt(raw.maxAmmo)) return false;
        } else if (key == "spreadscale" || key == "spread_scale") {
            if (!readFloat(raw.spreadScale)) return false;
        } else if (key == "recoilscale" || key == "recoil_scale") {
            if (!readFloat(raw.recoilScale)) return false;
        } else if (key == "movespeedscale" || key == "move_speed_scale") {
            if (!readFloat(raw.moveSpeedScale)) return false;
        } else if (key == "camopath" || key == "camo_path" || key == "camo") {
            if (!readStr(raw.camoPath)) return false;
        } else if (key == "firesoundpath" || key == "fire_sound_path" || key == "firesound" || key == "fire_sound") {
            if (!readStr(raw.fireSoundPath)) return false;
        } else if (key == "reloadsoundpath" || key == "reload_sound_path" || key == "reloadsound" || key == "reload_sound") {
            if (!readStr(raw.reloadSoundPath)) return false;
        } else if (key == "hidetags" || key == "hide_tags") {
            if (val.type != se::json::Type::Array) {
                if (outError) *outError = "expected array for hideTags";
                return false;
            }
            for (const auto& elem : val.arrayVal) {
                if (elem.type != se::json::Type::String) {
                    if (outError) *outError = "expected string entry in hideTags";
                    return false;
                }
                raw.hideTags.push_back(elem.strVal);
            }
        } else if (key == "attachmodels" || key == "attach_models") {
            if (val.type == se::json::Type::Array) {
                for (const auto& elem : val.arrayVal) {
                    if (elem.type == se::json::Type::Object) {
                        const auto* tagVal = elem.FindKey("tag");
                        const auto* modelVal = elem.FindKey("model");
                        if (!tagVal || !modelVal ||
                            tagVal->type != se::json::Type::String ||
                            modelVal->type != se::json::Type::String) {
                            if (outError) *outError = "attachModels object entry requires string 'tag' and 'model'";
                            return false;
                        }
                        raw.attachModels.emplace_back(tagVal->strVal, modelVal->strVal);
                    } else if (elem.type == se::json::Type::Array && elem.arrayVal.size() == 2u &&
                               elem.arrayVal[0].type == se::json::Type::String &&
                               elem.arrayVal[1].type == se::json::Type::String) {
                        raw.attachModels.emplace_back(elem.arrayVal[0].strVal, elem.arrayVal[1].strVal);
                    } else {
                        if (outError) *outError = "invalid attachModels array entry";
                        return false;
                    }
                }
            } else if (val.type == se::json::Type::Object) {
                for (const auto& [tagName, modelVal] : val.objectVal) {
                    if (modelVal.type != se::json::Type::String) {
                        if (outError) *outError = "attachModels object map values must be strings";
                        return false;
                    }
                    raw.attachModels.emplace_back(tagName, modelVal.strVal);
                }
            } else {
                if (outError) *outError = "expected array or object for attachModels";
                return false;
            }
        }
    }

    return ValidateAndSanitizeSpec(raw, outSpec, outError);
}

std::size_t ProfileCount() noexcept {
    return static_cast<std::size_t>(g_profile_count.load(std::memory_order_acquire));
}

std::size_t BindingCount() noexcept {
    return static_cast<std::size_t>(g_binding_count.load(std::memory_order_acquire));
}

void ResetAll() {
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    g_profiles.clear();
    for (auto& m : g_playerBindings) {
        m.clear();
    }
    UpdateActiveCountsLocked();
}

} // namespace se::weapon_profiles
