#pragma once

#include "se_config.hpp"

#include <cstdint>
#include <string_view>

namespace se::compiler_arena {

inline constexpr std::uint32_t kStockArenaBytes = 0x01700000u; // 23 MiB retail stock
inline constexpr std::uint32_t kMinArenaMb = 32u;
inline constexpr std::uint32_t kDefaultArenaMb = 64u;
inline constexpr std::uint32_t kMaxArenaMb = 128u;

struct Telemetry {
    bool hook_installed = false;
    bool expanded = false;
    std::uint32_t configured_mb = kDefaultArenaMb;
    std::uint32_t total_bytes = kStockArenaBytes;
    std::uint32_t inner_capacity_bytes = 0;
    std::uintptr_t owner_ptr = 0;
};

std::uint32_t ClampCompilerArenaMb(std::uint32_t mb);
std::uint32_t ResolveCompilerArenaMb(const Config& cfg, std::string_view cmdline);
Telemetry GetTelemetry();

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
bool Install(const Config& cfg);
void Shutdown();
#endif

} // namespace se::compiler_arena
