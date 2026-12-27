#include "se_spatial.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <utility>

namespace se::spatial {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;

bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr &&
           std::isfinite(v[0]) &&
           std::isfinite(v[1]) &&
           std::isfinite(v[2]);
}

bool MatchesCategory(std::uint32_t entityMask, std::uint32_t queryMask) noexcept {
    if (queryMask == kCategoryAny) return true;
    return (entityMask & queryMask) != 0u;
}

std::int32_t QuantizeCoord(float value, float invCellSize) noexcept {
    const double scaled = std::floor(static_cast<double>(value) * static_cast<double>(invCellSize));
    const double clamped = std::clamp(
        scaled,
        static_cast<double>(std::numeric_limits<std::int32_t>::min() + 1),
        static_cast<double>(std::numeric_limits<std::int32_t>::max() - 1));
    return static_cast<std::int32_t>(clamped);
}

std::string ToLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool ContainsAny(std::string_view haystack, std::initializer_list<std::string_view> needles) {
    if (haystack.empty()) return false;
    for (std::string_view n : needles) {
        if (!n.empty() && haystack.find(n) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

bool StartsWith(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0u, prefix.size()) == prefix;
}

bool EndsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

float NormalizeYawDeg(float yaw) noexcept {
    if (!std::isfinite(yaw)) return 0.0f;
    float y = std::fmod(yaw, 360.0f);
    if (y < 0.0f) y += 360.0f;
    return y;
}

} // namespace

SpatialHash::SpatialHash(float cellSize) {
    SetCellSize(cellSize);
}

void SpatialHash::SetCellSize(float cellSize) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!std::isfinite(cellSize) || cellSize < 1.0f) {
        cellSize_ = kDefaultCellSize;
    } else {
        cellSize_ = cellSize;
    }
    invCellSize_ = 1.0f / cellSize_;

    // Re-bucket existing entities if any are present.
    cellHeads_.clear();
    nextInCell_.assign(entities_.size(), -1);
    cellHeads_.reserve(entities_.size());
    for (std::size_t i = 0u; i < entities_.size(); ++i) {
        const auto& e = entities_[i];
        const CellKey key = CoordToCellLocked(e.origin[0], e.origin[1], e.origin[2]);
        auto it = cellHeads_.find(key);
        if (it == cellHeads_.end()) {
            cellHeads_.emplace(key, static_cast<std::int32_t>(i));
        } else {
            nextInCell_[i] = it->second;
            it->second = static_cast<std::int32_t>(i);
        }
    }
}

float SpatialHash::GetCellSize() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return cellSize_;
}

SpatialHash::CellKey SpatialHash::CoordToCellLocked(float x, float y, float z) const noexcept {
    return CellKey{
        QuantizeCoord(x, invCellSize_),
        QuantizeCoord(y, invCellSize_),
        QuantizeCoord(z, invCellSize_)
    };
}

void SpatialHash::Rebuild(const std::vector<SpatialEntity>& ents) {
    std::lock_guard<std::mutex> lock(mutex_);
    entities_.clear();
    entities_.reserve(ents.size());
    for (const auto& e : ents) {
        if (IsFiniteVec3(e.origin)) {
            entities_.push_back(e);
        }
    }

    cellHeads_.clear();
    nextInCell_.assign(entities_.size(), -1);
    cellHeads_.reserve(entities_.size());

    for (std::size_t i = 0u; i < entities_.size(); ++i) {
        const auto& e = entities_[i];
        const CellKey key = CoordToCellLocked(e.origin[0], e.origin[1], e.origin[2]);
        auto it = cellHeads_.find(key);
        if (it == cellHeads_.end()) {
            cellHeads_.emplace(key, static_cast<std::int32_t>(i));
        } else {
            nextInCell_[i] = it->second;
            it->second = static_cast<std::int32_t>(i);
        }
    }
    entityCount_.store(entities_.size(), std::memory_order_release);
}

void SpatialHash::Clear() {
    if (entityCount_.load(std::memory_order_acquire) == 0u) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    entities_.clear();
    nextInCell_.clear();
    cellHeads_.clear();
    entityCount_.store(0u, std::memory_order_release);
}

std::size_t SpatialHash::EntityCount() const noexcept {
    return entityCount_.load(std::memory_order_acquire);
}

std::size_t SpatialHash::CellCount() const noexcept {
    if (entityCount_.load(std::memory_order_acquire) == 0u) return 0u;
    std::lock_guard<std::mutex> lock(mutex_);
    return cellHeads_.size();
}

bool SpatialHash::IsEmpty() const noexcept {
    return entityCount_.load(std::memory_order_acquire) == 0u;
}

void SpatialHash::CollectRadiusLocked(const float origin[3],
                                      float radius,
                                      std::uint32_t categoryMask,
                                      std::vector<SpatialQueryHit>& outHits) const {
    outHits.clear();
    if (entities_.empty() || !IsFiniteVec3(origin) || std::isnan(radius) || radius < 0.0f) {
        return;
    }

    const bool infiniteRadius = std::isinf(radius);
    const double radiusSq = infiniteRadius
        ? std::numeric_limits<double>::infinity()
        : (static_cast<double>(radius) * static_cast<double>(radius));

    auto tryAddEntity = [&](const SpatialEntity& e) {
        if (!MatchesCategory(e.categoryMask, categoryMask)) return;
        const double dx = static_cast<double>(e.origin[0]) - static_cast<double>(origin[0]);
        const double dy = static_cast<double>(e.origin[1]) - static_cast<double>(origin[1]);
        const double dz = static_cast<double>(e.origin[2]) - static_cast<double>(origin[2]);
        const double dSq = dx * dx + dy * dy + dz * dz;
        if (dSq <= radiusSq) {
            SpatialQueryHit hit;
            hit.entity = e;
            hit.distSq = static_cast<float>(dSq);
            hit.dist = static_cast<float>(std::sqrt(dSq));
            outHits.push_back(std::move(hit));
        }
    };

    bool linearFallback = infiniteRadius;
    std::int32_t minX = 0, maxX = 0, minY = 0, maxY = 0, minZ = 0, maxZ = 0;

    if (!linearFallback) {
        minX = QuantizeCoord(origin[0] - radius, invCellSize_);
        maxX = QuantizeCoord(origin[0] + radius, invCellSize_);
        minY = QuantizeCoord(origin[1] - radius, invCellSize_);
        maxY = QuantizeCoord(origin[1] + radius, invCellSize_);
        minZ = QuantizeCoord(origin[2] - radius, invCellSize_);
        maxZ = QuantizeCoord(origin[2] + radius, invCellSize_);

        const std::int64_t spanX = static_cast<std::int64_t>(maxX) - static_cast<std::int64_t>(minX) + 1;
        const std::int64_t spanY = static_cast<std::int64_t>(maxY) - static_cast<std::int64_t>(minY) + 1;
        const std::int64_t spanZ = static_cast<std::int64_t>(maxZ) - static_cast<std::int64_t>(minZ) + 1;
        const std::int64_t threshold = static_cast<std::int64_t>(entities_.size()) * 2 + 64;

        if (spanX <= 0 || spanY <= 0 || spanZ <= 0 ||
            spanX > threshold ||
            spanY > threshold ||
            spanZ > threshold ||
            (spanX * spanY) > threshold ||
            (spanX * spanY * spanZ) > threshold) {
            linearFallback = true;
        }
    }

    if (linearFallback) {
        for (const auto& e : entities_) {
            tryAddEntity(e);
        }
        return;
    }

    for (std::int32_t cz = minZ; cz <= maxZ; ++cz) {
        for (std::int32_t cy = minY; cy <= maxY; ++cy) {
            for (std::int32_t cx = minX; cx <= maxX; ++cx) {
                auto it = cellHeads_.find(CellKey{cx, cy, cz});
                if (it == cellHeads_.end()) continue;
                for (std::int32_t idx = it->second; idx >= 0; idx = nextInCell_[static_cast<std::size_t>(idx)]) {
                    tryAddEntity(entities_[static_cast<std::size_t>(idx)]);
                }
            }
        }
    }
}

std::vector<SpatialQueryHit> SpatialHash::QueryRadius(const float origin[3],
                                                      float radius,
                                                      std::uint32_t categoryMask) const {
    std::vector<SpatialQueryHit> hits;
    if (entityCount_.load(std::memory_order_acquire) == 0u) return hits;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        CollectRadiusLocked(origin, radius, categoryMask, hits);
    }

    std::sort(hits.begin(), hits.end(), [](const SpatialQueryHit& a, const SpatialQueryHit& b) {
        if (a.distSq != b.distSq) return a.distSq < b.distSq;
        return a.entity.entNum < b.entity.entNum;
    });
    return hits;
}

std::vector<SpatialQueryHit> SpatialHash::GetNearest(const float origin[3],
                                                     std::size_t maxCount,
                                                     float maxDist,
                                                     std::uint32_t categoryMask) const {
    std::vector<SpatialQueryHit> hits;
    if (maxCount == 0u || entityCount_.load(std::memory_order_acquire) == 0u) return hits;

    hits = QueryRadius(origin, maxDist, categoryMask);
    if (hits.size() > maxCount) {
        hits.resize(maxCount);
    }
    return hits;
}

std::vector<SpatialQueryHit> SpatialHash::GetVisibleInFov(const float eyeOrigin[3],
                                                          float radius,
                                                          float fovDeg,
                                                          const float forwardDir[3],
                                                          std::uint32_t categoryMask,
                                                          const LosPredicate& losPredicate) const {
    std::vector<SpatialQueryHit> candidates;
    if (entityCount_.load(std::memory_order_acquire) == 0u) return candidates;
    if (!IsFiniteVec3(eyeOrigin) || !IsFiniteVec3(forwardDir) ||
        !std::isfinite(fovDeg) || fovDeg <= 0.0f) {
        return candidates;
    }

    const double fx = static_cast<double>(forwardDir[0]);
    const double fy = static_cast<double>(forwardDir[1]);
    const double fz = static_cast<double>(forwardDir[2]);
    const double fLen = std::sqrt(fx * fx + fy * fy + fz * fz);
    if (fLen < 1e-8) {
        return candidates;
    }
    const double fnx = fx / fLen;
    const double fny = fy / fLen;
    const double fnz = fz / fLen;

    const bool fullSphere = (fovDeg >= 360.0f);
    const double halfRad = static_cast<double>(std::clamp(fovDeg, 0.0f, 360.0f)) * 0.5 * static_cast<double>(kDegToRad);
    const double cosHalfFov = std::cos(halfRad);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        CollectRadiusLocked(eyeOrigin, radius, categoryMask, candidates);
    }

    std::vector<SpatialQueryHit> inCone;
    inCone.reserve(candidates.size());
    for (auto& hit : candidates) {
        if (!fullSphere && hit.distSq > 1e-8f) {
            const double dx = static_cast<double>(hit.entity.origin[0]) - static_cast<double>(eyeOrigin[0]);
            const double dy = static_cast<double>(hit.entity.origin[1]) - static_cast<double>(eyeOrigin[1]);
            const double dz = static_cast<double>(hit.entity.origin[2]) - static_cast<double>(eyeOrigin[2]);
            const double invDist = 1.0 / std::sqrt(dx * dx + dy * dy + dz * dz);
            const double dot = (dx * fnx + dy * fny + dz * fnz) * invDist;
            if (dot < cosHalfFov - 1e-6) {
                continue;
            }
        }
        inCone.push_back(std::move(hit));
    }

    std::sort(inCone.begin(), inCone.end(), [](const SpatialQueryHit& a, const SpatialQueryHit& b) {
        if (a.distSq != b.distSq) return a.distSq < b.distSq;
        return a.entity.entNum < b.entity.entNum;
    });

    if (!losPredicate) {
        return inCone;
    }

    std::vector<SpatialQueryHit> visible;
    visible.reserve(inCone.size());
    for (auto& hit : inCone) {
        if (losPredicate(eyeOrigin, hit.entity)) {
            visible.push_back(std::move(hit));
        }
    }
    return visible;
}

SpatialHash& GlobalSpatialHash() {
    static SpatialHash instance(kDefaultCellSize);
    return instance;
}

void ResetAll() {
    GlobalSpatialHash().Clear();
}

bool HasSpatialEntities() noexcept {
    return !GlobalSpatialHash().IsEmpty();
}

// =========================================================================
// World Anchor Classifier & Safe Placement Solver
// =========================================================================

std::string ClassifyAnchorKind(std::string_view classname,
                               std::string_view targetname,
                               std::string_view scriptNoteworthy) {
    const std::string cls = ToLowerAscii(classname);
    const std::string tgt = ToLowerAscii(targetname);
    const std::string note = ToLowerAscii(scriptNoteworthy);

    // 1. Vending / Perk machines / Pack-a-Punch
    if (ContainsAny(tgt, {"vending_", "zombie_vending", "pack_a_punch", "packapunch", "pap_machine"}) ||
        ContainsAny(note, {"vending_", "zombie_vending", "specialty_", "pack_a_punch", "packapunch"})) {
        return "vending";
    }

    // 2. Power switch
    if (ContainsAny(tgt, {"use_elec_switch", "elec_switch", "power_switch", "zombie_power",
                          "power_trigger", "master_switch", "power_on"}) ||
        ContainsAny(note, {"use_elec_switch", "elec_switch", "power_switch", "zombie_power", "power_on"})) {
        return "power";
    }

    // 3. Mystery Box / Magic Box
    if (ContainsAny(tgt, {"treasure_chest", "magic_box", "mystery_box", "chest_use", "start_chest"}) ||
        ContainsAny(note, {"treasure_chest", "magic_box", "mystery_box", "chest_use"})) {
        return "box";
    }

    // 4. Wallbuys / Chalk weapons
    if (ContainsAny(tgt, {"weapon_upgrade", "wallbuy", "wall_weapon", "chalk_weapon", "weapon_buy"}) ||
        ContainsAny(note, {"weapon_upgrade", "wallbuy", "wall_weapon", "chalk_weapon", "weapon_buy"})) {
        return "wallbuys";
    }

    // 5. Buyable doors & debris
    if (ContainsAny(tgt, {"zombie_door", "zombie_airlock_buy", "zombie_debris",
                          "buyable_door", "door_buy", "zombie_elevator_buy"}) ||
        ContainsAny(note, {"zombie_door", "zombie_debris", "buyable_door", "door_buy"})) {
        return "doors";
    }

    // 6. Player spawn room / initial spawn structs (checked before generic spawners)
    if (StartsWith(cls, "info_player_") ||
        ContainsAny(tgt, {"initial_spawn", "player_respawn", "spawn_room", "start_spawn"}) ||
        ContainsAny(note, {"initial_spawn", "player_respawn", "spawn_room", "start_spawn"})) {
        return "spawn_room";
    }

    // 7. Enemy / Zombie / Dog / Riser spawners
    if (StartsWith(cls, "actor_zombie") || StartsWith(cls, "actor_dog") ||
        ContainsAny(tgt, {"zombie_spawner", "dog_spawner", "riser_location", "spawner",
                          "find_flesh", "exterior_goal"}) ||
        ContainsAny(note, {"zombie_spawner", "dog_spawner", "riser_location", "spawner",
                           "find_flesh", "exterior_goal"})) {
        return "spawners";
    }

    // 8. Zone volumes
    if (ContainsAny(tgt, {"zone_volume", "zombie_zone", "_zone"}) ||
        EndsWith(tgt, "zone") ||
        ContainsAny(note, {"zone_volume", "zombie_zone", "_zone"}) ||
        (cls == "info_volume" && (ContainsAny(tgt, {"zone"}) || ContainsAny(note, {"zone"})))) {
        return "zones";
    }

    return {};
}

SafePlacementResult FindSafePlacementNear(const float origin[3],
                                          float minRadius,
                                          float maxRadius,
                                          float clearanceRadius,
                                          const TraceFloorFn& traceFloor,
                                          const TraceClearanceFn& traceClearance,
                                          const NearestPathnodeFn& nearestPathnode) {
    SafePlacementResult best;
    if (!IsFiniteVec3(origin) ||
        !std::isfinite(minRadius) || !std::isfinite(maxRadius) || !std::isfinite(clearanceRadius) ||
        minRadius < 0.0f || maxRadius < minRadius || clearanceRadius < 0.0f) {
        return best;
    }

    constexpr float kMaxFloorStepZ = 128.0f;
    constexpr float kMaxNodeVerticalDelta = 96.0f;
    const float maxNodeDistSq = std::pow(std::max(256.0f, maxRadius + clearanceRadius), 2.0f);

    const float span = maxRadius - minRadius;
    const float radialStep = std::max(16.0f, clearanceRadius * 0.5f);
    const int ringCount = (span <= 1e-3f) ? 1 : (std::clamp(static_cast<int>(std::ceil(span / radialStep)) + 1, 2, 12));
    constexpr int kAngleSamples = 16;

    float bestScore = std::numeric_limits<float>::infinity();

    for (int rIdx = 0; rIdx < ringCount; ++rIdx) {
        const float t = (ringCount == 1) ? 0.0f : (static_cast<float>(rIdx) / static_cast<float>(ringCount - 1));
        const float r = minRadius + span * t;
        const int angleCount = (r <= 1e-3f) ? 1 : kAngleSamples;

        for (int aIdx = 0; aIdx < angleCount; ++aIdx) {
            const float angleRad = (2.0f * kPi * static_cast<float>(aIdx)) / static_cast<float>(angleCount);
            float cand[3]{
                origin[0] + std::cos(angleRad) * r,
                origin[1] + std::sin(angleRad) * r,
                origin[2]
            };

            // 1. Floor snap
            if (traceFloor) {
                float floorZ = cand[2];
                if (!traceFloor(cand, floorZ) || !std::isfinite(floorZ)) {
                    continue;
                }
                if (std::fabs(floorZ - origin[2]) > kMaxFloorStepZ) {
                    continue;
                }
                cand[2] = floorZ;
            }

            // 2. Wall / obstacle clearance
            if (traceClearance && !traceClearance(cand, clearanceRadius)) {
                continue;
            }

            // 3. Pathnode reachability
            float nodeDistSq = 0.0f;
            if (nearestPathnode) {
                float nodePos[3]{0.0f, 0.0f, 0.0f};
                if (!nearestPathnode(cand, nodePos) || !IsFiniteVec3(nodePos)) {
                    continue;
                }
                if (std::fabs(nodePos[2] - cand[2]) > kMaxNodeVerticalDelta) {
                    continue;
                }
                const float ndx = nodePos[0] - cand[0];
                const float ndy = nodePos[1] - cand[1];
                const float ndz = nodePos[2] - cand[2];
                nodeDistSq = ndx * ndx + ndy * ndy + ndz * ndz;
                if (nodeDistSq > maxNodeDistSq) {
                    continue;
                }
            }

            // 4. Score: prefer closer radius and closer reachable pathnode
            const float score = r + 0.25f * std::sqrt(nodeDistSq);
            if (score < bestScore) {
                // 5. Compute facing yaw: outward from nearest blocked wall neighbor, or toward anchor origin
                float outX = 0.0f;
                float outY = 0.0f;
                bool hasWallNeighbor = false;

                if (traceClearance && clearanceRadius > 0.0f) {
                    const float probeDist = std::max(16.0f, clearanceRadius * 1.5f);
                    const float probeRad = std::max(4.0f, clearanceRadius * 0.25f);
                    for (int d = 0; d < 8; ++d) {
                        const float dirRad = (2.0f * kPi * static_cast<float>(d)) / 8.0f;
                        const float dx = std::cos(dirRad);
                        const float dy = std::sin(dirRad);
                        const float probePos[3]{
                            cand[0] + dx * probeDist,
                            cand[1] + dy * probeDist,
                            cand[2]
                        };
                        if (!traceClearance(probePos, probeRad)) {
                            hasWallNeighbor = true;
                            outX -= dx;
                            outY -= dy;
                        }
                    }
                }

                float yawDeg = 0.0f;
                if (hasWallNeighbor && (outX * outX + outY * outY) > 1e-4f) {
                    yawDeg = std::atan2(outY, outX) * kRadToDeg;
                } else {
                    const float toAnchorX = origin[0] - cand[0];
                    const float toAnchorY = origin[1] - cand[1];
                    if ((toAnchorX * toAnchorX + toAnchorY * toAnchorY) > 1e-4f) {
                        yawDeg = std::atan2(toAnchorY, toAnchorX) * kRadToDeg;
                    }
                }

                bestScore = score;
                best.found = true;
                best.origin[0] = cand[0];
                best.origin[1] = cand[1];
                best.origin[2] = cand[2];
                best.yaw = NormalizeYawDeg(yawDeg);
            }
        }
    }

    return best;
}

} // namespace se::spatial
