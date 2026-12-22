#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace se::events {

enum class EventType : std::size_t {
    ClientCommand = 0,
    Chat = 1,
    DvarChanged = 2,
    KeyEvent = 3,
    MapShutdown = 4,
    PreMapRestart = 5,
    PerkChange = 6,
    ActorSpawn = 7,
    ActorDamagePre = 8,
    PlayerDamagePre = 9,
    WeaponFire = 10,
    ServerMessage = 11,
    ClientMessage = 12,
    MantleStart = 13,
    MantleEnd = 14,
    Count = 15
};

struct Listener {
    std::uint32_t id = 0;
    int inst = 0;
    std::uint32_t func_handle = 0;
    std::string filter;
};

std::uint32_t AddListener(EventType type, int inst, std::uint32_t func_handle,
                          std::string_view filter = "");
bool RemoveListener(std::uint32_t id);
void ClearInstance(int inst);
void ClearAll();

bool HasListeners(EventType type);
std::vector<Listener> SnapshotListeners(EventType type, std::string_view filter_match = "");
std::size_t TotalListenerCount(int inst);

// Net bus validation and lossless transport encoding for BO1 reliable commands
bool ValidateChannelName(std::string_view channel);
bool EscapeNetPayload(std::string_view raw, std::string& out_escaped,
                      std::size_t max_encoded_len = 768);
std::string UnescapeNetPayload(std::string_view encoded);

// Autoload path validation and normalization
bool NormalizeAutoloadScriptPath(std::string_view raw, int expected_inst,
                                 std::string& out_stripped_path);
bool IsSafeAutoDiscoveredClientScript(std::string_view rel_path);
bool ShouldAutoloadScriptForMap(std::string_view stripped_path, std::string_view mapname);

} // namespace se::events
