#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace se::spatial {

inline constexpr float kDefaultCellSize = 256.0f;
inline constexpr std::uint32_t kCategoryAny = 0u;
inline constexpr std::uint32_t kCategoryPlayer = 1u << 0;
inline constexpr std::uint32_t kCategoryActor = 1u << 1;
inline constexpr std::uint32_t kCategoryItem = 1u << 2;
inline constexpr std::uint32_t kCategoryTrigger = 1u << 3;
inline constexpr std::uint32_t kCategoryStruct = 1u << 4;
inline constexpr std::uint32_t kCategoryAnchor = 1u << 5;
inline constexpr std::uint32_t kCategoryCustom = 1u << 6;

struct SpatialEntity {
    int entNum = -1;
    std::uint32_t categoryMask = 0u;
    float origin[3]{0.0f, 0.0f, 0.0f};
    std::string classname;
    std::string targetname;
};

struct SpatialQueryHit {
    SpatialEntity entity;
    float distSq = 0.0f;
    float dist = 0.0f;
};

using LosPredicate = std::function<bool(const float eyeOrigin[3], const SpatialEntity& target)>;

class SpatialHash {
public:
    explicit SpatialHash(float cellSize = kDefaultCellSize);

    void SetCellSize(float cellSize);
    float GetCellSize() const noexcept;

    // Fast O(N) rebuild using an intrusive linked bucket array (no per-cell heap allocs).
    void Rebuild(const std::vector<SpatialEntity>& ents);
    void Clear();

    std::size_t EntityCount() const noexcept;
    std::size_t CellCount() const noexcept;
    bool IsEmpty() const noexcept;

    std::vector<SpatialQueryHit> QueryRadius(const float origin[3],
                                             float radius,
                                             std::uint32_t categoryMask = kCategoryAny) const;

    std::vector<SpatialQueryHit> GetNearest(const float origin[3],
                                            std::size_t maxCount,
                                            float maxDist,
                                            std::uint32_t categoryMask = kCategoryAny) const;

    std::vector<SpatialQueryHit> GetVisibleInFov(const float eyeOrigin[3],
                                                 float radius,
                                                 float fovDeg,
                                                 const float forwardDir[3],
                                                 std::uint32_t categoryMask = kCategoryAny,
                                                 const LosPredicate& losPredicate = {}) const;

private:
    struct CellKey {
        std::int32_t x = 0;
        std::int32_t y = 0;
        std::int32_t z = 0;

        bool operator==(const CellKey& rhs) const noexcept {
            return x == rhs.x && y == rhs.y && z == rhs.z;
        }
    };

    struct CellKeyHash {
        std::size_t operator()(const CellKey& k) const noexcept {
            const std::uint64_t h1 = static_cast<std::uint64_t>(static_cast<std::uint32_t>(k.x)) * 73856093ull;
            const std::uint64_t h2 = static_cast<std::uint64_t>(static_cast<std::uint32_t>(k.y)) * 19349663ull;
            const std::uint64_t h3 = static_cast<std::uint64_t>(static_cast<std::uint32_t>(k.z)) * 83492791ull;
            return static_cast<std::size_t>(h1 ^ h2 ^ h3);
        }
    };

    CellKey CoordToCellLocked(float x, float y, float z) const noexcept;
    void CollectRadiusLocked(const float origin[3],
                             float radius,
                             std::uint32_t categoryMask,
                             std::vector<SpatialQueryHit>& outHits) const;

    mutable std::mutex mutex_;
    float cellSize_ = kDefaultCellSize;
    float invCellSize_ = 1.0f / kDefaultCellSize;
    std::vector<SpatialEntity> entities_;
    std::vector<std::int32_t> nextInCell_;
    std::unordered_map<CellKey, std::int32_t, CellKeyHash> cellHeads_;
    std::atomic<std::size_t> entityCount_{0u};
};

// Global spatial hash instance for the active map.
SpatialHash& GlobalSpatialHash();
void ResetAll();
bool HasSpatialEntities() noexcept;

// =========================================================================
// World Anchor Classifier & Safe Placement Solver
// =========================================================================

// Classifies BO1 Zombies entities into one of:
// "vending", "power", "box", "doors", "spawners", "wallbuys", "zones", "spawn_room"
// Returns empty string if entity does not match a known anchor category.
std::string ClassifyAnchorKind(std::string_view classname,
                               std::string_view targetname,
                               std::string_view scriptNoteworthy = {});

struct SafePlacementResult {
    bool found = false;
    float origin[3]{0.0f, 0.0f, 0.0f};
    float yaw = 0.0f;
};

using TraceFloorFn = std::function<bool(const float probePos[3], float& outFloorZ)>;
using TraceClearanceFn = std::function<bool(const float pos[3], float clearanceRadius)>;
using NearestPathnodeFn = std::function<bool(const float pos[3], float outNodePos[3])>;

SafePlacementResult FindSafePlacementNear(const float origin[3],
                                          float minRadius,
                                          float maxRadius,
                                          float clearanceRadius,
                                          const TraceFloorFn& traceFloor,
                                          const TraceClearanceFn& traceClearance,
                                          const NearestPathnodeFn& nearestPathnode);

} // namespace se::spatial
