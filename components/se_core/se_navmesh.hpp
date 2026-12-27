#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace se::navmesh {

inline constexpr std::uint16_t kNavFlagWalk = 0x0001u;
inline constexpr std::uint16_t SE_NAV_FLAG_BLOCKED = 0x8000u;

inline constexpr std::size_t kMaxObstacles = 256u;
inline constexpr int kMaxGridDim = 64;
inline constexpr int kMaxSearchNodes = 4096;
inline constexpr int kMaxPathPolys = 1024;
inline constexpr int kMaxStraightPath = 256;
inline constexpr std::size_t kMaxNavFileBytes = 32u * 1024u * 1024u; // 32 MiB cap

struct NavVec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct NavRaycastResult {
    bool hit = false;
    float t = 1.0f;
    NavVec3 hitPos{};
    NavVec3 hitNormal{};
};

struct NavStats {
    bool loaded = false;
    std::uint32_t polyCount = 0u;
    std::uint32_t tileCount = 0u;
    std::uint32_t obstacleCount = 0u;
    std::uint32_t blockedPolyCount = 0u;
};

// Exact, lossless coordinate transforms between BO1 Z-up (X, Y, Z)
// and Detour Y-up (X, Z, Y). Alias-safe when in == out.
inline void Bo1ToDetour(const float inBo1[3], float outDt[3]) noexcept {
    const float x = inBo1[0];
    const float y = inBo1[1];
    const float z = inBo1[2];
    outDt[0] = x;
    outDt[1] = z;
    outDt[2] = y;
}

inline void DetourToBo1(const float inDt[3], float outBo1[3]) noexcept {
    const float x = inDt[0];
    const float y = inDt[1];
    const float z = inDt[2];
    outBo1[0] = x;
    outBo1[1] = z;
    outBo1[2] = y;
}

// Lock-free atomic fast-path (zero overhead when no mesh is loaded).
bool IsLoaded() noexcept;

// Builds a genuine Detour dtNavMesh box grid in BO1 Z-up coordinates.
// Capped safely to kMaxGridDim x kMaxGridDim cells (auto-scaling cellSize if needed).
bool BuildBoxGrid(const float mins[3], const float maxs[3], float cellSize);

// Loads a binary Detour navmesh file (either standard RecastDemo/T5-Studio MSET
// multi-tile format OR single-tile dtMeshHeader DT_NAVMESH_MAGIC format).
// Strictly sandboxed inside active mod userdata/ or mod root via se::sfs.
bool LoadMeshFile(const std::filesystem::path& sandboxRoot,
                  std::string_view relNavPath,
                  std::string* outError = nullptr);

// Saves the currently loaded Detour navmesh in standard MSET binary format
// (with clean unblocked base flags) inside the writable sandbox root.
bool SaveMeshFile(const std::filesystem::path& sandboxRoot,
                  std::string_view relNavPath,
                  std::string* outError = nullptr);

// Saves the first tile of the currently loaded navmesh as a raw single-tile
// DT_NAVMESH_MAGIC binary file inside the writable sandbox root.
bool SaveSingleTileFile(const std::filesystem::path& sandboxRoot,
                        std::string_view relNavPath,
                        std::string* outError = nullptr);

// Dynamic AABB obstacle carving (keyed by string id, up to kMaxObstacles).
// Updates intersecting polygon SE_NAV_FLAG_BLOCKED flags immediately via dtNavMesh::setPolyFlags.
bool AddObstacle(std::string_view id, const float mins[3], const float maxs[3]);
bool RemoveObstacle(std::string_view id);
void ClearObstacles();

// Navigation queries (all inputs and outputs in BO1 Z-up world coordinates).
bool FindPath(const float start[3],
              const float end[3],
              std::vector<NavVec3>& outWaypoints,
              std::uint16_t includeFlags = 0xFFFFu);

bool Raycast(const float start[3],
             const float end[3],
             NavRaycastResult& outResult,
             std::uint16_t includeFlags = 0xFFFFu);

bool FindNearestPoint(const float pos[3],
                      const float extents[3],
                      NavVec3& outPoint,
                      std::uint16_t includeFlags = 0xFFFFu);

NavStats GetStats();

// Frees dtNavMeshQuery, dtNavMesh, and clears all obstacle state cleanly.
void ResetAll();

} // namespace se::navmesh
