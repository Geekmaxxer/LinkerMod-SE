#include "stdafx.h"
#include "se_assets_v3_bridge.hpp"
#include "se_render_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_stdlib_bridge.hpp"

#include "../se_core/se_audio_engine.hpp"
#include "../se_core/se_gameplay_state.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_runtime_assets.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../se_core/se_sound_override.hpp"
#include "../se_core/se_weapon_profiles.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

// =========================================================================
// Verified Retail BlackOps.exe Addresses & Signatures (wave13_assets.json)
// =========================================================================

using SND_PlayInternal_t = void(__cdecl*)(unsigned int aliasHash, int fadeTimeMs, float attenuation,
                                          unsigned int entHandle, const float* origin, const float* dir,
                                          bool notify, void* playback);
using SEH_StringEd_GetString_FastFile_t = const char*(__cdecl*)(const char* pszReference);
using StringTable_GetAsset_FastFile_t = void(__cdecl*)(const char* filename, const void** tablePtr);
using StringTable_Lookup_t = const char*(__cdecl*)(const void* table, int comparisonColumn,
                                                   const char* value, int returnColumn);
using FX_SpawnEffect_t = int(__cdecl*)(void* system, const void* def, int msecBegin,
                                       const float* origin, const float (*axis)[3],
                                       int dobjHandle, int boneIndex, int runnerSortOrder,
                                       unsigned short owner, unsigned int markEntnum,
                                       const void* offsetOrient);
using FX_EffectFromHandle_t = void*(__cdecl*)(void* system, int handle);
using FX_PlayOrientedEffect_t = int(__cdecl*)(int localClientNum, const void* def, int startMsec,
                                              const float* origin, const float (*axis)[3]);
using DB_FindXAssetHeader_Raw_t = void*(__cdecl*)(int type, const char* name, bool errorIfMissing, int waitTime);

constexpr std::uintptr_t kAddr_SND_PlayInternal               = 0x00620AA0u;
constexpr std::uintptr_t kAddr_SEH_StringEd_GetString_FF      = 0x00833BB0u;
constexpr std::uintptr_t kAddr_StringTable_GetAsset_FF        = 0x005F25C0u;
constexpr std::uintptr_t kAddr_StringTable_Lookup             = 0x0053B940u;
constexpr std::uintptr_t kAddr_FX_SpawnEffect                 = 0x0054DDD0u;
constexpr std::uintptr_t kAddr_FX_EffectFromHandle            = 0x004052F0u;
constexpr std::uintptr_t kAddr_FX_PlayOrientedEffect          = 0x006816B0u;
constexpr std::uintptr_t kAddr_DB_FindXAssetHeader            = 0x00699370u;
constexpr std::uintptr_t kAddr_CgWeaponsArrayPtr              = 0x00C1C6DCu;
constexpr std::uintptr_t kAddr_LevelTime                      = 0x01C04890u;

constexpr int kAssetTypeFx = 28;

SND_PlayInternal_t                SND_PlayInternal_o                = nullptr;
SEH_StringEd_GetString_FastFile_t SEH_StringEd_GetString_FastFile_o = nullptr;
StringTable_GetAsset_FastFile_t   StringTable_GetAsset_FastFile_o   = nullptr;
FX_SpawnEffect_t                  FX_SpawnEffect_o                  = nullptr;

const auto kFX_EffectFromHandle   = reinterpret_cast<FX_EffectFromHandle_t>(kAddr_FX_EffectFromHandle);
const auto kFX_PlayOrientedEffect = reinterpret_cast<FX_PlayOrientedEffect_t>(kAddr_FX_PlayOrientedEffect);
const auto kStringTable_Lookup    = reinterpret_cast<StringTable_Lookup_t>(kAddr_StringTable_Lookup);
const auto kDB_FindXAssetHeader   = reinterpret_cast<DB_FindXAssetHeader_Raw_t>(kAddr_DB_FindXAssetHeader);

bool g_hooksInstalled = false;
bool g_fxEffectFromHandleVerified = false;
bool g_fxPlayOrientedVerified = false;
bool g_stringTableLookupVerified = false;
bool g_dbFindAssetVerified = false;

const std::vector<std::string> kAudioExts = {".wav", ".ogg", ".mp3", ".flac"};
const std::vector<std::string> kJsonExts  = {".json", ".txt"};
const std::vector<std::string> kLocExts   = {".str", ".txt", ".loc"};
const std::vector<std::string> kCsvExts   = {".csv", ".txt"};
const std::vector<std::string> kFontExts  = {".ttf", ".otf"};

// =========================================================================
// Helpers: Parameter Reading & Retail SND_HashName (0x00661B40)
// =========================================================================

std::uint32_t ComputeSndHashName(std::string_view name) noexcept {
    if (name.empty()) return 0u;
    std::uint32_t h = 5381u;
    for (unsigned char c : name) {
        h = 65599u * h + static_cast<std::uint32_t>(std::tolower(c));
    }
    return (h == 0u) ? 1u : h;
}

int SafeFloatToInt(float v, int defVal) noexcept {
    if (!std::isfinite(v)) return defVal;
    const double d = static_cast<double>(v);
    if (d >= static_cast<double>((std::numeric_limits<int>::max)())) {
        return (std::numeric_limits<int>::max)();
    }
    if (d <= static_cast<double>((std::numeric_limits<int>::min)())) {
        return (std::numeric_limits<int>::min)();
    }
    return static_cast<int>(d);
}

int SafeRoundFloatToInt(float v, int defVal) noexcept {
    if (!std::isfinite(v)) return defVal;
    const double d = std::round(static_cast<double>(v));
    if (d >= static_cast<double>((std::numeric_limits<int>::max)())) {
        return (std::numeric_limits<int>::max)();
    }
    if (d <= static_cast<double>((std::numeric_limits<int>::min)())) {
        return (std::numeric_limits<int>::min)();
    }
    return static_cast<int>(d);
}

bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

const char* ReadStringParamSafe(unsigned int idx, scriptInstance_t inst) {
    if (se::vm::GetNumParam(inst) <= idx) return nullptr;
    const int t = se::vm::GetType(idx, inst);
    if (t != se::vm::kVarString && t != se::vm::kVarIString) return nullptr;
    return se::vm::GetString(idx, inst);
}

bool TryReadFiniteFloatParam(unsigned int idx, scriptInstance_t inst, float& outVal) {
    if (se::vm::GetNumParam(inst) <= idx) return false;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(idx, inst);
        if (!std::isfinite(v)) return false;
        outVal = v;
        return true;
    }
    if (t == se::vm::kVarInteger) {
        outVal = static_cast<float>(se::vm::GetInt(idx, inst));
        return true;
    }
    return false;
}

bool ReadOptionalFiniteFloatParam(unsigned int idx, scriptInstance_t inst, float defVal, float& outVal) {
    if (se::vm::GetNumParam(inst) <= idx || se::vm::GetType(idx, inst) == se::vm::kVarUndefined) {
        outVal = defVal;
        return true;
    }
    return TryReadFiniteFloatParam(idx, inst, outVal);
}

float ReadFloatParam(unsigned int idx, scriptInstance_t inst, float defVal) {
    float v = defVal;
    return TryReadFiniteFloatParam(idx, inst, v) ? v : defVal;
}

int ReadIntParam(unsigned int idx, scriptInstance_t inst, int defVal) {
    if (se::vm::GetNumParam(inst) <= idx) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return SafeFloatToInt(se::vm::GetFloat(idx, inst), defVal);
    return defVal;
}

gentity_s* ResolveEntityRef(scr_entref_t entref) {
    if (entref.classnum != 0 || entref.entnum >= MAX_GENTITIES) return nullptr;
    gentity_s* ent = &g_entities[entref.entnum];
    if (reinterpret_cast<const std::uint8_t*>(ent)[0xDDu] == 0u) return nullptr;
    return ent;
}

int ResolveClientNumArg(unsigned int idx, scriptInstance_t inst) {
    if (se::vm::GetNumParam(inst) <= idx) return -1;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) {
        const int c = se::vm::GetInt(idx, inst);
        return (c >= 0 && c < static_cast<int>(se::weapon_profiles::kMaxClients)) ? c : -1;
    }
    if (t == se::vm::kVarPointer && inst == SCRIPTINSTANCE_SERVER) {
        const unsigned int objId = se::vm::GetObject(idx, inst);
        if (se::vm::GetObjectType(inst, objId) != se::vm::kObjTypeEntity) {
            return -1;
        }
        const scr_entref_t ref = se::vm::GetEntityRef(idx, inst);
        gentity_s* ent = ResolveEntityRef(ref);
        if (ent && ent->client) {
            return static_cast<int>(static_cast<unsigned char>(ent->client->ps.clientNum));
        }
    }
    return -1;
}

bool ReadFileBytes(const std::filesystem::path& absPath, std::vector<std::uint8_t>& outBytes) {
    outBytes.clear();
    std::ifstream ifs(absPath, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    const auto sz = ifs.tellg();
    if (sz <= 0 || static_cast<std::uint64_t>(sz) > se::sfs::kMaxFileBytes) return false;
    outBytes.resize(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(outBytes.data()), sz));
}

// =========================================================================
// 1. SoundAlias Hash Index + SND_PlayInternal Detour
// =========================================================================

std::shared_mutex g_soundHashMutex;
std::unordered_map<std::uint32_t, std::string> g_soundHashToAlias;

void RegisterSoundAliasHash(std::string_view alias) {
    const std::string key = se::sound_override::NormalizeAliasKey(alias);
    if (key.empty()) return;
    const std::uint32_t h = ComputeSndHashName(key);
    if (h == 0u) return;
    std::unique_lock<std::shared_mutex> lock(g_soundHashMutex);
    g_soundHashToAlias[h] = key;
}

void UnregisterSoundAliasHash(std::string_view alias) {
    const std::string key = se::sound_override::NormalizeAliasKey(alias);
    if (key.empty()) return;
    const std::uint32_t h = ComputeSndHashName(key);
    std::unique_lock<std::shared_mutex> lock(g_soundHashMutex);
    g_soundHashToAlias.erase(h);
}

void ClearAllSoundAliasHashes() {
    std::unique_lock<std::shared_mutex> lock(g_soundHashMutex);
    g_soundHashToAlias.clear();
}

void __cdecl hk_SND_PlayInternal(unsigned int aliasHash, int fadeTimeMs, float attenuation,
                                 unsigned int entHandle, const float* origin, const float* dir,
                                 bool notify, void* playback) {
    // Lock-free atomic fast-path: zero overhead when no sound overrides are active
    if (!se::sound_override::HasAnyOverrides() || aliasHash == 0u) {
        SND_PlayInternal_o(aliasHash, fadeTimeMs, attenuation, entHandle, origin, dir, notify, playback);
        return;
    }

    std::string aliasKey;
    {
        std::shared_lock<std::shared_mutex> lock(g_soundHashMutex);
        const auto it = g_soundHashToAlias.find(aliasHash);
        if (it == g_soundHashToAlias.end()) {
            lock.unlock();
            SND_PlayInternal_o(aliasHash, fadeTimeMs, attenuation, entHandle, origin, dir, notify, playback);
            return;
        }
        aliasKey = it->second;
    }

    se::sound_override::SoundOverrideResolved resolved{};
    if (!se::sound_override::LookupAndSample(aliasKey, resolved)) {
        SND_PlayInternal_o(aliasHash, fadeTimeMs, attenuation, entHandle, origin, dir, notify, playback);
        return;
    }

    SE_EnsureSandboxRootConfigured();
    std::filesystem::path absPath;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(resolved.rel_audio_path, kAudioExts, absPath)) {
        SND_PlayInternal_o(aliasHash, fadeTimeMs, attenuation, entHandle, origin, dir, notify, playback);
        return;
    }

    const std::uint32_t entNum = entHandle & 0xFFFu;
    const bool play2D = (entNum == 0xFFFu) || (origin == nullptr) || (!resolved.is_3d);
    if (play2D) {
        se::audio::Engine().PlayFile2D(absPath, resolved.vol_scale, false, resolved.pitch);
    } else {
        se::audio::Engine().PlayFile3D(absPath, origin, resolved.vol_scale,
                                       resolved.min_dist, resolved.max_dist, false, resolved.pitch);
    }
}

// =========================================================================
// 2. LocalizedStrings & StringTables Detours
// =========================================================================

const char* __cdecl hk_SEH_StringEd_GetString_FastFile(const char* pszReference) {
    if (!se::runtime_assets::HasLocalizedOverrides() || !pszReference || !pszReference[0]) {
        return SEH_StringEd_GetString_FastFile_o(pszReference);
    }
    if (const char* overrideStr = se::runtime_assets::LookupLocalizedString(pszReference)) {
        return overrideStr;
    }
    return SEH_StringEd_GetString_FastFile_o(pszReference);
}

void __cdecl hk_StringTable_GetAsset_FastFile(const char* filename, const void** tablePtr) {
    if (!se::runtime_assets::HasStringTableOverrides() || !filename || !filename[0] || !tablePtr) {
        StringTable_GetAsset_FastFile_o(filename, tablePtr);
        return;
    }
    if (const void* virtualTable = se::runtime_assets::LookupStringTablePtr(filename)) {
        *tablePtr = virtualTable;
        return;
    }
    StringTable_GetAsset_FastFile_o(filename, tablePtr);
}

// =========================================================================
// 3. FX Modulation & Cloned FxEffectDef Pool + FX_SpawnEffect Detour
// =========================================================================

thread_local bool g_tlsPlayFxExActive = false;
thread_local se::runtime_assets::FxModulation g_tlsPlayFxExMod{};

struct ClonedFxDefHeader {
    alignas(16) std::uint8_t bytes[0x20]{};
};

std::mutex g_fxCloneMutex;
std::unordered_map<std::uint64_t, std::unique_ptr<ClonedFxDefHeader>> g_clonedFxDefs;

const void* GetOrCreateSpeedClonedFxDef(const void* origDef, float speedScale) {
    if (!origDef || std::fabs(speedScale - 1.0f) < 1e-4f) {
        return origDef;
    }
    // Verified retail FxEffectDef header is 0x20 bytes (+0x0C = int msecLoopingLife)
    const int origLife = *reinterpret_cast<const int*>(
        reinterpret_cast<const std::uint8_t*>(origDef) + 0x0Cu);
    if (origLife <= 0) {
        return origDef;
    }

    const auto quantSpeed = static_cast<std::uint32_t>(
        std::clamp(std::lround(speedScale * 100.0f), 5L, 2000L));
    const std::uint64_t key =
        (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(origDef)) << 16u) ^
        static_cast<std::uint64_t>(quantSpeed);

    std::lock_guard<std::mutex> lock(g_fxCloneMutex);
    const auto it = g_clonedFxDefs.find(key);
    if (it != g_clonedFxDefs.end()) {
        return it->second->bytes;
    }
    if (g_clonedFxDefs.size() >= 256u) {
        return origDef;
    }
    auto cloned = std::make_unique<ClonedFxDefHeader>();
    std::memcpy(cloned->bytes, origDef, 0x20u);
    const int scaledLife = (std::max)(1, static_cast<int>(std::lround(static_cast<float>(origLife) / speedScale)));
    std::memcpy(cloned->bytes + 0x0Cu, &scaledLife, sizeof(int));
    const void* ptr = cloned->bytes;
    g_clonedFxDefs.emplace(key, std::move(cloned));
    return ptr;
}

int __cdecl hk_FX_SpawnEffect(void* system, const void* def, int msecBegin,
                              const float* origin, const float (*axis)[3],
                              int dobjHandle, int boneIndex, int runnerSortOrder,
                              unsigned short owner, unsigned int markEntnum,
                              const void* offsetOrient) {
    // Lock-free atomic fast-path when no FX overrides or SE_PlayFxEx are active
    if (!se::runtime_assets::HasFxOverrides() && !g_tlsPlayFxExActive) {
        return FX_SpawnEffect_o(system, def, msecBegin, origin, axis,
                                dobjHandle, boneIndex, runnerSortOrder,
                                owner, markEntnum, offsetOrient);
    }

    bool hasMod = false;
    se::runtime_assets::FxModulation mod{};
    if (g_tlsPlayFxExActive) {
        hasMod = true;
        mod = g_tlsPlayFxExMod;
    } else if (def) {
        const char* defName = *reinterpret_cast<const char* const*>(def);
        if (defName && defName[0]) {
            hasMod = se::runtime_assets::GetFxTint(defName, mod);
        }
    }

    const void* effectiveDef = def;
    if (hasMod && def && std::isfinite(mod.speedScale) && mod.speedScale > 0.0f) {
        effectiveDef = GetOrCreateSpeedClonedFxDef(def, mod.speedScale);
    }

    const int handle = FX_SpawnEffect_o(system, effectiveDef, msecBegin, origin, axis,
                                        dobjHandle, boneIndex, runnerSortOrder,
                                        owner, markEntnum, offsetOrient);
    if (handle != 0 && hasMod && g_fxEffectFromHandleVerified && system) {
        void* fxEffect = kFX_EffectFromHandle(system, handle);
        if (fxEffect) {
            auto* fxBytes = reinterpret_cast<std::uint8_t*>(fxEffect);
            const float safeR = std::isfinite(mod.r) ? mod.r : 1.0f;
            const float safeG = std::isfinite(mod.g) ? mod.g : 1.0f;
            const float safeB = std::isfinite(mod.b) ? mod.b : 1.0f;
            const float safeA = std::isfinite(mod.alpha) ? mod.alpha : 1.0f;
            const float aScale = std::clamp(safeA, 0.0f, 1.0f);
            const auto r16 = static_cast<std::uint16_t>(std::clamp(std::lround(safeR * aScale * 255.0f), 0L, 255L));
            const auto g16 = static_cast<std::uint16_t>(std::clamp(std::lround(safeG * aScale * 255.0f), 0L, 255L));
            const auto b16 = static_cast<std::uint16_t>(std::clamp(std::lround(safeB * aScale * 255.0f), 0L, 255L));
            // Verified retail FxEffect lightingColor[3] at +0x12/+0x14/+0x16
            *reinterpret_cast<std::uint16_t*>(fxBytes + 0x12u) = r16;
            *reinterpret_cast<std::uint16_t*>(fxBytes + 0x14u) = g16;
            *reinterpret_cast<std::uint16_t*>(fxBytes + 0x16u) = b16;
        }
    }
    return handle;
}

// =========================================================================
// 4. Live WeaponVariantDef / WeaponDef Snapshot + Auto-Revert Table
// =========================================================================

struct LiveWeapFieldBackup {
    void* addr = nullptr;
    std::uint32_t origBits = 0u;
};

std::mutex g_liveWeapMutex;
std::vector<LiveWeapFieldBackup> g_liveWeapBackups;
std::deque<std::string> g_liveWeapDisplayStrings;

void BackupAndWrite32(void* addr, std::uint32_t newBits) {
    if (!addr) return;
    std::lock_guard<std::mutex> lock(g_liveWeapMutex);
    bool found = false;
    for (const auto& b : g_liveWeapBackups) {
        if (b.addr == addr) {
            found = true;
            break;
        }
    }
    if (!found) {
        LiveWeapFieldBackup b{};
        b.addr = addr;
        std::memcpy(&b.origBits, addr, 4u);
        g_liveWeapBackups.push_back(b);
    }
    std::memcpy(addr, &newBits, 4u);
}

void BackupAndWriteInt(void* addr, int val) {
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &val, 4u);
    BackupAndWrite32(addr, bits);
}

void BackupAndWriteFloat(void* addr, float val) {
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &val, 4u);
    BackupAndWrite32(addr, bits);
}

void BackupAndWritePtr(void* addr, const char* ptr) {
    std::uint32_t bits = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ptr));
    BackupAndWrite32(addr, bits);
}

const char* InternLiveDisplayString(const std::string& s) {
    std::lock_guard<std::mutex> lock(g_liveWeapMutex);
    g_liveWeapDisplayStrings.push_back(s);
    return g_liveWeapDisplayStrings.back().c_str();
}

void RevertAllLiveWeaponEdits() {
    std::lock_guard<std::mutex> lock(g_liveWeapMutex);
    for (auto it = g_liveWeapBackups.rbegin(); it != g_liveWeapBackups.rend(); ++it) {
        if (it->addr) {
            std::memcpy(it->addr, &it->origBits, 4u);
        }
    }
    g_liveWeapBackups.clear();
    g_liveWeapDisplayStrings.clear();
}

// Applies global flat WeaponVariantDef/WeaponDef overrides + sound alias overrides from a spec
void ApplyLiveWeaponDefOverrides(int weapIdx, const se::weapon_profiles::WeaponProfileSpec& spec) {
    if (weapIdx <= 0) return;
    WeaponVariantDef* wvd = BG_GetWeaponVariantDef(static_cast<unsigned int>(weapIdx));
    if (!wvd || !wvd->weapDef) return;

    auto* wvdBytes = reinterpret_cast<std::uint8_t*>(wvd);
    auto* wdBytes  = reinterpret_cast<std::uint8_t*>(wvd->weapDef);

    // Display name (+0x0C on WeaponVariantDef) + HUD cache update at *(char**)0x00C1C6DC + 36*weapIdx + 0x18
    if (spec.displayName.has_value() && !spec.displayName->empty()) {
        const char* interned = InternLiveDisplayString(*spec.displayName);
        BackupAndWritePtr(wvdBytes + 0x0Cu, interned);
        char* cgWeaps = *reinterpret_cast<char**>(kAddr_CgWeaponsArrayPtr);
        if (cgWeaps) {
            auto* slot = reinterpret_cast<std::uint8_t*>(cgWeaps) + static_cast<std::size_t>(weapIdx) * 36u;
            BackupAndWritePtr(slot + 0x18u, interned);
        }
    }

    if (spec.clipSize.has_value()) {
        BackupAndWriteInt(wvdBytes + 0x20u, *spec.clipSize);
    }
    if (spec.reloadTimeMs.has_value()) {
        BackupAndWriteInt(wvdBytes + 0x24u, *spec.reloadTimeMs);
    }
    if (spec.adsTimeMs.has_value()) {
        const int adsMs = *spec.adsTimeMs;
        BackupAndWriteInt(wvdBytes + 0x34u, adsMs);
        BackupAndWriteInt(wvdBytes + 0x38u, adsMs);
        // Update verified reciprocal floats fAdsTransInTimeInv (+0x7C) & fAdsTransOutTimeInv (+0x80)
        const float invIn = (adsMs > 0) ? (1.0f / static_cast<float>(adsMs)) : (1.0f / 300.0f);
        const float invOut = (adsMs > 0) ? (1.0f / static_cast<float>(adsMs)) : 0.002f;
        BackupAndWriteFloat(wvdBytes + 0x7Cu, invIn);
        BackupAndWriteFloat(wvdBytes + 0x80u, invOut);
    }

    if (spec.maxAmmo.has_value()) {
        BackupAndWriteInt(wdBytes + 0x344u, *spec.maxAmmo);
    }
    if (spec.damageFlat.has_value()) {
        BackupAndWriteInt(wdBytes + 0x35Cu, *spec.damageFlat);
    }
    if (spec.minDamage.has_value()) {
        BackupAndWriteInt(wdBytes + 0x7A0u, *spec.minDamage);
    }
    if (spec.fireTimeMs.has_value()) {
        BackupAndWriteInt(wdBytes + 0x3ACu, *spec.fireTimeMs);
    }

    // Bind fire/reload SoundAlias overrides via se::sound_override + hash table
    auto bindSoundField = [&](std::size_t wdOffset, const std::string& relAudioPath, bool is3d) {
        const char* alias = *reinterpret_cast<const char* const*>(wdBytes + wdOffset);
        if (alias && alias[0]) {
            if (se::sound_override::SetOverride(alias, relAudioPath, 1.0f, 1.0f, 1.0f, is3d)) {
                RegisterSoundAliasHash(alias);
            }
        }
    };

    if (spec.fireSoundPath.has_value() && !spec.fireSoundPath->empty()) {
        bindSoundField(0x98u, *spec.fireSoundPath, true);   // fireSound (3D)
        bindSoundField(0x9Cu, *spec.fireSoundPath, false);  // fireSoundPlayer (local/2D)
    }
    if (spec.reloadSoundPath.has_value() && !spec.reloadSoundPath->empty()) {
        bindSoundField(0xE8u, *spec.reloadSoundPath, true);  // reloadSound (3D)
        bindSoundField(0xECu, *spec.reloadSoundPath, false); // reloadSoundPlayer (local/2D)
    }
}

bool ApplyProfileComposition(int clientNum, const char* weaponName, const char* profileId) {
    if (!weaponName || !weaponName[0] || !profileId || !profileId[0]) return false;

    se::weapon_profiles::WeaponProfileSpec spec{};
    if (!se::weapon_profiles::GetProfile(profileId, spec)) {
        return false;
    }
    if (!se::weapon_profiles::ApplyPlayerProfile(clientNum, weaponName, profileId)) {
        return false;
    }

    const int weapIdx = BG_FindWeaponIndexForName(weaponName);
    if (weapIdx > 0) {
        const auto uIdx = static_cast<std::uint32_t>(weapIdx);
        if (spec.damageScale.has_value()) {
            se::gameplay::SetPlayerWeaponModProp(clientNum, uIdx, "damage", *spec.damageScale);
        }
        if (spec.fireRateScale.has_value()) {
            se::gameplay::SetPlayerWeaponModProp(clientNum, uIdx, "firerate", *spec.fireRateScale);
        }
        if (spec.reloadScale.has_value()) {
            se::gameplay::SetPlayerWeaponModProp(clientNum, uIdx, "reload", *spec.reloadScale);
        }
        if (spec.clipSizeScale.has_value()) {
            se::gameplay::SetPlayerWeaponModProp(clientNum, uIdx, "clipsize", *spec.clipSizeScale);
        }
        if (spec.maxAmmoScale.has_value()) {
            se::gameplay::SetPlayerWeaponModProp(clientNum, uIdx, "maxammo", *spec.maxAmmoScale);
        }
        if (spec.spreadScale.has_value()) {
            se::gameplay::SetPlayerWeaponModProp(clientNum, uIdx, "spread", *spec.spreadScale);
        }
        if (spec.recoilScale.has_value()) {
            se::gameplay::SetPlayerWeaponModProp(clientNum, uIdx, "recoil", *spec.recoilScale);
        }
        if (spec.moveSpeedScale.has_value()) {
            se::gameplay::SetPlayerWeaponModProp(clientNum, uIdx, "movespeed", *spec.moveSpeedScale);
        }
        if (spec.camoPath.has_value() && !spec.camoPath->empty()) {
            se::gameplay::SetPlayerWeaponCamo(clientNum, uIdx, *spec.camoPath);
        }

        ApplyLiveWeaponDefOverrides(weapIdx, spec);
    }

    // Apply viewmodel hideTags & attachModels for local player (client 0)
    if (clientNum == 0) {
        for (const auto& tag : spec.hideTags) {
            se::gameplay::HideViewmodelPart(tag);
        }
        const float zero3[3]{0.0f, 0.0f, 0.0f};
        for (const auto& [tag, model] : spec.attachModels) {
            se::gameplay::AttachViewmodelModel(model, tag, zero3, zero3);
        }
    }

    return true;
}

bool ClearProfileComposition(int clientNum, const char* weaponName) {
    if (!weaponName || !weaponName[0]) return false;

    se::weapon_profiles::WeaponProfileSpec prevSpec{};
    const bool hadSpec = se::weapon_profiles::GetPlayerProfileSpec(clientNum, weaponName, prevSpec);
    const bool cleared = se::weapon_profiles::ClearPlayerProfile(clientNum, weaponName);

    const int weapIdx = BG_FindWeaponIndexForName(weaponName);
    if (weapIdx > 0) {
        const auto uIdx = static_cast<std::uint32_t>(weapIdx);
        se::gameplay::ClearPlayerWeaponMod(clientNum, uIdx);
        se::gameplay::ClearPlayerWeaponCamo(clientNum, uIdx);
    }

    if (hadSpec && clientNum == 0) {
        for (const auto& tag : prevSpec.hideTags) {
            se::gameplay::ShowViewmodelPart(tag);
        }
        for (const auto& [tag, model] : prevSpec.attachModels) {
            se::gameplay::DetachViewmodelModel(model);
        }
    }
    return cleared;
}

// =========================================================================
// 5. D3D9 TrueType Font Overlay Queue & Renderer
// =========================================================================

struct FontTextOverlayItem {
    std::string id;
    std::string fontId;
    std::string text;
    float x = 0.0f;
    float y = 0.0f;
    float scale = 1.0f;
    std::uint32_t colorArgb = 0xFFFFFFFFu;
};

struct CachedFontTexture {
    IDirect3DTexture9* tex = nullptr;
    std::uint64_t generation = 0u;
    int width = 0;
    int height = 0;
};

struct FontQuadVertex {
    float x, y, z, rhw;
    DWORD color;
    float u, v;
};
constexpr DWORD kFontQuadFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

std::mutex g_fontDrawMutex;
std::unordered_map<std::string, FontTextOverlayItem> g_fontDrawItems;
std::atomic<bool> g_hasActiveFontDraws{false};
std::atomic<bool> g_pendingFontGpuPurge{false};
std::atomic<bool> g_pendingFullFontGpuReset{false};

std::mutex g_fontGpuMutex;
IDirect3DDevice9* g_fontBoundDev = nullptr;
IDirect3DStateBlock9* g_fontStateBlock = nullptr;
std::unordered_map<std::string, CachedFontTexture> g_fontTextures;

void ReleaseFontGpuResourcesLocked() {
    for (auto& [k, v] : g_fontTextures) {
        if (v.tex) {
            v.tex->Release();
            v.tex = nullptr;
        }
    }
    g_fontTextures.clear();
    if (g_fontStateBlock) {
        g_fontStateBlock->Release();
        g_fontStateBlock = nullptr;
    }
    g_fontBoundDev = nullptr;
}

IDirect3DTexture9* EnsureFontTextureLocked(IDirect3DDevice9* dev,
                                           const se::runtime_assets::LoadedFontAtlas& atlas) {
    auto it = g_fontTextures.find(atlas.fontId);
    if (it != g_fontTextures.end() && it->second.tex && it->second.generation == atlas.generation) {
        return it->second.tex;
    }
    if (it != g_fontTextures.end() && it->second.tex) {
        it->second.tex->Release();
        it->second.tex = nullptr;
    }
    if (atlas.atlasWidth <= 0 || atlas.atlasHeight <= 0 ||
        atlas.rgbaPixels.size() < static_cast<std::size_t>(atlas.atlasWidth) *
                                  static_cast<std::size_t>(atlas.atlasHeight) * 4u) {
        return nullptr;
    }

    IDirect3DTexture9* tex = nullptr;
    bool isDynamic = true;
    // D3DPOOL_DEFAULT with D3DUSAGE_DYNAMIC works on both D3D9 and D3D9Ex.
    HRESULT hr = dev->CreateTexture(
        static_cast<UINT>(atlas.atlasWidth),
        static_cast<UINT>(atlas.atlasHeight),
        1u,
        D3DUSAGE_DYNAMIC,
        D3DFMT_A8R8G8B8,
        D3DPOOL_DEFAULT,
        &tex,
        nullptr);
    if (FAILED(hr) || !tex) {
        isDynamic = false;
        hr = dev->CreateTexture(
            static_cast<UINT>(atlas.atlasWidth),
            static_cast<UINT>(atlas.atlasHeight),
            1u,
            0u,
            D3DFMT_A8R8G8B8,
            D3DPOOL_MANAGED,
            &tex,
            nullptr);
        if (FAILED(hr) || !tex) {
            return nullptr;
        }
    }

    const std::size_t rowBytes = static_cast<std::size_t>(atlas.atlasWidth) * 4u;
    const DWORD lockFlags = isDynamic ? D3DLOCK_DISCARD : 0u;
    D3DLOCKED_RECT locked{};
    if (SUCCEEDED(tex->LockRect(0u, &locked, nullptr, lockFlags))) {
        if (locked.pBits == nullptr || locked.Pitch < static_cast<INT>(rowBytes)) {
            tex->UnlockRect(0u);
            tex->Release();
            return nullptr;
        }
        auto* dst = static_cast<std::uint8_t*>(locked.pBits);
        const auto* src = atlas.rgbaPixels.data();
        for (int row = 0; row < atlas.atlasHeight; ++row) {
            std::memcpy(dst + static_cast<std::size_t>(row) * static_cast<std::size_t>(locked.Pitch),
                        src + static_cast<std::size_t>(row) * rowBytes,
                        rowBytes);
        }
        tex->UnlockRect(0u);
    } else {
        tex->Release();
        return nullptr;
    }

    CachedFontTexture rec{};
    rec.tex = tex;
    rec.generation = atlas.generation;
    rec.width = atlas.atlasWidth;
    rec.height = atlas.atlasHeight;
    g_fontTextures[atlas.fontId] = rec;
    return tex;
}

// =========================================================================
// 6. GSC / CSC Builtins: SoundAlias Overrides
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OverrideSoundAlias() {
    SE_EnsureSandboxRootConfigured();
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* alias = ReadStringParamSafe(0u, Inst);
    const char* relPath = ReadStringParamSafe(1u, Inst);
    if (!alias || !alias[0] || !relPath || !relPath[0]) {
        se::vm::AddBool(false, Inst);
        return;
    }
    float vol = 1.0f;
    float pitchMin = 1.0f;
    float pitchMax = 1.0f;
    float minDist = se::sound_override::kDefaultMinDist;
    float maxDist = se::sound_override::kDefaultMaxDist;
    if (!ReadOptionalFiniteFloatParam(2u, Inst, 1.0f, vol) ||
        !ReadOptionalFiniteFloatParam(3u, Inst, 1.0f, pitchMin) ||
        !ReadOptionalFiniteFloatParam(4u, Inst, pitchMin, pitchMax) ||
        !ReadOptionalFiniteFloatParam(6u, Inst, se::sound_override::kDefaultMinDist, minDist) ||
        !ReadOptionalFiniteFloatParam(7u, Inst, se::sound_override::kDefaultMaxDist, maxDist)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const bool is3d = ReadIntParam(5u, Inst, 1) != 0;

    std::string reason;
    const bool ok = se::sound_override::SetOverride(
        alias, relPath, vol, pitchMin, pitchMax, is3d, minDist, maxDist, &reason);
    if (ok) {
        RegisterSoundAliasHash(alias);
    } else {
        se::log::Warn("assets_v3", "SE_OverrideSoundAlias rejected '%s' -> '%s': %s",
                      alias, relPath, reason.c_str());
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearSoundAliasOverride() {
    if (se::vm::GetNumParam(Inst) < 1u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* alias = ReadStringParamSafe(0u, Inst);
    const bool ok = (alias && alias[0]) ? se::sound_override::ClearOverride(alias) : false;
    if (ok) {
        UnregisterSoundAliasHash(alias);
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearAllSoundAliasOverrides() {
    se::sound_override::ClearAll();
    ClearAllSoundAliasHashes();
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_HasSoundAliasOverride() {
    if (se::vm::GetNumParam(Inst) < 1u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* alias = ReadStringParamSafe(0u, Inst);
    se::vm::AddBool((alias && alias[0]) ? se::sound_override::HasOverride(alias) : false, Inst);
}

// =========================================================================
// 7. GSC / CSC Builtins: Weapon Profiles & Overrides
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LoadWeaponOverride() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(Inst) < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* targetName = ReadStringParamSafe(0u, Inst);
    const char* relJsonPath = ReadStringParamSafe(1u, Inst);
    if (!targetName || !targetName[0] || !relJsonPath || !relJsonPath[0]) {
        se::vm::AddBool(false, Inst);
        return;
    }

    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relJsonPath, kJsonExts, absPath, &reason)) {
        se::log::Warn("assets_v3", "SE_LoadWeaponOverride rejected '%s': %s", relJsonPath, reason.c_str());
        se::vm::AddBool(false, Inst);
        return;
    }

    std::vector<std::uint8_t> bytes;
    if (!ReadFileBytes(absPath, bytes)) {
        se::vm::AddBool(false, Inst);
        return;
    }

    se::weapon_profiles::WeaponProfileSpec spec{};
    std::string parseErr;
    if (!se::weapon_profiles::ParseWeaponOverrideJson(
            std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()),
            spec, &parseErr)) {
        se::log::Warn("assets_v3", "SE_LoadWeaponOverride parse failed '%s': %s",
                      relJsonPath, parseErr.c_str());
        se::vm::AddBool(false, Inst);
        return;
    }

    std::string createErr;
    if (!se::weapon_profiles::CreateProfile(targetName, spec, &createErr)) {
        se::log::Warn("assets_v3", "SE_LoadWeaponOverride create failed '%s': %s",
                      targetName, createErr.c_str());
        se::vm::AddBool(false, Inst);
        return;
    }

    // If targetName matches a loaded weapon, immediately apply live WeaponDef/WeaponVariantDef edits
    const int weapIdx = BG_FindWeaponIndexForName(targetName);
    if (weapIdx > 0) {
        ApplyLiveWeaponDefOverrides(weapIdx, spec);
    }

    se::vm::AddBool(true, Inst);
}

bool ParseScriptObjectToSpec(scriptInstance_t inst, unsigned int objId,
                             se::weapon_profiles::WeaponProfileSpec& outSpec) {
    std::vector<se::vm::ChildVarEntry> children;
    if (!se::vm::ReadArrayOrStructChildren(inst, objId, children)) {
        return false;
    }

    auto readNum = [](const se::vm::ChildVarEntry& ch, float& outF) -> bool {
        if (ch.valueType == se::vm::kVarFloat) {
            if (!std::isfinite(ch.u.floatValue)) return false;
            outF = ch.u.floatValue;
            return true;
        }
        if (ch.valueType == se::vm::kVarInteger) {
            outF = static_cast<float>(ch.u.intValue);
            return true;
        }
        return false;
    };

    auto readStr = [&](const se::vm::ChildVarEntry& ch, std::string& outS) -> bool {
        if (ch.valueType == se::vm::kVarString || ch.valueType == se::vm::kVarIString) {
            const char* s = se::vm::SL_ConvertToString(ch.u.stringValue, inst);
            if (s) { outS = s; return true; }
        }
        return false;
    };

    for (const auto& ch : children) {
        if (!ch.isStringKey) continue;
        std::string key;
        key.reserve(ch.stringKey.size());
        for (unsigned char c : ch.stringKey) {
            key.push_back(static_cast<char>(std::tolower(c)));
        }

        float num = 0.0f;
        std::string str;
        if ((key == "displayname" || key == "display_name") && readStr(ch, str)) {
            outSpec.displayName = std::move(str);
        } else if ((key == "damagescale" || key == "damage_scale") && readNum(ch, num)) {
            outSpec.damageScale = num;
        } else if ((key == "damageflat" || key == "damage_flat" || key == "damage") && readNum(ch, num)) {
            outSpec.damageFlat = SafeRoundFloatToInt(num, 0);
        } else if ((key == "mindamage" || key == "min_damage") && readNum(ch, num)) {
            outSpec.minDamage = SafeRoundFloatToInt(num, 0);
        } else if ((key == "fireratescale" || key == "fire_rate_scale") && readNum(ch, num)) {
            outSpec.fireRateScale = num;
        } else if ((key == "firetimems" || key == "fire_time_ms" || key == "firetime") && readNum(ch, num)) {
            outSpec.fireTimeMs = SafeRoundFloatToInt(num, 0);
        } else if ((key == "reloadscale" || key == "reload_scale") && readNum(ch, num)) {
            outSpec.reloadScale = num;
        } else if ((key == "reloadtimems" || key == "reload_time_ms" || key == "reloadtime") && readNum(ch, num)) {
            outSpec.reloadTimeMs = SafeRoundFloatToInt(num, 0);
        } else if ((key == "adstimems" || key == "ads_time_ms" || key == "adstime") && readNum(ch, num)) {
            outSpec.adsTimeMs = SafeRoundFloatToInt(num, 0);
        } else if ((key == "clipsizescale" || key == "clip_size_scale") && readNum(ch, num)) {
            outSpec.clipSizeScale = num;
        } else if ((key == "clipsize" || key == "clip_size") && readNum(ch, num)) {
            outSpec.clipSize = SafeRoundFloatToInt(num, 0);
        } else if ((key == "maxammoscale" || key == "max_ammo_scale") && readNum(ch, num)) {
            outSpec.maxAmmoScale = num;
        } else if ((key == "maxammo" || key == "max_ammo") && readNum(ch, num)) {
            outSpec.maxAmmo = SafeRoundFloatToInt(num, 0);
        } else if ((key == "spreadscale" || key == "spread_scale") && readNum(ch, num)) {
            outSpec.spreadScale = num;
        } else if ((key == "recoilscale" || key == "recoil_scale") && readNum(ch, num)) {
            outSpec.recoilScale = num;
        } else if ((key == "movespeedscale" || key == "move_speed_scale") && readNum(ch, num)) {
            outSpec.moveSpeedScale = num;
        } else if ((key == "camopath" || key == "camo_path" || key == "camo") && readStr(ch, str)) {
            outSpec.camoPath = std::move(str);
        } else if ((key == "firesoundpath" || key == "fire_sound_path" || key == "firesound") && readStr(ch, str)) {
            outSpec.fireSoundPath = std::move(str);
        } else if ((key == "reloadsoundpath" || key == "reload_sound_path" || key == "reloadsound") && readStr(ch, str)) {
            outSpec.reloadSoundPath = std::move(str);
        }
    }
    return true;
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_CreateWeaponProfile() {
    if (se::vm::GetNumParam(Inst) < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* profileId = ReadStringParamSafe(0u, Inst);
    if (!profileId || !profileId[0]) {
        se::vm::AddBool(false, Inst);
        return;
    }

    se::weapon_profiles::WeaponProfileSpec spec{};
    const int argType = se::vm::GetType(1u, Inst);
    if (argType == se::vm::kVarString || argType == se::vm::kVarIString) {
        const char* jsonStr = se::vm::GetString(1u, Inst);
        std::string err;
        if (!jsonStr || !se::weapon_profiles::ParseWeaponOverrideJson(jsonStr, spec, &err)) {
            se::log::Warn("assets_v3", "SE_CreateWeaponProfile JSON failed '%s': %s",
                          profileId, err.c_str());
            se::vm::AddBool(false, Inst);
            return;
        }
    } else if (argType == se::vm::kVarPointer) {
        const unsigned int objId = se::vm::GetObject(1u, Inst);
        const unsigned int objType = se::vm::GetObjectType(Inst, objId);
        if (objType != se::vm::kObjTypeArray && objType != se::vm::kObjTypeStruct &&
            objType != se::vm::kObjTypeObject) {
            se::vm::AddBool(false, Inst);
            return;
        }
        if (!ParseScriptObjectToSpec(Inst, objId, spec)) {
            se::vm::AddBool(false, Inst);
            return;
        }
    } else {
        se::vm::AddBool(false, Inst);
        return;
    }

    std::string err;
    const bool ok = se::weapon_profiles::CreateProfile(profileId, spec, &err);
    if (!ok) {
        se::log::Warn("assets_v3", "SE_CreateWeaponProfile failed '%s': %s", profileId, err.c_str());
    }
    se::vm::AddBool(ok, Inst);
}

void __cdecl PlayerCmd_SE_ApplyWeaponProfile(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2u) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int clientNum = static_cast<int>(static_cast<unsigned char>(ent->client->ps.clientNum));
    const char* weaponName = ReadStringParamSafe(0u, SCRIPTINSTANCE_SERVER);
    const char* profileId = ReadStringParamSafe(1u, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(ApplyProfileComposition(clientNum, weaponName, profileId), SCRIPTINSTANCE_SERVER);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ApplyWeaponProfile() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    if (argc >= 3u) {
        const int clientNum = ResolveClientNumArg(0u, Inst);
        const char* weaponName = ReadStringParamSafe(1u, Inst);
        const char* profileId = ReadStringParamSafe(2u, Inst);
        se::vm::AddBool(ApplyProfileComposition(clientNum, weaponName, profileId), Inst);
    } else {
        const char* weaponName = ReadStringParamSafe(0u, Inst);
        const char* profileId = ReadStringParamSafe(1u, Inst);
        se::vm::AddBool(ApplyProfileComposition(0, weaponName, profileId), Inst);
    }
}

void __cdecl PlayerCmd_SE_ClearWeaponProfile(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1u) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int clientNum = static_cast<int>(static_cast<unsigned char>(ent->client->ps.clientNum));
    const char* weaponName = ReadStringParamSafe(0u, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(ClearProfileComposition(clientNum, weaponName), SCRIPTINSTANCE_SERVER);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearWeaponProfile() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 1u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    if (argc >= 2u) {
        const int clientNum = ResolveClientNumArg(0u, Inst);
        const char* weaponName = ReadStringParamSafe(1u, Inst);
        se::vm::AddBool(ClearProfileComposition(clientNum, weaponName), Inst);
    } else {
        const char* weaponName = ReadStringParamSafe(0u, Inst);
        se::vm::AddBool(ClearProfileComposition(0, weaponName), Inst);
    }
}

void __cdecl PlayerCmd_SE_GetWeaponProfile(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1u) {
        se::vm::AddString("", SCRIPTINSTANCE_SERVER);
        return;
    }
    const int clientNum = static_cast<int>(static_cast<unsigned char>(ent->client->ps.clientNum));
    const char* weaponName = ReadStringParamSafe(0u, SCRIPTINSTANCE_SERVER);
    const std::string id = (weaponName && weaponName[0])
        ? se::weapon_profiles::GetPlayerProfileId(clientNum, weaponName)
        : std::string{};
    se::vm::AddString(id.c_str(), SCRIPTINSTANCE_SERVER);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetWeaponProfile() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 1u) {
        se::vm::AddString("", Inst);
        return;
    }
    int clientNum = 0;
    const char* weaponName = nullptr;
    if (argc >= 2u) {
        clientNum = ResolveClientNumArg(0u, Inst);
        weaponName = ReadStringParamSafe(1u, Inst);
    } else {
        weaponName = ReadStringParamSafe(0u, Inst);
    }
    const std::string id = (clientNum >= 0 && weaponName && weaponName[0])
        ? se::weapon_profiles::GetPlayerProfileId(clientNum, weaponName)
        : std::string{};
    se::vm::AddString(id.c_str(), Inst);
}

// =========================================================================
// 8. GSC / CSC Builtins: LocalizedStrings & StringTables
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetLocalizedString() {
    if (se::vm::GetNumParam(Inst) < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* key = ReadStringParamSafe(0u, Inst);
    const char* val = ReadStringParamSafe(1u, Inst);
    if (!key || !key[0] || !val) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::vm::AddBool(se::runtime_assets::SetLocalizedString(key, val), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearLocalizedString() {
    if (se::vm::GetNumParam(Inst) < 1u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* key = ReadStringParamSafe(0u, Inst);
    se::vm::AddBool((key && key[0]) ? se::runtime_assets::ClearLocalizedString(key) : false, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LoadLocalizedFile() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(Inst) < 1u) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* relPath = ReadStringParamSafe(0u, Inst);
    if (!relPath || !relPath[0]) {
        se::vm::AddInt(0, Inst);
        return;
    }
    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, kLocExts, absPath, &reason)) {
        se::log::Warn("assets_v3", "SE_LoadLocalizedFile rejected '%s': %s", relPath, reason.c_str());
        se::vm::AddInt(0, Inst);
        return;
    }
    std::vector<std::uint8_t> bytes;
    if (!ReadFileBytes(absPath, bytes)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    std::size_t loadedCount = 0u;
    se::runtime_assets::LoadLocalizedText(
        std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()),
        &loadedCount);
    se::vm::AddInt(static_cast<int>(loadedCount), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LoadStringTable() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(Inst) < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* virtualName = ReadStringParamSafe(0u, Inst);
    const char* relCsvPath = ReadStringParamSafe(1u, Inst);
    if (!virtualName || !virtualName[0] || !relCsvPath || !relCsvPath[0]) {
        se::vm::AddBool(false, Inst);
        return;
    }
    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relCsvPath, kCsvExts, absPath, &reason)) {
        se::log::Warn("assets_v3", "SE_LoadStringTable rejected '%s': %s", relCsvPath, reason.c_str());
        se::vm::AddBool(false, Inst);
        return;
    }
    std::vector<std::uint8_t> bytes;
    if (!ReadFileBytes(absPath, bytes)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    std::string err;
    const bool ok = se::runtime_assets::LoadStringTableCsv(
        virtualName,
        std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()),
        &err);
    if (!ok) {
        se::log::Warn("assets_v3", "SE_LoadStringTable parse failed '%s': %s", virtualName, err.c_str());
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UnloadStringTable() {
    if (se::vm::GetNumParam(Inst) < 1u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* virtualName = ReadStringParamSafe(0u, Inst);
    se::vm::AddBool((virtualName && virtualName[0]) ? se::runtime_assets::UnloadStringTable(virtualName) : false, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_TableLookup() {
    if (se::vm::GetNumParam(Inst) < 4u) {
        se::vm::AddString("", Inst);
        return;
    }
    const char* tableName = ReadStringParamSafe(0u, Inst);
    const int searchCol = ReadIntParam(1u, Inst, -1);
    const char* searchVal = ReadStringParamSafe(2u, Inst);
    const int returnCol = ReadIntParam(3u, Inst, -1);
    if (!tableName || !tableName[0] || !searchVal || searchCol < 0 || returnCol < 0) {
        se::vm::AddString("", Inst);
        return;
    }

    // Check virtual runtime StringTables first
    if (se::runtime_assets::LookupStringTable(tableName) != nullptr) {
        const std::string res = se::runtime_assets::TableLookup(tableName, searchCol, searchVal, returnCol);
        se::vm::AddString(res.c_str(), Inst);
        return;
    }

    // Fall back to retail FastFile StringTable lookup
    if (StringTable_GetAsset_FastFile_o && g_stringTableLookupVerified) {
        const void* tbl = nullptr;
        StringTable_GetAsset_FastFile_o(tableName, &tbl);
        if (tbl) {
            const char* res = kStringTable_Lookup(tbl, searchCol, searchVal, returnCol);
            se::vm::AddString(res ? res : "", Inst);
            return;
        }
    }
    se::vm::AddString("", Inst);
}

// =========================================================================
// 9. GSC / CSC Builtins: FX Modulation & SE_PlayFxEx
// =========================================================================

void BuildOrthonormalAxis(const float* forwardIn, const float* upIn, float outAxis[3][3]) {
    auto normalize3 = [](float v[3]) -> bool {
        const float lenSq = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        if (lenSq < 1e-8f) return false;
        const float inv = 1.0f / std::sqrt(lenSq);
        v[0] *= inv;
        v[1] *= inv;
        v[2] *= inv;
        return true;
    };
    auto cross3 = [](const float a[3], const float b[3], float out[3]) {
        out[0] = a[1] * b[2] - a[2] * b[1];
        out[1] = a[2] * b[0] - a[0] * b[2];
        out[2] = a[0] * b[1] - a[1] * b[0];
    };

    float fwd[3] = {1.0f, 0.0f, 0.0f};
    if (forwardIn) {
        fwd[0] = forwardIn[0]; fwd[1] = forwardIn[1]; fwd[2] = forwardIn[2];
        if (!normalize3(fwd)) { fwd[0] = 1.0f; fwd[1] = 0.0f; fwd[2] = 0.0f; }
    }

    float up[3] = {0.0f, 0.0f, 1.0f};
    if (upIn) {
        up[0] = upIn[0]; up[1] = upIn[1]; up[2] = upIn[2];
        if (!normalize3(up)) { up[0] = 0.0f; up[1] = 0.0f; up[2] = 1.0f; }
    }

    float left[3]{};
    cross3(up, fwd, left);
    if (!normalize3(left)) {
        const float altUp[3] = {0.0f, 1.0f, 0.0f};
        cross3(altUp, fwd, left);
        normalize3(left);
    }
    cross3(fwd, left, up);
    normalize3(up);

    for (int i = 0; i < 3; ++i) {
        outAxis[0][i] = fwd[i];
        outAxis[1][i] = left[i];
        outAxis[2][i] = up[i];
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_PlayFxEx() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 2u || !g_fxPlayOrientedVerified || !g_dbFindAssetVerified) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* fxName = ReadStringParamSafe(0u, Inst);
    if (!fxName || !fxName[0] || se::vm::GetType(1u, Inst) != se::vm::kVarVector) {
        se::vm::AddInt(0, Inst);
        return;
    }

    float origin[3]{};
    se::vm::GetVector(1u, origin, Inst);
    if (!IsFiniteVec3(origin)) {
        se::vm::AddInt(0, Inst);
        return;
    }

    float forward[3]{1.0f, 0.0f, 0.0f};
    bool hasForward = false;
    if (argc >= 3u && se::vm::GetType(2u, Inst) == se::vm::kVarVector) {
        se::vm::GetVector(2u, forward, Inst);
        if (!IsFiniteVec3(forward)) {
            se::vm::AddInt(0, Inst);
            return;
        }
        hasForward = true;
    }

    float up[3]{0.0f, 0.0f, 1.0f};
    bool hasUp = false;
    if (argc >= 4u && se::vm::GetType(3u, Inst) == se::vm::kVarVector) {
        se::vm::GetVector(3u, up, Inst);
        if (!IsFiniteVec3(up)) {
            se::vm::AddInt(0, Inst);
            return;
        }
        hasUp = true;
    }

    se::runtime_assets::FxModulation mod{};
    if (argc >= 5u && se::vm::GetType(4u, Inst) == se::vm::kVarVector) {
        float rgb[3]{1.0f, 1.0f, 1.0f};
        se::vm::GetVector(4u, rgb, Inst);
        if (!IsFiniteVec3(rgb)) {
            se::vm::AddInt(0, Inst);
            return;
        }
        mod.r = std::clamp(rgb[0], 0.0f, 4.0f);
        mod.g = std::clamp(rgb[1], 0.0f, 4.0f);
        mod.b = std::clamp(rgb[2], 0.0f, 4.0f);
    }

    float alpha = 1.0f;
    float sizeScale = 1.0f;
    float speedScale = 1.0f;
    if (!ReadOptionalFiniteFloatParam(5u, Inst, 1.0f, alpha) ||
        !ReadOptionalFiniteFloatParam(6u, Inst, 1.0f, sizeScale) ||
        !ReadOptionalFiniteFloatParam(7u, Inst, 1.0f, speedScale)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    mod.alpha = std::clamp(alpha, 0.0f, 4.0f);
    mod.sizeScale = std::clamp(sizeScale, 0.05f, 20.0f);
    mod.speedScale = std::clamp(speedScale, 0.05f, 20.0f);

    const void* fxDef = kDB_FindXAssetHeader(kAssetTypeFx, fxName, false, -1);
    if (!fxDef) {
        se::vm::AddInt(0, Inst);
        return;
    }

    float axis[3][3]{};
    BuildOrthonormalAxis(hasForward ? forward : nullptr, hasUp ? up : nullptr, axis);
    const int startMsec = *reinterpret_cast<const int*>(kAddr_LevelTime);

    struct TlsFxGuard {
        TlsFxGuard(const se::runtime_assets::FxModulation& m) {
            g_tlsPlayFxExMod = m;
            g_tlsPlayFxExActive = true;
        }
        ~TlsFxGuard() {
            g_tlsPlayFxExActive = false;
        }
    } guard(mod);

    const int handle = kFX_PlayOrientedEffect(0, fxDef, startMsec, origin, axis);
    se::vm::AddInt(handle, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetFxTint() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 2u || se::vm::GetType(1u, Inst) != se::vm::kVarVector) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* fxName = ReadStringParamSafe(0u, Inst);
    if (!fxName || !fxName[0]) {
        se::vm::AddBool(false, Inst);
        return;
    }
    float rgb[3]{1.0f, 1.0f, 1.0f};
    se::vm::GetVector(1u, rgb, Inst);
    float alpha = 1.0f;
    float sizeScale = 1.0f;
    float speedScale = 1.0f;
    if (!IsFiniteVec3(rgb) ||
        !ReadOptionalFiniteFloatParam(2u, Inst, 1.0f, alpha) ||
        !ReadOptionalFiniteFloatParam(3u, Inst, 1.0f, sizeScale) ||
        !ReadOptionalFiniteFloatParam(4u, Inst, 1.0f, speedScale)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::vm::AddBool(se::runtime_assets::SetFxTint(fxName, rgb, alpha, sizeScale, speedScale), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearFxTint() {
    if (se::vm::GetNumParam(Inst) < 1u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* fxName = ReadStringParamSafe(0u, Inst);
    se::vm::AddBool((fxName && fxName[0]) ? se::runtime_assets::ClearFxTint(fxName) : false, Inst);
}

// =========================================================================
// 10. GSC / CSC Builtins: TrueType Fonts & Screen-Space Font Text Overlays
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LoadFont() {
    SE_EnsureSandboxRootConfigured();
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* fontId = ReadStringParamSafe(0u, Inst);
    const char* relTtfPath = ReadStringParamSafe(1u, Inst);
    if (!fontId || !fontId[0] || !relTtfPath || !relTtfPath[0]) {
        se::vm::AddBool(false, Inst);
        return;
    }
    float pixelSize = 24.0f;
    if (!ReadOptionalFiniteFloatParam(2u, Inst, 24.0f, pixelSize)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    auto preset = se::runtime_assets::FontGlyphPreset::Ascii;
    if (argc >= 4u) {
        const int pType = se::vm::GetType(3u, Inst);
        if (pType == se::vm::kVarString || pType == se::vm::kVarIString) {
            const char* p = se::vm::GetString(3u, Inst);
            if (p && (std::strcmp(p, "latin") == 0 || std::strcmp(p, "extended") == 0 || std::strcmp(p, "extended_latin") == 0)) {
                preset = se::runtime_assets::FontGlyphPreset::ExtendedLatin;
            }
        } else if (ReadIntParam(3u, Inst, 0) != 0) {
            preset = se::runtime_assets::FontGlyphPreset::ExtendedLatin;
        }
    }

    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relTtfPath, kFontExts, absPath, &reason)) {
        se::log::Warn("assets_v3", "SE_LoadFont rejected '%s': %s", relTtfPath, reason.c_str());
        se::vm::AddBool(false, Inst);
        return;
    }
    std::vector<std::uint8_t> bytes;
    if (!ReadFileBytes(absPath, bytes)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    std::string err;
    const bool ok = se::runtime_assets::LoadFontFromMemory(
        fontId, bytes.data(), bytes.size(), pixelSize, preset, &err);
    if (!ok) {
        se::log::Warn("assets_v3", "SE_LoadFont bake failed '%s': %s", fontId, err.c_str());
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UnloadFont() {
    if (se::vm::GetNumParam(Inst) < 1u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* fontId = ReadStringParamSafe(0u, Inst);
    const bool ok = (fontId && fontId[0]) ? se::runtime_assets::UnloadFont(fontId) : false;
    if (ok) {
        g_pendingFontGpuPurge.store(true, std::memory_order_release);
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_HasFont() {
    if (se::vm::GetNumParam(Inst) < 1u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* fontId = ReadStringParamSafe(0u, Inst);
    se::vm::AddBool((fontId && fontId[0]) ? se::runtime_assets::HasFont(fontId) : false, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_DrawFontText() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 5u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const char* id = ReadStringParamSafe(0u, Inst);
    const char* fontId = ReadStringParamSafe(1u, Inst);
    const int textType = se::vm::GetType(2u, Inst);
    const char* text = nullptr;
    if (textType == se::vm::kVarString || textType == se::vm::kVarIString) {
        text = se::vm::GetString(2u, Inst);
    } else if (textType != se::vm::kVarUndefined) {
        se::vm::AddBool(false, Inst);
        return;
    }
    if (!id || !id[0] || !fontId || !fontId[0]) {
        se::vm::AddBool(false, Inst);
        return;
    }

    if (!text || !text[0]) {
        std::lock_guard<std::mutex> lock(g_fontDrawMutex);
        g_fontDrawItems.erase(id);
        g_hasActiveFontDraws.store(!g_fontDrawItems.empty(), std::memory_order_release);
        se::vm::AddBool(true, Inst);
        return;
    }

    if (!se::runtime_assets::HasFont(fontId)) {
        se::vm::AddBool(false, Inst);
        return;
    }

    float x = 0.0f;
    float y = 0.0f;
    float scale = 1.0f;
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float a = 1.0f;
    if (!TryReadFiniteFloatParam(3u, Inst, x) ||
        !TryReadFiniteFloatParam(4u, Inst, y) ||
        !ReadOptionalFiniteFloatParam(5u, Inst, 1.0f, scale) ||
        !ReadOptionalFiniteFloatParam(6u, Inst, 1.0f, r) ||
        !ReadOptionalFiniteFloatParam(7u, Inst, 1.0f, g) ||
        !ReadOptionalFiniteFloatParam(8u, Inst, 1.0f, b) ||
        !ReadOptionalFiniteFloatParam(9u, Inst, 1.0f, a)) {
        se::vm::AddBool(false, Inst);
        return;
    }

    FontTextOverlayItem item{};
    item.id = id;
    item.fontId = fontId;
    item.text = text;
    item.x = x;
    item.y = y;
    item.scale = std::clamp(scale, 0.1f, 16.0f);
    const float cr = std::clamp(r, 0.0f, 1.0f);
    const float cg = std::clamp(g, 0.0f, 1.0f);
    const float cb = std::clamp(b, 0.0f, 1.0f);
    const float ca = std::clamp(a, 0.0f, 1.0f);
    item.colorArgb = static_cast<std::uint32_t>(D3DCOLOR_ARGB(
        static_cast<int>(ca * 255.0f),
        static_cast<int>(cr * 255.0f),
        static_cast<int>(cg * 255.0f),
        static_cast<int>(cb * 255.0f)));

    std::lock_guard<std::mutex> lock(g_fontDrawMutex);
    if (g_fontDrawItems.find(item.id) == g_fontDrawItems.end() && g_fontDrawItems.size() >= 256u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    g_fontDrawItems[item.id] = std::move(item);
    g_hasActiveFontDraws.store(true, std::memory_order_release);
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearFontText() {
    if (se::vm::GetNumParam(Inst) < 1u) {
        std::lock_guard<std::mutex> lock(g_fontDrawMutex);
        g_fontDrawItems.clear();
        g_hasActiveFontDraws.store(false, std::memory_order_release);
        se::vm::AddBool(true, Inst);
        return;
    }
    const char* id = ReadStringParamSafe(0u, Inst);
    std::lock_guard<std::mutex> lock(g_fontDrawMutex);
    const bool removed = (id && id[0]) ? (g_fontDrawItems.erase(id) > 0u) : false;
    g_hasActiveFontDraws.store(!g_fontDrawItems.empty(), std::memory_order_release);
    se::vm::AddBool(removed, Inst);
}

} // namespace

// =========================================================================
// Public Bridge Entry Points
// =========================================================================

void SE_InstallAssetsV3Hooks() {
    if (g_hooksInstalled) return;
    g_hooksInstalled = true;

    auto& guard = se::GlobalPatchGuard();

    // Exact 16-byte verified retail signatures from docs/binary_proofs/wave13_assets.json
    static constexpr std::uint8_t kExpSndPlayInternal[16] = {
        0x8B, 0x44, 0x24, 0x10, 0x25, 0xFF, 0x0F, 0x00,
        0x00, 0x3D, 0x00, 0x06, 0x00, 0x00, 0x72, 0x1D
    };
    static constexpr std::uint8_t kExpSehGetStringFF[16] = {
        0x8B, 0x44, 0x24, 0x04, 0x6A, 0xFF, 0x6A, 0x01,
        0x50, 0x6A, 0x17, 0xE8, 0xB0, 0x57, 0xE6, 0xFF
    };
    static constexpr std::uint8_t kExpStringTableFF[16] = {
        0x8B, 0x44, 0x24, 0x04, 0x6A, 0xFF, 0x6A, 0x01,
        0x50, 0x6A, 0x25, 0xE8, 0xA0, 0x6D, 0x0A, 0x00
    };
    static constexpr std::uint8_t kExpFxSpawnEffect[16] = {
        0xA1, 0xE8, 0xFD, 0x47, 0x02, 0x83, 0xEC, 0x14,
        0x80, 0x78, 0x18, 0x00, 0x56, 0x8B, 0x74, 0x24
    };

    // Helper functions verified before direct invocation
    static constexpr std::uint8_t kExpFxEffectFromHandle[16] = {
        0x8B, 0x54, 0x24, 0x04, 0x8B, 0x82, 0x54, 0x03,
        0x00, 0x00, 0x85, 0xC0, 0x75, 0x01, 0xC3, 0x56
    };
    static constexpr std::uint8_t kExpFxPlayOriented[16] = {
        0x8B, 0x0D, 0xA4, 0x8B, 0xA4, 0x01, 0x89, 0x4C,
        0x24, 0x04, 0xE9, 0x81, 0x57, 0xFA, 0xFF, 0xCC
    };
    static constexpr std::uint8_t kExpStringTableLookup[16] = {
        0x56, 0x8B, 0x74, 0x24, 0x08, 0x85, 0xF6, 0x75,
        0x16, 0x68, 0x68, 0x2C, 0xA1, 0x00, 0x6A, 0x0D
    };
    static constexpr std::uint8_t kExpDbFindAsset[16] = {
        0x83, 0xEC, 0x48, 0x33, 0xC0, 0x89, 0x04, 0x24,
        0x89, 0x44, 0x24, 0x04, 0xB8, 0xE8, 0x3C, 0x9C
    };

    g_fxEffectFromHandleVerified = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kAddr_FX_EffectFromHandle),
        kExpFxEffectFromHandle, sizeof(kExpFxEffectFromHandle));
    g_fxPlayOrientedVerified = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kAddr_FX_PlayOrientedEffect),
        kExpFxPlayOriented, sizeof(kExpFxPlayOriented));
    g_stringTableLookupVerified = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kAddr_StringTable_Lookup),
        kExpStringTableLookup, sizeof(kExpStringTableLookup));
    g_dbFindAssetVerified = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kAddr_DB_FindXAssetHeader),
        kExpDbFindAsset, sizeof(kExpDbFindAsset));

    const bool ok1 = guard.VerifyAndDetour(
        "SND_PlayInternal", kAddr_SND_PlayInternal,
        kExpSndPlayInternal, sizeof(kExpSndPlayInternal),
        reinterpret_cast<void*>(&hk_SND_PlayInternal),
        reinterpret_cast<void**>(&SND_PlayInternal_o));

    const bool ok2 = guard.VerifyAndDetour(
        "SEH_StringEd_GetString_FastFile", kAddr_SEH_StringEd_GetString_FF,
        kExpSehGetStringFF, sizeof(kExpSehGetStringFF),
        reinterpret_cast<void*>(&hk_SEH_StringEd_GetString_FastFile),
        reinterpret_cast<void**>(&SEH_StringEd_GetString_FastFile_o));

    const bool ok3 = guard.VerifyAndDetour(
        "StringTable_GetAsset_FastFile", kAddr_StringTable_GetAsset_FF,
        kExpStringTableFF, sizeof(kExpStringTableFF),
        reinterpret_cast<void*>(&hk_StringTable_GetAsset_FastFile),
        reinterpret_cast<void**>(&StringTable_GetAsset_FastFile_o));

    const bool ok4 = guard.VerifyAndDetour(
        "FX_SpawnEffect", kAddr_FX_SpawnEffect,
        kExpFxSpawnEffect, sizeof(kExpFxSpawnEffect),
        reinterpret_cast<void*>(&hk_FX_SpawnEffect),
        reinterpret_cast<void**>(&FX_SpawnEffect_o));

    se::log::Info("assets_v3",
        "hooks installed snd=%d loc=%d strtbl=%d fx=%d helpers(fxFromH=%d fxPlay=%d tblLkp=%d dbFind=%d)",
        ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0,
        g_fxEffectFromHandleVerified ? 1 : 0,
        g_fxPlayOrientedVerified ? 1 : 0,
        g_stringTableLookupVerified ? 1 : 0,
        g_dbFindAssetVerified ? 1 : 0);
}

void SE_RegisterAssetsV3Builtins() {
    using namespace se::script_reg;

    RegisterFeature("sound_alias_override");
    RegisterFeature("weapon_profiles");
    RegisterFeature("runtime_localized_strings");
    RegisterFeature("runtime_string_tables");
    RegisterFeature("fx_modulation");
    RegisterFeature("ttf_fonts");

    auto regBothFunc = [](const char* name, void* srv, void* cli) {
        Register(Domain::ServerFunc, name, srv);
        Register(Domain::ClientFunc, name, cli);
    };

    // SoundAlias overrides
    regBothFunc("se_overridesoundalias",
                (void*)&Builtin_SE_OverrideSoundAlias<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_OverrideSoundAlias<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_clearsoundaliasoverride",
                (void*)&Builtin_SE_ClearSoundAliasOverride<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_ClearSoundAliasOverride<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_clearallsoundaliasoverrides",
                (void*)&Builtin_SE_ClearAllSoundAliasOverrides<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_ClearAllSoundAliasOverrides<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_hassoundaliasoverride",
                (void*)&Builtin_SE_HasSoundAliasOverride<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_HasSoundAliasOverride<SCRIPTINSTANCE_CLIENT>);

    // Weapon profiles & overrides
    regBothFunc("se_loadweaponoverride",
                (void*)&Builtin_SE_LoadWeaponOverride<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_LoadWeaponOverride<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_createweaponprofile",
                (void*)&Builtin_SE_CreateWeaponProfile<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_CreateWeaponProfile<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_applyweaponprofile",
                (void*)&Builtin_SE_ApplyWeaponProfile<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_ApplyWeaponProfile<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_clearweaponprofile",
                (void*)&Builtin_SE_ClearWeaponProfile<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_ClearWeaponProfile<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_getweaponprofile",
                (void*)&Builtin_SE_GetWeaponProfile<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_GetWeaponProfile<SCRIPTINSTANCE_CLIENT>);

    Register(Domain::ServerMethod, "se_applyweaponprofile", (void*)&PlayerCmd_SE_ApplyWeaponProfile);
    Register(Domain::ServerMethod, "se_clearweaponprofile", (void*)&PlayerCmd_SE_ClearWeaponProfile);
    Register(Domain::ServerMethod, "se_getweaponprofile",   (void*)&PlayerCmd_SE_GetWeaponProfile);

    // LocalizedStrings & StringTables
    regBothFunc("se_setlocalizedstring",
                (void*)&Builtin_SE_SetLocalizedString<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_SetLocalizedString<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_clearlocalizedstring",
                (void*)&Builtin_SE_ClearLocalizedString<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_ClearLocalizedString<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_loadlocalizedfile",
                (void*)&Builtin_SE_LoadLocalizedFile<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_LoadLocalizedFile<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_loadstringtable",
                (void*)&Builtin_SE_LoadStringTable<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_LoadStringTable<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_unloadstringtable",
                (void*)&Builtin_SE_UnloadStringTable<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_UnloadStringTable<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_tablelookup",
                (void*)&Builtin_SE_TableLookup<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_TableLookup<SCRIPTINSTANCE_CLIENT>);

    // FX modulation
    regBothFunc("se_playfxex",
                (void*)&Builtin_SE_PlayFxEx<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_PlayFxEx<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_setfxtint",
                (void*)&Builtin_SE_SetFxTint<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_SetFxTint<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_clearfxtint",
                (void*)&Builtin_SE_ClearFxTint<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_ClearFxTint<SCRIPTINSTANCE_CLIENT>);

    // TrueType fonts
    regBothFunc("se_loadfont",
                (void*)&Builtin_SE_LoadFont<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_LoadFont<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_unloadfont",
                (void*)&Builtin_SE_UnloadFont<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_UnloadFont<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_hasfont",
                (void*)&Builtin_SE_HasFont<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_HasFont<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_drawfonttext",
                (void*)&Builtin_SE_DrawFontText<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_DrawFontText<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_clearfonttext",
                (void*)&Builtin_SE_ClearFontText<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_ClearFontText<SCRIPTINSTANCE_CLIENT>);
}

void SE_ShutdownAssetsV3(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER) return;

    RevertAllLiveWeaponEdits();
    ClearAllSoundAliasHashes();
    se::sound_override::ResetOnMapShutdown();
    se::weapon_profiles::ResetAll();
    se::runtime_assets::ResetAll();

    {
        std::lock_guard<std::mutex> lock(g_fxCloneMutex);
        g_clonedFxDefs.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_fontDrawMutex);
        g_fontDrawItems.clear();
        g_hasActiveFontDraws.store(false, std::memory_order_release);
    }

    g_pendingFullFontGpuReset.store(true, std::memory_order_release);
    g_pendingFontGpuPurge.store(true, std::memory_order_release);

    se::log::Info("assets_v3", "shutdown_cleanup reset_all=1");
}

void SE_AssetsV3OnDeviceLost() {
    std::lock_guard<std::mutex> lock(g_fontGpuMutex);
    ReleaseFontGpuResourcesLocked();
    g_pendingFontGpuPurge.store(false, std::memory_order_release);
    g_pendingFullFontGpuReset.store(false, std::memory_order_release);
}

void SE_AssetsV3OnDeviceReset() {
    std::lock_guard<std::mutex> lock(g_fontGpuMutex);
    ReleaseFontGpuResourcesLocked();
    g_pendingFontGpuPurge.store(false, std::memory_order_release);
    g_pendingFullFontGpuReset.store(false, std::memory_order_release);
}

bool SE_AssetsV3HasFontOverlays() noexcept {
    return g_hasActiveFontDraws.load(std::memory_order_acquire);
}

bool SE_AssetsV3HasPendingCleanup() {
    return g_pendingFontGpuPurge.load(std::memory_order_acquire) ||
           g_pendingFullFontGpuReset.load(std::memory_order_acquire);
}

void SE_AssetsV3RenderFontOverlays(IDirect3DDevice9* dev) {
    if (!dev) {
        return;
    }

    // Drain any pending render-thread GPU font texture purge BEFORE gating on gameplay/active draws.
    const bool fullReset = g_pendingFullFontGpuReset.exchange(false, std::memory_order_acq_rel);
    const bool pruneOrphans = g_pendingFontGpuPurge.exchange(false, std::memory_order_acq_rel);
    if (fullReset || pruneOrphans) {
        std::lock_guard<std::mutex> gpuLock(g_fontGpuMutex);
        if (fullReset) {
            ReleaseFontGpuResourcesLocked();
        } else {
            for (auto it = g_fontTextures.begin(); it != g_fontTextures.end(); ) {
                if (!se::runtime_assets::HasFont(it->first)) {
                    if (it->second.tex) {
                        it->second.tex->Release();
                        it->second.tex = nullptr;
                    }
                    it = g_fontTextures.erase(it);
                } else {
                    ++it;
                }
            }
            if (g_fontTextures.empty()) {
                ReleaseFontGpuResourcesLocked();
            }
        }
    }

    // Never draw gameplay font overlays over menus/loading screens.
    if (!SE_IsActiveGameplayForOverlays()) {
        return;
    }

    // Lock-free atomic fast-path: zero overhead when no font overlays are queued
    if (!g_hasActiveFontDraws.load(std::memory_order_acquire)) {
        return;
    }

    std::vector<FontTextOverlayItem> items;
    {
        std::lock_guard<std::mutex> lock(g_fontDrawMutex);
        if (g_fontDrawItems.empty()) return;
        items.reserve(g_fontDrawItems.size());
        for (const auto& [k, v] : g_fontDrawItems) {
            items.push_back(v);
        }
    }

    std::lock_guard<std::mutex> gpuLock(g_fontGpuMutex);
    if (g_fontBoundDev != dev) {
        ReleaseFontGpuResourcesLocked();
        g_fontBoundDev = dev;
    }
    if (!g_fontStateBlock) {
        dev->CreateStateBlock(D3DSBT_ALL, &g_fontStateBlock);
    }
    if (g_fontStateBlock) {
        g_fontStateBlock->Capture();
    }

    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(kFontQuadFvf);
    dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);

    std::vector<FontQuadVertex> verts;
    for (const auto& item : items) {
        auto atlas = se::runtime_assets::GetFontAtlasShared(item.fontId);
        if (!atlas) continue;

        IDirect3DTexture9* tex = EnsureFontTextureLocked(dev, *atlas);
        if (!tex) continue;

        verts.clear();
        verts.reserve(item.text.size() * 6u);

        const float scale = item.scale;
        float penX = item.x;
        float penY = item.y + atlas->ascent * scale;

        for (unsigned char ch : item.text) {
            if (ch == '\n') {
                penX = item.x;
                penY += atlas->lineHeight * scale;
                continue;
            }
            if (ch == '\r') continue;

            const auto* glyph = atlas->FindGlyph(static_cast<std::uint32_t>(ch));
            if (!glyph) continue;

            if (glyph->width > 0.0f && glyph->height > 0.0f) {
                const float x0 = penX + glyph->xOff * scale - 0.5f;
                const float y0 = penY + glyph->yOff * scale - 0.5f;
                const float x1 = x0 + glyph->width * scale;
                const float y1 = y0 + glyph->height * scale;

                const FontQuadVertex v0{x0, y0, 0.0f, 1.0f, item.colorArgb, glyph->u0, glyph->v0};
                const FontQuadVertex v1{x1, y0, 0.0f, 1.0f, item.colorArgb, glyph->u1, glyph->v0};
                const FontQuadVertex v2{x1, y1, 0.0f, 1.0f, item.colorArgb, glyph->u1, glyph->v1};
                const FontQuadVertex v3{x0, y1, 0.0f, 1.0f, item.colorArgb, glyph->u0, glyph->v1};

                verts.push_back(v0);
                verts.push_back(v1);
                verts.push_back(v2);
                verts.push_back(v0);
                verts.push_back(v2);
                verts.push_back(v3);
            }
            penX += glyph->xAdvance * scale;
        }

        if (!verts.empty()) {
            dev->SetTexture(0, tex);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST,
                                 static_cast<UINT>(verts.size() / 3u),
                                 verts.data(),
                                 sizeof(FontQuadVertex));
        }
    }

    dev->SetTexture(0, nullptr);
    if (g_fontStateBlock) {
        g_fontStateBlock->Apply();
    }
}
