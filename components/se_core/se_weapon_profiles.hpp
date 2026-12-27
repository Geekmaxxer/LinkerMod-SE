#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace se::weapon_profiles {

inline constexpr std::size_t kMaxProfiles = 256u;
inline constexpr std::size_t kMaxClients = 18u;
inline constexpr std::size_t kMaxIdLen = 128u;
inline constexpr std::size_t kMaxHideTags = 32u;
inline constexpr std::size_t kMaxAttachModels = 16u;

namespace detail {
extern std::atomic<std::uint32_t> g_active_count;
} // namespace detail

struct WeaponProfileSpec {
    std::optional<std::string> displayName;
    std::optional<float> damageScale;
    std::optional<int> damageFlat;
    std::optional<int> minDamage;
    std::optional<float> fireRateScale;
    std::optional<int> fireTimeMs;
    std::optional<float> reloadScale;
    std::optional<int> reloadTimeMs;
    std::optional<int> adsTimeMs;
    std::optional<float> clipSizeScale;
    std::optional<int> clipSize;
    std::optional<float> maxAmmoScale;
    std::optional<int> maxAmmo;
    std::optional<float> spreadScale;
    std::optional<float> recoilScale;
    std::optional<float> moveSpeedScale;
    std::optional<std::string> camoPath;
    std::optional<std::string> fireSoundPath;
    std::optional<std::string> reloadSoundPath;
    std::vector<std::string> hideTags;
    std::vector<std::pair<std::string, std::string>> attachModels;
};

// Lock-free atomic fast-path check: zero-overhead skip when no profiles or bindings exist.
inline bool HasActiveProfiles() noexcept {
    return detail::g_active_count.load(std::memory_order_acquire) != 0u;
}

// Normalizes a profile ID or weapon name (ASCII trimmed + lowercased).
// Returns empty string if empty, too long, or contains control characters.
std::string NormalizeId(std::string_view id);

// Creates or updates a named virtual weapon profile.
bool CreateProfile(std::string_view profileId,
                   const WeaponProfileSpec& spec,
                   std::string* outError = nullptr);

// Deletes a named virtual weapon profile (and clears bindings referencing it).
bool DeleteProfile(std::string_view profileId);

// Retrieves a stored profile specification by ID.
bool GetProfile(std::string_view profileId, WeaponProfileSpec& out);

// Binds an existing profileId to (clientNum, weaponName).
bool ApplyPlayerProfile(int clientNum,
                        std::string_view weaponName,
                        std::string_view profileId);

// Clears a player's active profile binding for weaponName.
bool ClearPlayerProfile(int clientNum, std::string_view weaponName);

// Clears all active profile bindings for clientNum.
void ClearAllPlayerProfiles(int clientNum);

// Returns the active profile ID bound to (clientNum, weaponName), or empty string if none.
std::string GetPlayerProfileId(int clientNum, std::string_view weaponName);

// Resolves and copies the active WeaponProfileSpec bound to (clientNum, weaponName).
bool GetPlayerProfileSpec(int clientNum,
                          std::string_view weaponName,
                          WeaponProfileSpec& out);

// Parses a loose JSON weapon override document into a WeaponProfileSpec using se::json.
bool ParseWeaponOverrideJson(std::string_view jsonText,
                             WeaponProfileSpec& outSpec,
                             std::string* outError = nullptr);

std::size_t ProfileCount() noexcept;
std::size_t BindingCount() noexcept;

// Clears all profiles and player bindings on map shutdown / map_restart / disconnect.
void ResetAll();

} // namespace se::weapon_profiles
