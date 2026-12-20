#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace se::manifest {

struct ModManifest {
    bool present = false;
    bool valid = true;
    std::string fs_game;
    std::string manifest_path;
    std::string name;
    std::string version;
    std::string min_lmse_version;
    bool version_compatible = true;
    std::string version_warning;
    std::string parse_error;
    std::unordered_map<std::string, std::uint32_t> pool_requests;
    std::vector<std::string> autoload_scripts;
    std::vector<std::string> plugins;
};

std::string ExtractFsGameFromCommandLine(std::string_view cmdline);
std::string ExtractFsHomepathFromCommandLine(std::string_view cmdline);
bool ParseSemverTriplet(std::string_view text, int& major, int& minor, int& patch);
bool IsVersionAtLeast(int cur_major, int cur_minor, int cur_patch, std::string_view min_required);
ModManifest ParseManifestJson(std::string_view json_text, std::string_view fs_game = "");
ModManifest LoadManifestFromDisk(const std::filesystem::path& game_root, std::string_view fs_game);

void SetActiveManifest(ModManifest manifest);
const ModManifest& GetActiveManifest();

} // namespace se::manifest
