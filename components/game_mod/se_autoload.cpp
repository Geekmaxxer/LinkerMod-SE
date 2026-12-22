#include "stdafx.h"
#include "se_autoload.hpp"
#include "se_plugin_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_telemetry.hpp"

#include "../se_core/se_core.hpp"
#include "../se_core/se_event_registry.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_manifest.hpp"
#include "../se_core/se_patch_guard.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace {

using LoadScriptsFn_t = void(__cdecl*)(const char* mapname, void* funcList);
using VoidFn_t = void(__cdecl*)();

LoadScriptsFn_t GScr_LoadScripts_o = nullptr;
LoadScriptsFn_t CScr_LoadScripts_Actual_o = nullptr;
VoidFn_t Scr_LoadLevel_o = nullptr;
VoidFn_t CScr_StartClientMain_o = nullptr;

struct AutoloadEntry {
    std::string script_path;
    int init_handle = 0;
    int main_handle = 0;
};

std::array<std::vector<AutoloadEntry>, 2> g_autoloadEntries;
bool g_autoloadInstalled = false;

std::filesystem::path ResolveActiveModDir(std::string& outFsGame) {
    outFsGame.clear();
    if (fs_gameDirVar && fs_gameDirVar->current.string && *fs_gameDirVar->current.string) {
        outFsGame = fs_gameDirVar->current.string;
    } else if (!se::manifest::GetActiveManifest().fs_game.empty()) {
        outFsGame = se::manifest::GetActiveManifest().fs_game;
    }
    if (outFsGame.empty()) return {};

    std::filesystem::path baseRoot = se::GetGameRoot();
    if (const char* home = Dvar_GetString("fs_homepath"); home && *home) {
        std::filesystem::path hp(home);
        std::error_code ec;
        if (std::filesystem::exists(hp / outFsGame, ec)) {
            baseRoot = hp;
        }
    }
    return baseRoot / outFsGame;
}

void CollectDirectoryScripts(const std::filesystem::path& modRoot, const char* subRel,
                             int inst, std::set<std::string>& seen, std::vector<std::string>& outList) {
    const std::filesystem::path dir = modRoot / subRel;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return;
    }

    std::vector<std::string> found;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        std::filesystem::path rel = std::filesystem::relative(entry.path(), modRoot, ec);
        if (ec) continue;
        const std::string relStr = rel.generic_string();
        if (inst == SCRIPTINSTANCE_CLIENT && !se::events::IsSafeAutoDiscoveredClientScript(relStr)) {
            continue;
        }
        std::string stripped;
        if (se::events::NormalizeAutoloadScriptPath(relStr, inst, stripped)) {
            found.push_back(stripped);
        }
    }
    std::sort(found.begin(), found.end());
    for (const auto& s : found) {
        if (seen.insert(s).second) {
            outList.push_back(s);
        }
    }
}

void CompileAutoloadScripts(scriptInstance_t inst, const char* mapname) {
    if (inst != SCRIPTINSTANCE_SERVER && inst != SCRIPTINSTANCE_CLIENT) return;
    g_autoloadEntries[static_cast<std::size_t>(inst)].clear();

    std::string fsGame;
    const std::filesystem::path modRoot = ResolveActiveModDir(fsGame);
    if (modRoot.empty()) {
        return; // Pure vanilla / no active mod -> zero overhead & zero change
    }

    std::string mapStr = (mapname && *mapname) ? std::string(mapname) : std::string();
    if (mapStr.empty()) {
        if (const char* dm = Dvar_GetString("mapname"); dm && *dm) {
            mapStr = dm;
        }
    }

    std::set<std::string> seen;
    std::vector<std::string> scriptsToLoad;

    // 1. Explicit manifest autoload_scripts (preserve declared order)
    const auto& manifest = se::manifest::GetActiveManifest();
    for (const auto& rawPath : manifest.autoload_scripts) {
        std::string stripped;
        if (se::events::NormalizeAutoloadScriptPath(rawPath, static_cast<int>(inst), stripped)) {
            if (seen.insert(stripped).second) {
                scriptsToLoad.push_back(stripped);
            }
        }
    }

    // 2. Opt-in loose folder discovery
    if (inst == SCRIPTINSTANCE_SERVER) {
        CollectDirectoryScripts(modRoot, "scripts/sp", SCRIPTINSTANCE_SERVER, seen, scriptsToLoad);
        CollectDirectoryScripts(modRoot, "scripts/zm", SCRIPTINSTANCE_SERVER, seen, scriptsToLoad);
    } else {
        CollectDirectoryScripts(modRoot, "scripts/csc", SCRIPTINSTANCE_CLIENT, seen, scriptsToLoad);
        CollectDirectoryScripts(modRoot, "clientscripts/autoload", SCRIPTINSTANCE_CLIENT, seen, scriptsToLoad);
    }

    if (scriptsToLoad.empty()) {
        return;
    }

    // 3. Filter scripts by map type (skip frontend menu map; restrict scripts/zm/ to Zombies maps)
    std::vector<std::string> filtered;
    filtered.reserve(scriptsToLoad.size());
    std::size_t skippedCount = 0;
    for (const auto& stripped : scriptsToLoad) {
        if (se::events::ShouldAutoloadScriptForMap(stripped, mapStr)) {
            filtered.push_back(stripped);
        } else {
            ++skippedCount;
        }
    }
    if (skippedCount > 0) {
        se::log::Info("autoload", "skipped inst=%d map=%s count=%zu",
            static_cast<int>(inst), mapStr.empty() ? "<unknown>" : mapStr.c_str(), skippedCount);
    }
    if (filtered.empty()) {
        se::log::Flush();
        return;
    }

    auto& entries = g_autoloadEntries[static_cast<std::size_t>(inst)];
    for (const auto& stripped : filtered) {
        const unsigned int loaded = se::vm::LoadScript(inst, stripped.c_str());
        if (!loaded) {
            se::log::Warn("autoload", "failed to compile inst=%d script=%s", static_cast<int>(inst), stripped.c_str());
            continue;
        }
        AutoloadEntry e{};
        e.script_path = stripped;
        e.init_handle = se::vm::GetFunctionHandle(inst, stripped.c_str(), "init");
        e.main_handle = se::vm::GetFunctionHandle(inst, stripped.c_str(), "main");
        se::log::Info("autoload", "compiled inst=%d script=%s init=0x%X main=0x%X",
            static_cast<int>(inst), stripped.c_str(),
            static_cast<unsigned int>(e.init_handle),
            static_cast<unsigned int>(e.main_handle));
        entries.push_back(std::move(e));
    }
    se::log::Flush();
}

void RunAutoloadPhase(scriptInstance_t inst, bool runInit) {
    if (inst != SCRIPTINSTANCE_SERVER && inst != SCRIPTINSTANCE_CLIENT) return;
    const auto& entries = g_autoloadEntries[static_cast<std::size_t>(inst)];
    for (const auto& e : entries) {
        const int handle = runInit ? e.init_handle : e.main_handle;
        if (handle != 0) {
            const unsigned short tid = se::vm::ExecThread(inst, handle, 0);
            se::vm::FreeThread(tid, inst);
        }
    }
}

void __cdecl hk_GScr_LoadScripts(const char* mapname, void* funcList) {
    GScr_LoadScripts_o(mapname, funcList);
    CompileAutoloadScripts(SCRIPTINSTANCE_SERVER, mapname);
}

void __cdecl hk_CScr_LoadScripts_Actual(const char* mapname, void* funcList) {
    CScr_LoadScripts_Actual_o(mapname, funcList);
    CompileAutoloadScripts(SCRIPTINSTANCE_CLIENT, mapname);
}

void __cdecl hk_Scr_LoadLevel() {
    RunAutoloadPhase(SCRIPTINSTANCE_SERVER, true);
    Scr_LoadLevel_o();
    RunAutoloadPhase(SCRIPTINSTANCE_SERVER, false);
    SE_OnActiveMarkServerLoaded();
    SE_PluginDispatchMapLoad(Dvar_GetString("mapname"));
}

void __cdecl hk_CScr_StartClientMain() {
    RunAutoloadPhase(SCRIPTINSTANCE_CLIENT, true);
    CScr_StartClientMain_o();
    RunAutoloadPhase(SCRIPTINSTANCE_CLIENT, false);
}

} // namespace

void SE_ClearAutoloadState(int inst) {
    if (inst == 0 || inst == 1) {
        g_autoloadEntries[static_cast<std::size_t>(inst)].clear();
    }
}

void SE_InstallAutoloadHooks() {
    if (g_autoloadInstalled) return;
    g_autoloadInstalled = true;

    auto& guard = se::GlobalPatchGuard();

    static constexpr std::uint8_t kExpGScrLoad[10] = {0x83, 0xEC, 0x40, 0x56, 0x57, 0x6A, 0x01, 0x6A, 0x00, 0xE8};
    static constexpr std::uint8_t kExpCScrLoad[10] = {0x83, 0xEC, 0x40, 0x53, 0x56, 0x57, 0x6A, 0x00, 0x6A, 0x01};
    static constexpr std::uint8_t kExpLoadLevel[9] = {0x83, 0x3D, 0x28, 0x9B, 0xC7, 0x01, 0x00, 0x74, 0x3E};
    static constexpr std::uint8_t kExpClientMain[9] = {0xA1, 0xE0, 0x07, 0xC2, 0x00, 0x85, 0xC0, 0x74, 0x18};

    const bool ok1 = guard.VerifyAndDetour("GScr_LoadScripts", 0x00580370u, kExpGScrLoad, sizeof(kExpGScrLoad),
        reinterpret_cast<void*>(&hk_GScr_LoadScripts), reinterpret_cast<void**>(&GScr_LoadScripts_o));
    const bool ok2 = guard.VerifyAndDetour("CScr_LoadScripts_Actual", 0x006555A0u, kExpCScrLoad, sizeof(kExpCScrLoad),
        reinterpret_cast<void*>(&hk_CScr_LoadScripts_Actual), reinterpret_cast<void**>(&CScr_LoadScripts_Actual_o));
    const bool ok3 = guard.VerifyAndDetour("Scr_LoadLevel", 0x004B7F80u, kExpLoadLevel, sizeof(kExpLoadLevel),
        reinterpret_cast<void*>(&hk_Scr_LoadLevel), reinterpret_cast<void**>(&Scr_LoadLevel_o));
    const bool ok4 = guard.VerifyAndDetour("CScr_StartClientMain", 0x00571FC0u, kExpClientMain, sizeof(kExpClientMain),
        reinterpret_cast<void*>(&hk_CScr_StartClientMain), reinterpret_cast<void**>(&CScr_StartClientMain_o));

    se::log::Info("autoload", "hooks installed gscr_load=%d cscr_load=%d load_level=%d client_main=%d",
        ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0);
}
