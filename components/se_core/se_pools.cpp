#include "se_pools.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cstdlib>
#include <malloc.h>

#include "se_core.hpp"
#include "se_executable.hpp"
#include "se_log.hpp"
#include "se_patch_guard.hpp"
#endif

namespace se::pools {
namespace {

// Complete IDA-audited table of all 43 retail BlackOps.exe XAsset pools.
// Verified against DB_XAssetPool (0x00B741B8), g_poolSize (0x00B73EF8), and
// DB_InitPoolHeader_table (0x00B73FA8) in retail BlackOps.exe (197e442b...).
constexpr PoolSpec kPoolSpecs[kAssetTypeCount] = {
    { 0, "xmodelpieces",     64,    256,  1024, 4,   12, true,  "0 direct pool xrefs; pointer-addressed" },
    { 1, "physpreset",       64,    256,  1024, 4,   84, true,  "0 direct pool xrefs; pointer-addressed" },
    { 2, "physconstraints",  64,    256,  1024, 4, 2696, true,  "0 direct pool xrefs; pointer-addressed" },
    { 3, "destructibledef",  64,    256,  1024, 4,   24, true,  "0 direct pool xrefs; pointer-addressed" },
    { 4, "xanim",          6000,   8192, 16384, 4,  104, true,  "0 direct pool xrefs; pointer-addressed XAnimParts" },
    { 5, "xmodel",         1000,   4096,  4096, 4,  252, true,  "Bounded by STREAM_MAX_MODELS=4096; patches 0x0047298B & 0x004F3E36" },
    { 6, "material",       2800,   4096,  4096, 8,  192, true,  "Hard 12-bit GfxDrawSurf & rgp.sortedMaterials[4096] cap at 0x006D3CB0; +8 aligned header" },
    { 7, "techset",        2048,   4096,  8192, 4,  528, true,  "0 direct pool xrefs; pointer-addressed MaterialTechniqueSet" },
    { 8, "image",          3200,   8192,  8192, 4,   52, true,  "Bounded by STREAM_MAX_IMAGES=8192 (int16 safe at 0x006F9FC4); patches 0x004561D8 & 0x005A1DC6" },
    { 9, "sound",            32,    128,   512, 4,   40, true,  "0 direct pool xrefs; pointer-addressed" },
    {10, "sound_patch",      16,     64,   256, 4,   20, true,  "0 direct pool xrefs; pointer-addressed" },
    {11, "col_map_sp",        1,      1,     1, 0,  332, false, "Singleton world collision map (no-op init 0x00651A30)" },
    {12, "col_map_mp",        1,      1,     1, 0,  332, false, "Singleton world collision map (no-op init 0x00651A30)" },
    {13, "com_map",           1,      1,     1, 0,   64, false, "Singleton ComWorld (no-op init 0x00651A30)" },
    {14, "game_map_sp",       1,      1,     1, 0,   44, false, "Singleton GameWorldSp (no-op init 0x00651A30)" },
    {15, "game_map_mp",       1,      1,     1, 0,   44, false, "Singleton GameWorldMp (no-op init 0x00651A30)" },
    {16, "map_ents",          2,      2,     2, 4,   12, false, "Fixed map entity string pool" },
    {17, "gfx_map",           1,      1,     1, 0, 1084, false, "Singleton GfxWorld (no-op init 0x00651A30)" },
    {18, "lightdef",         32,    128,   512, 4,   16, true,  "0 direct pool xrefs; pointer-addressed" },
    {19, "ui_map",            0,      0,     0, 0,    0, false, "Unused zero-sized pool in retail PC BlackOps.exe" },
    {20, "font",             16,     16,    16, 4,   24, false, "Hard cap 16 in R_RegisterFont (0x006D3042 cmp eax, 10h; dword_3B35040[16])" },
    {21, "menufile",        164,    512,  1024, 4,   12, true,  "0 direct pool xrefs; pointer-addressed MenuList" },
    {22, "menu",            850,   2048,  4096, 8,  400, true,  "0 direct pool xrefs; +8 aligned header verified in 0x007A45D0" },
    {23, "localize",      10240,  16384, 32768, 4,    8, true,  "0 direct pool xrefs; pointer-addressed LocalizeEntry" },
    {24, "weapon",          128,    254,   254, 4,  228, true,  "Hard 8-bit playerState_s::weapon index ceiling (<= 254; 255 reserved)" },
    {25, "weapondef",         0,      0,     0, 0,    0, false, "Unused zero-sized pool in retail PC BlackOps.exe (sub-object of weapon)" },
    {26, "weaponvariant",     0,      0,     0, 0,    0, false, "Unused zero-sized pool in retail PC BlackOps.exe (sub-object of weapon)" },
    {27, "snddriverglobals",  1,      1,     1, 4,   52, false, "Singleton SndDriverGlobals" },
    {28, "fx",              500,   1024,  2048, 4,   60, true,  "0 direct pool xrefs; pointer-addressed FxEffectDef (CS_EFFECTS per-map configstrings separate)" },
    {29, "impactfx",          4,     32,   128, 4,    8, true,  "0 direct pool xrefs; pointer-addressed FxImpactTable" },
    {30, "aitype",            0,      0,     0, 0,    0, false, "Linker-only / unused zero-sized pool in retail PC BlackOps.exe" },
    {31, "mptype",            0,      0,     0, 0,    0, false, "Linker-only / unused zero-sized pool in retail PC BlackOps.exe" },
    {32, "mpbody",            0,      0,     0, 0,    0, false, "Linker-only / unused zero-sized pool in retail PC BlackOps.exe" },
    {33, "mphead",            0,      0,     0, 0,    0, false, "Linker-only / unused zero-sized pool in retail PC BlackOps.exe" },
    {34, "character",         0,      0,     0, 0,    0, false, "Linker-only / unused zero-sized pool in retail PC BlackOps.exe" },
    {35, "xmodelalias",       0,      0,     0, 0,    0, false, "Linker-only / unused zero-sized pool in retail PC BlackOps.exe" },
    {36, "rawfile",        1024,   4096,  8192, 4,   12, true,  "0 direct pool xrefs; pointer-addressed RawFile" },
    {37, "stringtable",      80,    256,  1024, 4,   20, true,  "0 direct pool xrefs; pointer-addressed StringTable" },
    {38, "packindex",        16,     64,   256, 4,   28, true,  "0 direct pool xrefs; pointer-addressed PackIndex" },
    {39, "xGlobals",          1,      1,     1, 4,   40, false, "Singleton XGlobals" },
    {40, "ddl",              24,    128,   512, 4,   28, true,  "0 direct pool xrefs; init 0x007A4720 uses 28-byte stride (not 8 from DB_GetXAssetTypeSize)" },
    {41, "glasses",           1,      1,     1, 4,   56, false, "Singleton Glasses" },
    {42, "emblemset",         4,     16,    64, 4,   44, true,  "0 direct pool xrefs; pointer-addressed EmblemSet" },
};

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string ToLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

const char* CanonicalAlias(std::string_view name) {
    if (EqualsIgnoreCaseAscii(name, "xanimparts")) return "xanim";
    if (EqualsIgnoreCaseAscii(name, "technique_set") || EqualsIgnoreCaseAscii(name, "techniqueset")) return "techset";
    if (EqualsIgnoreCaseAscii(name, "localize_entry") || EqualsIgnoreCaseAscii(name, "localizedstrings")) return "localize";
    if (EqualsIgnoreCaseAscii(name, "light_def")) return "lightdef";
    if (EqualsIgnoreCaseAscii(name, "impact_fx")) return "impactfx";
    if (EqualsIgnoreCaseAscii(name, "pack_index")) return "packindex";
    if (EqualsIgnoreCaseAscii(name, "menulist")) return "menufile";
    return nullptr;
}

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
ExpansionSummary g_summary{};

constexpr std::uintptr_t kDbXAssetPoolTable = 0x00B741B8u;
constexpr std::uintptr_t kDbPoolSizeTable = 0x00B73EF8u;

constexpr std::uint32_t kStockEntryPoolBase = 0x00DE85D8u;
constexpr std::uint32_t kStockEntryPoolFirst = 0x00DE85E8u;
constexpr std::uint32_t kStockEntryPoolLoopEnd = 0x0007FFF0u;
constexpr std::uint32_t kStockEntryPoolLast = 0x00E685C8u;

constexpr std::uintptr_t kAssetEntryPoolBasePatchSites[27] = {
    0x0048ADA4u, 0x0048ADD5u, 0x0055E384u, 0x0055E3D5u, 0x0055F774u,
    0x0059D7C5u, 0x0059D808u, 0x0062C284u, 0x0062DE04u, 0x007A2A45u,
    0x007A2B27u, 0x007A2B85u, 0x007A2C49u, 0x007A2CA5u, 0x007A2F66u,
    0x007A2FCBu, 0x007A30CEu, 0x007A31A8u, 0x007A31E1u, 0x007A32AAu,
    0x007A33F4u, 0x007A3D09u, 0x007A3E77u, 0x007A3EF9u, 0x007A3F9Bu,
    0x007A41B4u, 0x007A4218u,
};

bool VerifyDwordAt(std::uintptr_t addr, std::uint32_t expected) {
    std::uint8_t bytes[4]{};
    std::memcpy(bytes, &expected, sizeof(bytes));
    return VerifyMemoryBytes(reinterpret_cast<const void*>(addr), bytes, sizeof(bytes));
}

bool PatchDwordAt(const char* name, std::uintptr_t addr, std::uint32_t expected, std::uint32_t replacement) {
    std::uint8_t exp_bytes[4]{};
    std::uint8_t rep_bytes[4]{};
    std::memcpy(exp_bytes, &expected, sizeof(exp_bytes));
    std::memcpy(rep_bytes, &replacement, sizeof(rep_bytes));
    return GlobalPatchGuard().VerifyAndPatchBytes(name, addr, exp_bytes, sizeof(exp_bytes), rep_bytes, sizeof(rep_bytes));
}

bool ExpandAssetEntryPool() {
    // Atomic pre-verification of all 32 retail immediate sites before any write.
    for (std::uintptr_t site : kAssetEntryPoolBasePatchSites) {
        if (!VerifyDwordAt(site, kStockEntryPoolBase)) {
            log::Warn("pools", "g_assetEntryPool mismatch at 0x%08X; keeping stock 32767 entry pool",
                      static_cast<unsigned int>(site));
            return false;
        }
    }
    if (!VerifyDwordAt(0x007A28E1u, kStockEntryPoolFirst) ||
        !VerifyDwordAt(0x007A28F2u, kStockEntryPoolFirst) ||
        !VerifyDwordAt(0x007A28F8u, kStockEntryPoolBase) ||
        !VerifyDwordAt(0x007A2900u, kStockEntryPoolLoopEnd) ||
        !VerifyDwordAt(0x007A2908u, kStockEntryPoolLast)) {
        log::Warn("pools", "DB_InitAssetEntryPool loop mismatch; keeping stock 32767 entry pool");
        return false;
    }

    void* new_pool = std::calloc(kExpandedAssetEntryPoolSlots, 16u);
    if (!new_pool) {
        log::Warn("pools", "calloc(%u * 16) failed for g_assetEntryPool; keeping stock 32767",
                  kExpandedAssetEntryPoolSlots);
        return false;
    }

    const auto new_base = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(new_pool));
    const std::uint32_t new_first = new_base + 0x10u;
    const std::uint32_t new_loop_end = kExpandedAssetEntryPoolCapacity * 16u; // 0x000FFFD0
    const std::uint32_t new_last = new_base + new_loop_end;

    for (std::uintptr_t site : kAssetEntryPoolBasePatchSites) {
        PatchDwordAt("g_assetEntryPool_ref", site, kStockEntryPoolBase, new_base);
    }
    PatchDwordAt("g_assetEntryPool_init_head", 0x007A28E1u, kStockEntryPoolFirst, new_first);
    PatchDwordAt("g_assetEntryPool_init_lea",  0x007A28F2u, kStockEntryPoolFirst, new_first);
    PatchDwordAt("g_assetEntryPool_init_mov",  0x007A28F8u, kStockEntryPoolBase,  new_base);
    PatchDwordAt("g_assetEntryPool_init_cmp",  0x007A2900u, kStockEntryPoolLoopEnd, new_loop_end);
    PatchDwordAt("g_assetEntryPool_init_tail", 0x007A2908u, kStockEntryPoolLast,  new_last);

    g_summary.asset_entry_pool_expanded = true;
    g_summary.asset_entry_pool_capacity = kExpandedAssetEntryPoolCapacity;
    g_summary.asset_entry_pool_base = reinterpret_cast<std::uintptr_t>(new_pool);
    log::Info("pools", "asset_entry_pool expanded base=0x%08X entries=%u (stock=%u)",
              new_base, kExpandedAssetEntryPoolCapacity, kStockAssetEntryPoolCapacity);
    return true;
}
#endif

} // namespace

const PoolSpec* GetPoolSpecs() {
    return kPoolSpecs;
}

const PoolSpec* GetPoolSpec(int type) {
    if (type < 0 || type >= kAssetTypeCount) return nullptr;
    return &kPoolSpecs[type];
}

const PoolSpec* FindPoolSpecByName(std::string_view name) {
    if (const char* alias = CanonicalAlias(name)) {
        name = alias;
    }
    for (const auto& spec : kPoolSpecs) {
        if (EqualsIgnoreCaseAscii(spec.name, name)) {
            return &spec;
        }
    }
    return nullptr;
}

std::uint32_t ResolvePoolCapacity(int type, const Config& cfg,
                                  const manifest::ModManifest* mod_manifest) {
    const PoolSpec* spec = GetPoolSpec(type);
    if (!spec) return 0;
    if (!spec->expandable) return spec->stock_capacity;

    std::uint32_t desired = spec->default_capacity;

    const std::string lower_name = ToLowerAscii(spec->name);
    if (auto it = cfg.pool_overrides.find(lower_name); it != cfg.pool_overrides.end()) {
        desired = it->second;
    } else {
        // Check aliases in INI [Pools] overrides
        for (const auto& [k, v] : cfg.pool_overrides) {
            const PoolSpec* matched = FindPoolSpecByName(k);
            if (matched && matched->type == type) {
                desired = v;
                break;
            }
        }
    }

    // Merge optional lmse.json pool_requests (never shrinks user's INI override)
    if (mod_manifest && mod_manifest->present && mod_manifest->valid) {
        if (auto it = mod_manifest->pool_requests.find(lower_name);
            it != mod_manifest->pool_requests.end()) {
            desired = (std::max)(desired, it->second);
        } else {
            for (const auto& [k, v] : mod_manifest->pool_requests) {
                const PoolSpec* matched = FindPoolSpecByName(k);
                if (matched && matched->type == type) {
                    desired = (std::max)(desired, v);
                    break;
                }
            }
        }
    }

    return std::clamp<std::uint32_t>(desired, spec->stock_capacity, spec->max_safe_capacity);
}

std::size_t ComputePoolAllocationBytes(int type, std::uint32_t capacity) {
    const PoolSpec* spec = GetPoolSpec(type);
    if (!spec || capacity == 0 || spec->entry_stride == 0) return 0;
    return static_cast<std::size_t>(spec->header_offset) +
           static_cast<std::size_t>(capacity) * static_cast<std::size_t>(spec->entry_stride);
}

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
void InstallPoolExpansions() {
    if (g_summary.applied) return;

    const auto& exe = VerifyCurrentExecutable();
    if (!exe.is_supported_blackops || exe.image_base != kRetailBlackOpsImageBase) {
        log::Warn("pools", "skipping XAsset pool expansions: executable not pinned retail BlackOps.exe");
        return;
    }

    ExpandAssetEntryPool();

    auto* pool_ptrs = reinterpret_cast<void**>(kDbXAssetPoolTable);
    auto* pool_sizes = reinterpret_cast<std::uint32_t*>(kDbPoolSizeTable);
    const Config& cfg = GetConfig();
    const manifest::ModManifest& active_manifest = manifest::GetActiveManifest();

    std::uint32_t expanded_count = 0;
    for (int type = 0; type < kAssetTypeCount; ++type) {
        const PoolSpec& spec = kPoolSpecs[type];
        if (!spec.expandable) continue;

        const std::uint32_t target = ResolvePoolCapacity(type, cfg, &active_manifest);
        if (target <= spec.stock_capacity) continue;

        // Pre-verify indexed helper sites for xmodel, material, and image before reallocating.
        if (type == 5) {
            if (!VerifyDwordAt(0x0047298Bu, 0x00DAAB54u) || !VerifyDwordAt(0x004F3E36u, 0x00DAAB54u)) {
                log::Warn("pools", "xmodel index helper signature mismatch; skipping xmodel expansion");
                continue;
            }
        } else if (type == 6) {
            if (!VerifyDwordAt(0x0052C28Bu, 0x00E9B6C8u) || !VerifyDwordAt(0x005FB286u, 0x00E9B6C8u)) {
                log::Warn("pools", "material index helper signature mismatch; skipping material expansion");
                continue;
            }
        } else if (type == 8) {
            if (!VerifyDwordAt(0x004561D8u, 0x00E72C94u) || !VerifyDwordAt(0x005A1DC6u, 0x00E72C94u)) {
                log::Warn("pools", "image index helper signature mismatch; skipping image expansion");
                continue;
            }
        }

        const std::size_t alloc_bytes = ComputePoolAllocationBytes(type, target);
        void* mem = _aligned_malloc(alloc_bytes, 16u);
        if (!mem) {
            log::Warn("pools", "allocation failed for pool '%s' (%u entries, %u bytes); keeping stock %u",
                      spec.name, target, static_cast<unsigned int>(alloc_bytes), spec.stock_capacity);
            continue;
        }
        std::memset(mem, 0, alloc_bytes);

        pool_ptrs[type] = mem;
        pool_sizes[type] = target;

        const auto entries_addr = static_cast<std::uint32_t>(
            reinterpret_cast<std::uintptr_t>(mem) + spec.header_offset);
        if (type == 5) {
            PatchDwordAt("DB_GetXModelAtIndex", 0x0047298Bu, 0x00DAAB54u, entries_addr);
            PatchDwordAt("DB_GetXModelIndex",   0x004F3E36u, 0x00DAAB54u, entries_addr);
        } else if (type == 6) {
            PatchDwordAt("DB_GetMaterialAtIndex", 0x0052C28Bu, 0x00E9B6C8u, entries_addr);
            PatchDwordAt("DB_GetMaterialIndex",   0x005FB286u, 0x00E9B6C8u, entries_addr);
        } else if (type == 8) {
            PatchDwordAt("DB_GetImageAtIndex", 0x004561D8u, 0x00E72C94u, entries_addr);
            PatchDwordAt("DB_GetImageIndex",   0x005A1DC6u, 0x00E72C94u, entries_addr);
        }

        ++expanded_count;
    }

    g_summary.applied = true;
    g_summary.expanded_pool_count = expanded_count;
    log::Info("pools", "expanded_pools=%u asset_entry_pool=%u rawfile=%u fx=%u xanim=%u xmodel=%u material=%u image=%u localize=%u stringtable=%u",
              expanded_count,
              g_summary.asset_entry_pool_capacity,
              pool_sizes[36], pool_sizes[28], pool_sizes[4],
              pool_sizes[5], pool_sizes[6], pool_sizes[8],
              pool_sizes[23], pool_sizes[37]);
}

ExpansionSummary GetExpansionSummary() {
    return g_summary;
}

std::uint32_t GetAssetEntryPoolCapacity() {
    return g_summary.asset_entry_pool_capacity;
}

std::uintptr_t GetAssetEntryPoolBase() {
    return g_summary.asset_entry_pool_base;
}
#endif

} // namespace se::pools
