#include "se_core.hpp"
#include "se_compiler_arena.hpp"
#include "se_executable.hpp"
#include "se_log.hpp"
#include "se_manifest.hpp"
#include "se_net_fixes.hpp"
#include "se_patch_guard.hpp"
#include "se_version.hpp"

#include <atomic>

namespace se {
namespace {

Config g_config{};
std::filesystem::path g_game_root;
std::atomic<bool> g_initialized{false};

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
std::filesystem::path ResolveGameRoot() {
    wchar_t exe_buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(nullptr, exe_buf, static_cast<DWORD>(std::size(exe_buf)));
    if (len == 0 || len >= std::size(exe_buf)) {
        return std::filesystem::current_path();
    }
    std::filesystem::path exe_dir = std::filesystem::path(exe_buf).parent_path();
    std::error_code ec;
    if (std::filesystem::is_directory(exe_dir / "zone", ec)) {
        return exe_dir;
    }
    if (exe_dir.has_parent_path() && std::filesystem::is_directory(exe_dir.parent_path() / "zone", ec)) {
        return exe_dir.parent_path();
    }
    return exe_dir;
}
#endif

} // namespace

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
void EarlyInit(HMODULE game_mod_module) {
    if (g_initialized.exchange(true, std::memory_order_acq_rel)) return;

    g_game_root = ResolveGameRoot();
    const std::filesystem::path ini_path = g_game_root / "linkermod-se.ini";
    g_config = LoadConfigFile(ini_path);
    log::Init(g_game_root, g_config);

    // Discover optional self-declaring mods/<active_mod>/lmse.json before pool expansion
    const char* raw_cmdline = GetCommandLineA();
    const std::string cli_fs_game = manifest::ExtractFsGameFromCommandLine(raw_cmdline ? raw_cmdline : "");
    if (!cli_fs_game.empty()) {
        std::filesystem::path search_root = g_game_root;
        const std::string cli_home = manifest::ExtractFsHomepathFromCommandLine(raw_cmdline ? raw_cmdline : "");
        if (!cli_home.empty()) {
            std::error_code ec;
            const std::filesystem::path home_path(cli_home);
            if (std::filesystem::is_directory(home_path, ec)) {
                search_root = home_path;
            }
        }
        auto loaded = manifest::LoadManifestFromDisk(search_root, cli_fs_game);
        if (!loaded.present && search_root != g_game_root) {
            loaded = manifest::LoadManifestFromDisk(g_game_root, cli_fs_game);
        }
        if (loaded.present && loaded.valid) {
            log::Info("manifest", "loaded %s name='%s' version='%s' min_lmse='%s' compatible=%d pool_requests=%u autoload=%u plugins=%u",
                      loaded.manifest_path.c_str(), loaded.name.c_str(), loaded.version.c_str(),
                      loaded.min_lmse_version.c_str(), loaded.version_compatible ? 1 : 0,
                      static_cast<unsigned int>(loaded.pool_requests.size()),
                      static_cast<unsigned int>(loaded.autoload_scripts.size()),
                      static_cast<unsigned int>(loaded.plugins.size()));
            if (!loaded.version_compatible) {
                log::Warn("manifest", "%s", loaded.version_warning.c_str());
            }
        } else if (loaded.present && !loaded.valid) {
            log::Warn("manifest", "invalid lmse.json at %s: %s",
                      loaded.manifest_path.c_str(), loaded.parse_error.c_str());
        }
        manifest::SetActiveManifest(std::move(loaded));
    }

    const auto& exe_id = VerifyCurrentExecutable();
    log::Info("core", "LinkerMod-SE v%s (API v%d) initializing; game_mod=%p root=%s",
              LMSE_VERSION_STRING, LMSE_API_VERSION, game_mod_module, g_game_root.string().c_str());
    log::Info("core", "executable=%s base=0x%08X sha256=%s retail_bo1=%d (%s)",
              exe_id.exe_path.c_str(), static_cast<unsigned int>(exe_id.image_base),
              exe_id.sha256.c_str(), exe_id.is_supported_blackops ? 1 : 0, exe_id.reason.c_str());
    log::Info("core", "config ini_exists=%d zone_routing=%d glass_fix=%d borderless_snap=%d crash_dumps=%d",
              std::filesystem::exists(ini_path) ? 1 : 0,
              g_config.enable_zone_routing ? 1 : 0,
              g_config.enable_glass_snapshot_fix ? 1 : 0,
              g_config.enable_borderless_snap ? 1 : 0,
              g_config.enable_crash_dumps ? 1 : 0);

    if (g_config.enable_glass_snapshot_fix) {
        net::InstallSnapshotGuard();
    }

    compiler_arena::Install(g_config);
}
#endif

void PostComInit(const char* active_fs_game) {
    log::Info("core", "PostComInit complete fs_game='%s'", active_fs_game ? active_fs_game : "");
    log::Flush();
}

void PostLevelFastFilesLoad(const char* map_name, const char* active_fs_game) {
    log::Info("world", "level_fastfiles_loaded map=%s fs_game=%s",
              map_name ? map_name : "<null>",
              (active_fs_game && *active_fs_game) ? active_fs_game : "<vanilla>");
    log::Flush();
}

void Shutdown() {
    if (!g_initialized.exchange(false, std::memory_order_acq_rel)) return;
    compiler_arena::Shutdown();
    log::Info("core", "LinkerMod-SE shutting down (active_patches=%u)",
              static_cast<unsigned int>(GlobalPatchGuard().ActiveCount()));
    log::Shutdown();
}

const Config& GetConfig() {
    return g_config;
}

const std::filesystem::path& GetGameRoot() {
    return g_game_root;
}

} // namespace se
