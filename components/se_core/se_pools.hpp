#pragma once

#include "se_config.hpp"
#include "se_manifest.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace se::pools {

inline constexpr int kAssetTypeCount = 43;
inline constexpr std::uint32_t kStockAssetEntryPoolCapacity = 32767u;
inline constexpr std::uint32_t kExpandedAssetEntryPoolSlots = 65534u;    // Indices 0..65533 (0 reserved)
inline constexpr std::uint32_t kExpandedAssetEntryPoolCapacity = 65533u; // Usable entries 1..65533

struct PoolSpec {
    int type;
    const char* name;
    std::uint32_t stock_capacity;
    std::uint32_t default_capacity;
    std::uint32_t max_safe_capacity;
    std::uint32_t header_offset;
    std::uint32_t entry_stride;
    bool expandable;
    const char* limit_reason;
};

const PoolSpec* GetPoolSpecs();
const PoolSpec* GetPoolSpec(int type);
const PoolSpec* FindPoolSpecByName(std::string_view name);
std::uint32_t ResolvePoolCapacity(int type, const Config& cfg,
                                  const manifest::ModManifest* mod_manifest = nullptr);
std::size_t ComputePoolAllocationBytes(int type, std::uint32_t capacity);

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
struct ExpansionSummary {
    bool applied = false;
    bool asset_entry_pool_expanded = false;
    std::uint32_t expanded_pool_count = 0;
    std::uint32_t asset_entry_pool_capacity = kStockAssetEntryPoolCapacity;
    std::uintptr_t asset_entry_pool_base = 0x00DE85D8u;
};

void InstallPoolExpansions();
ExpansionSummary GetExpansionSummary();
std::uint32_t GetAssetEntryPoolCapacity();
std::uintptr_t GetAssetEntryPoolBase();
#endif

} // namespace se::pools
