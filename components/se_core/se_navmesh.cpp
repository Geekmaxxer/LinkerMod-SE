#include "se_navmesh.hpp"
#include "se_sandbox_fs.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <vector>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4100 4127 4244 4245 4389 4456 4457)
#endif
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wshadow"
#endif
#include "../shared/detour/DetourAlloc.h"
#include "../shared/detour/DetourCommon.h"
#include "../shared/detour/DetourNavMesh.h"
#include "../shared/detour/DetourNavMeshBuilder.h"
#include "../shared/detour/DetourNavMeshQuery.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace se::navmesh {
namespace {

constexpr int kNavMeshSetMagic = ('M' << 24) | ('S' << 16) | ('E' << 8) | 'T';
constexpr int kNavMeshSetVersion = 1;
constexpr int kMaxLoadedTiles = 4096;
constexpr int kMaxLoadedPolys = 65536;
constexpr int kMaxTileVerts = 65536;
constexpr unsigned int kMaxDetourTilePolyBits = 22u;
constexpr float kMaxGridSpanPerAxis = 1.0e6f;
constexpr float kMaxGridWorldCoord = 1.0e6f;
constexpr std::size_t kMaxObstacleIdLen = 128u;
constexpr float kDefaultHalfExtentsDt[3] = { 128.0f, 128.0f, 128.0f };
constexpr float kDefaultWalkableHeight = 72.0f;
constexpr float kDefaultWalkableRadius = 15.0f;
constexpr float kDefaultWalkableClimb = 18.0f;

struct NavMeshSetHeader {
    int magic;
    int version;
    int numTiles;
    dtNavMeshParams params;
};

struct NavMeshTileHeader {
    dtTileRef tileRef;
    int dataSize;
};

static_assert(sizeof(NavMeshSetHeader) == 40u, "NavMeshSetHeader must match RecastDemo MSET layout");
static_assert(sizeof(NavMeshTileHeader) == sizeof(dtTileRef) + sizeof(int),
              "NavMeshTileHeader must match RecastDemo MSET tile header layout");

struct ObstacleEntry {
    float dtMin[3]{0.0f, 0.0f, 0.0f};
    float dtMax[3]{0.0f, 0.0f, 0.0f};
    float xzQuad[12]{}; // 4 vertices (x, y, z) in Detour XZ plane for exact SAT overlap
};

struct CachedPoly {
    dtPolyRef ref = 0;
    int tileIndex = 0;
    int polyIndex = 0;
    std::uint16_t baseFlags = kNavFlagWalk;
    bool blocked = false;
    int vertCount = 0;
    float bmin[3]{0.0f, 0.0f, 0.0f};
    float bmax[3]{0.0f, 0.0f, 0.0f};
    float verts[DT_VERTS_PER_POLYGON * 3]{};
};

struct NavState {
    std::mutex mutex;
    dtNavMesh* navMesh = nullptr;
    dtNavMeshQuery* navQuery = nullptr;
    std::vector<CachedPoly> cachedPolys;
    std::unordered_map<std::string, ObstacleEntry> obstacles;
    std::uint32_t tileCount = 0u;
    std::uint32_t blockedPolyCount = 0u;

    ~NavState() {
        FreeLocked();
    }

    void FreeLocked() {
        if (navQuery) {
            dtFreeNavMeshQuery(navQuery);
            navQuery = nullptr;
        }
        if (navMesh) {
            dtFreeNavMesh(navMesh);
            navMesh = nullptr;
        }
        cachedPolys.clear();
        obstacles.clear();
        tileCount = 0u;
        blockedPolyCount = 0u;
    }
};

std::atomic<bool> g_loaded{false};

NavState& State() {
    static NavState s_state;
    return s_state;
}

bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr &&
           std::isfinite(v[0]) &&
           std::isfinite(v[1]) &&
           std::isfinite(v[2]);
}

bool IsReasonableWorldVec3(const float v[3]) noexcept {
    return IsFiniteVec3(v) &&
           std::fabs(v[0]) <= kMaxGridWorldCoord &&
           std::fabs(v[1]) <= kMaxGridWorldCoord &&
           std::fabs(v[2]) <= kMaxGridWorldCoord;
}

bool IsQueryBoxSafeForMesh(const dtNavMesh* mesh, const float center[3], const float ext[3]) noexcept {
    if (!mesh || !IsFiniteVec3(center) || !IsFiniteVec3(ext)) {
        return false;
    }
    const dtNavMeshParams* params = mesh->getParams();
    if (!params ||
        !std::isfinite(params->tileWidth) || params->tileWidth <= 0.0f ||
        !std::isfinite(params->tileHeight) || params->tileHeight <= 0.0f ||
        !IsFiniteVec3(params->orig)) {
        return false;
    }
    constexpr double kMaxTileIndexAbs = 1048576.0;
    constexpr double kMaxTileScanSpan = 1024.0;
    const double minX = static_cast<double>(center[0]) - static_cast<double>(ext[0]);
    const double maxX = static_cast<double>(center[0]) + static_cast<double>(ext[0]);
    const double minZ = static_cast<double>(center[2]) - static_cast<double>(ext[2]);
    const double maxZ = static_cast<double>(center[2]) + static_cast<double>(ext[2]);
    const double origX = static_cast<double>(params->orig[0]);
    const double origZ = static_cast<double>(params->orig[2]);
    const double tw = static_cast<double>(params->tileWidth);
    const double th = static_cast<double>(params->tileHeight);

    const double tx0 = (minX - origX) / tw;
    const double tx1 = (maxX - origX) / tw;
    const double ty0 = (minZ - origZ) / th;
    const double ty1 = (maxZ - origZ) / th;
    if (!std::isfinite(tx0) || !std::isfinite(tx1) ||
        !std::isfinite(ty0) || !std::isfinite(ty1)) {
        return false;
    }
    if (std::fabs(tx0) > kMaxTileIndexAbs || std::fabs(tx1) > kMaxTileIndexAbs ||
        std::fabs(ty0) > kMaxTileIndexAbs || std::fabs(ty1) > kMaxTileIndexAbs) {
        return false;
    }
    if ((tx1 - tx0) > kMaxTileScanSpan || (ty1 - ty0) > kMaxTileScanSpan) {
        return false;
    }
    return true;
}

bool HasAllowedNavExt(std::string_view relPath) {
    const auto dot = relPath.rfind('.');
    if (dot == std::string_view::npos) return false;
    std::string ext;
    ext.reserve(relPath.size() - dot);
    for (std::size_t i = dot; i < relPath.size(); ++i) {
        ext.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(relPath[i]))));
    }
    return ext == ".nav" || ext == ".bin" || ext == ".navmesh";
}

bool ValidateTileBuffer(const unsigned char* data, int dataSize) {
    if (!data || dataSize < static_cast<int>(sizeof(dtMeshHeader))) {
        return false;
    }
    dtMeshHeader hdr{};
    std::memcpy(&hdr, data, sizeof(dtMeshHeader));
    if (hdr.magic != DT_NAVMESH_MAGIC || hdr.version != DT_NAVMESH_VERSION) {
        return false;
    }
    if (hdr.polyCount <= 0 || hdr.polyCount > kMaxLoadedPolys ||
        hdr.vertCount < 3 || hdr.vertCount > kMaxTileVerts ||
        hdr.maxLinkCount <= 0 || hdr.maxLinkCount > 4194304) {
        return false;
    }
    if (hdr.detailMeshCount < 0 || hdr.detailMeshCount > hdr.polyCount ||
        hdr.detailVertCount < 0 || hdr.detailVertCount > 1048576 ||
        hdr.detailTriCount < 0 || hdr.detailTriCount > 4194304) {
        return false;
    }
    if (hdr.bvNodeCount < 0 || hdr.bvNodeCount > 2097152 ||
        hdr.offMeshConCount < 0 || hdr.offMeshConCount > 65536 ||
        hdr.offMeshBase < 0 || hdr.offMeshBase > hdr.polyCount) {
        return false;
    }
    if (!IsFiniteVec3(hdr.bmin) || !IsFiniteVec3(hdr.bmax) ||
        !std::isfinite(hdr.walkableHeight) || !std::isfinite(hdr.walkableRadius) ||
        !std::isfinite(hdr.walkableClimb) || !std::isfinite(hdr.bvQuantFactor)) {
        return false;
    }
    const float spanX = hdr.bmax[0] - hdr.bmin[0];
    const float spanY = hdr.bmax[1] - hdr.bmin[1];
    const float spanZ = hdr.bmax[2] - hdr.bmin[2];
    if (!std::isfinite(spanX) || !std::isfinite(spanY) || !std::isfinite(spanZ) ||
        spanX <= 0.0f || spanY < 0.0f || spanZ <= 0.0f) {
        return false;
    }

    auto align4 = [](std::uint64_t v) noexcept -> std::uint64_t {
        return (v + 3u) & ~std::uint64_t{3u};
    };

    // Verify buffer holds all required aligned sections to prevent OOB reads in Detour.
    const std::uint64_t headerSize = align4(sizeof(dtMeshHeader));
    const std::uint64_t vertsSize = align4(sizeof(float) * 3u * static_cast<std::uint64_t>(hdr.vertCount));
    const std::uint64_t polysSize = align4(sizeof(dtPoly) * static_cast<std::uint64_t>(hdr.polyCount));
    const std::uint64_t linksSize = align4(sizeof(dtLink) * static_cast<std::uint64_t>(hdr.maxLinkCount));
    const std::uint64_t detailMeshesSize = align4(sizeof(dtPolyDetail) * static_cast<std::uint64_t>(hdr.detailMeshCount));
    const std::uint64_t detailVertsSize = align4(sizeof(float) * 3u * static_cast<std::uint64_t>(hdr.detailVertCount));
    const std::uint64_t detailTrisSize = align4(sizeof(unsigned char) * 4u * static_cast<std::uint64_t>(hdr.detailTriCount));
    const std::uint64_t bvTreeSize = align4(sizeof(dtBVNode) * static_cast<std::uint64_t>(hdr.bvNodeCount));
    const std::uint64_t offMeshSize = align4(sizeof(dtOffMeshConnection) * static_cast<std::uint64_t>(hdr.offMeshConCount));

    const std::uint64_t vertsOff = headerSize;
    const std::uint64_t polysOff = vertsOff + vertsSize;
    const std::uint64_t linksOff = polysOff + polysSize;
    const std::uint64_t detailMeshesOff = linksOff + linksSize;
    const std::uint64_t detailVertsOff = detailMeshesOff + detailMeshesSize;
    const std::uint64_t detailTrisOff = detailVertsOff + detailVertsSize;
    const std::uint64_t bvTreeOff = detailTrisOff + detailTrisSize;
    const std::uint64_t offMeshOff = bvTreeOff + bvTreeSize;
    const std::uint64_t minRequired = offMeshOff + offMeshSize;
    if (minRequired > static_cast<std::uint64_t>(dataSize)) {
        return false;
    }

    // 1. Verify all tile vertices are finite.
    const std::size_t totalVertFloats = static_cast<std::size_t>(hdr.vertCount) * 3u;
    for (std::size_t i = 0u; i < totalVertFloats; ++i) {
        float coord = 0.0f;
        std::memcpy(&coord, data + static_cast<std::size_t>(vertsOff) + i * sizeof(float), sizeof(float));
        if (!std::isfinite(coord)) {
            return false;
        }
    }

    // 2. Verify all detail vertices are finite.
    const std::size_t totalDetailVertFloats = static_cast<std::size_t>(hdr.detailVertCount) * 3u;
    for (std::size_t i = 0u; i < totalDetailVertFloats; ++i) {
        float coord = 0.0f;
        std::memcpy(&coord, data + static_cast<std::size_t>(detailVertsOff) + i * sizeof(float), sizeof(float));
        if (!std::isfinite(coord)) {
            return false;
        }
    }

    // 3. Verify every polygon's vertCount, vertex indices, internal neighbor indices,
    //    and ground polygon detail-mesh coverage.
    for (int pi = 0; pi < hdr.polyCount; ++pi) {
        dtPoly poly{};
        std::memcpy(&poly, data + static_cast<std::size_t>(polysOff) + static_cast<std::size_t>(pi) * sizeof(dtPoly), sizeof(dtPoly));
        const unsigned char ptype = poly.getType();
        if (poly.vertCount < 2 || poly.vertCount > DT_VERTS_PER_POLYGON) {
            return false;
        }
        if (ptype == DT_POLYTYPE_GROUND) {
            if (poly.vertCount < 3 || pi >= hdr.detailMeshCount) {
                return false;
            }
        }
        for (int k = 0; k < static_cast<int>(poly.vertCount); ++k) {
            if (static_cast<int>(poly.verts[k]) >= hdr.vertCount) {
                return false;
            }
            const unsigned short nei = poly.neis[k];
            if (nei != 0u && (nei & DT_EXT_LINK) == 0u) {
                if (static_cast<int>(nei - 1u) >= hdr.polyCount) {
                    return false;
                }
            }
        }
    }

    // 4. Verify detailMeshes ranges and detail triangle vertex indices.
    for (int di = 0; di < hdr.detailMeshCount; ++di) {
        dtPolyDetail pd{};
        std::memcpy(&pd, data + static_cast<std::size_t>(detailMeshesOff) + static_cast<std::size_t>(di) * sizeof(dtPolyDetail), sizeof(dtPolyDetail));
        const std::uint64_t vertEnd = static_cast<std::uint64_t>(pd.vertBase) + static_cast<std::uint64_t>(pd.vertCount);
        const std::uint64_t triEnd = static_cast<std::uint64_t>(pd.triBase) + static_cast<std::uint64_t>(pd.triCount);
        if (vertEnd > static_cast<std::uint64_t>(hdr.detailVertCount) ||
            triEnd > static_cast<std::uint64_t>(hdr.detailTriCount)) {
            return false;
        }

        dtPoly poly{};
        std::memcpy(&poly, data + static_cast<std::size_t>(polysOff) + static_cast<std::size_t>(di) * sizeof(dtPoly), sizeof(dtPoly));
        for (unsigned int ti = 0u; ti < static_cast<unsigned int>(pd.triCount); ++ti) {
            const std::size_t triOff = static_cast<std::size_t>(detailTrisOff) +
                                       (static_cast<std::size_t>(pd.triBase) + static_cast<std::size_t>(ti)) * 4u;
            for (int c = 0; c < 3; ++c) {
                const unsigned char vIdx = data[triOff + static_cast<std::size_t>(c)];
                if (vIdx >= poly.vertCount) {
                    const unsigned int detailLocal = static_cast<unsigned int>(vIdx - poly.vertCount);
                    if (detailLocal >= static_cast<unsigned int>(pd.vertCount)) {
                        return false;
                    }
                }
            }
        }
    }

    // 5. Verify BVH tree leaf indices and negative escape jumps.
    for (int bi = 0; bi < hdr.bvNodeCount; ++bi) {
        dtBVNode node{};
        std::memcpy(&node, data + static_cast<std::size_t>(bvTreeOff) + static_cast<std::size_t>(bi) * sizeof(dtBVNode), sizeof(dtBVNode));
        if (node.i >= 0) {
            if (node.i >= hdr.polyCount) {
                return false;
            }
        } else {
            if (node.i == std::numeric_limits<int>::min()) {
                return false;
            }
            const std::int64_t escape = -static_cast<std::int64_t>(node.i);
            if (escape <= 0 || static_cast<std::int64_t>(bi) + escape > static_cast<std::int64_t>(hdr.bvNodeCount)) {
                return false;
            }
        }
    }

    // 6. Verify off-mesh connections reference valid polygons and finite positions/radii.
    for (int oi = 0; oi < hdr.offMeshConCount; ++oi) {
        dtOffMeshConnection con{};
        std::memcpy(&con, data + static_cast<std::size_t>(offMeshOff) + static_cast<std::size_t>(oi) * sizeof(dtOffMeshConnection), sizeof(dtOffMeshConnection));
        if (static_cast<int>(con.poly) >= hdr.polyCount) {
            return false;
        }
        if (!IsFiniteVec3(&con.pos[0]) || !IsFiniteVec3(&con.pos[3]) ||
            !std::isfinite(con.rad) || con.rad < 0.0f) {
            return false;
        }
    }

    return true;
}

void BuildObstacleQuad(ObstacleEntry& obs) {
    // Detour CW winding in XZ plane: (minX, minZ) -> (minX, maxZ) -> (maxX, maxZ) -> (maxX, minZ)
    obs.xzQuad[0] = obs.dtMin[0]; obs.xzQuad[1] = 0.0f; obs.xzQuad[2] = obs.dtMin[2];
    obs.xzQuad[3] = obs.dtMin[0]; obs.xzQuad[4] = 0.0f; obs.xzQuad[5] = obs.dtMax[2];
    obs.xzQuad[6] = obs.dtMax[0]; obs.xzQuad[7] = 0.0f; obs.xzQuad[8] = obs.dtMax[2];
    obs.xzQuad[9] = obs.dtMax[0]; obs.xzQuad[10] = 0.0f; obs.xzQuad[11] = obs.dtMin[2];
}

bool PolyIntersectsObstacle(const CachedPoly& poly, const ObstacleEntry& obs) {
    // Vertical (Detour Y / BO1 Z) inclusive overlap check so floor polygons at z=0
    // intersect obstacles resting at z=0 while overhead obstacles do not block the floor.
    if (poly.bmax[1] < obs.dtMin[1] || poly.bmin[1] > obs.dtMax[1]) {
        return false;
    }

    const bool hasXSpan = (obs.dtMax[0] > obs.dtMin[0]);
    const bool hasZSpan = (obs.dtMax[2] > obs.dtMin[2]);

    // Horizontal AABB pre-rejection (strict on non-degenerate spans to avoid blocking
    // adjacent polygons that only touch an obstacle along a zero-thickness edge).
    if (hasXSpan) {
        if (poly.bmax[0] <= obs.dtMin[0] || poly.bmin[0] >= obs.dtMax[0]) return false;
    } else {
        if (poly.bmax[0] < obs.dtMin[0] || poly.bmin[0] > obs.dtMax[0]) return false;
    }

    if (hasZSpan) {
        if (poly.bmax[2] <= obs.dtMin[2] || poly.bmin[2] >= obs.dtMax[2]) return false;
    } else {
        if (poly.bmax[2] < obs.dtMin[2] || poly.bmin[2] > obs.dtMax[2]) return false;
    }

    // Exact 2D convex polygon vs obstacle XZ quad SAT check for arbitrary polygons.
    if (hasXSpan && hasZSpan && poly.vertCount >= 3) {
        return dtOverlapPolyPoly2D(poly.verts, poly.vertCount, obs.xzQuad, 4);
    }
    return true;
}

void RebuildPolyCacheLocked(NavState& st) {
    st.cachedPolys.clear();
    st.tileCount = 0u;
    st.blockedPolyCount = 0u;

    if (!st.navMesh) return;

    const dtNavMesh* constNav = st.navMesh;
    const int maxTiles = constNav->getMaxTiles();
    for (int ti = 0; ti < maxTiles; ++ti) {
        const dtMeshTile* tile = constNav->getTile(ti);
        if (!tile || !tile->header) continue;
        ++st.tileCount;

        const dtPolyRef baseRef = constNav->getPolyRefBase(tile);
        const int polyCount = tile->header->polyCount;
        st.cachedPolys.reserve(st.cachedPolys.size() + static_cast<std::size_t>(polyCount));

        for (int pi = 0; pi < polyCount; ++pi) {
            const dtPoly& poly = tile->polys[pi];
            if (poly.vertCount < 2 || poly.vertCount > DT_VERTS_PER_POLYGON) {
                continue;
            }
            bool vertsValid = true;
            for (int k = 0; k < static_cast<int>(poly.vertCount); ++k) {
                if (static_cast<int>(poly.verts[k]) >= tile->header->vertCount) {
                    vertsValid = false;
                    break;
                }
            }
            if (!vertsValid) {
                continue;
            }

            CachedPoly cp{};
            cp.ref = baseRef | static_cast<dtPolyRef>(pi);
            cp.tileIndex = ti;
            cp.polyIndex = pi;
            cp.vertCount = static_cast<int>(poly.vertCount);

            // Preserve original non-blocked flags; default 0 flags to kNavFlagWalk so
            // third-party Recast/T5-Studio exports with zero flags remain walkable.
            std::uint16_t cleanFlags = static_cast<std::uint16_t>(poly.flags & ~SE_NAV_FLAG_BLOCKED);
            if (cleanFlags == 0u) {
                cleanFlags = kNavFlagWalk;
            }
            cp.baseFlags = cleanFlags;
            cp.blocked = false;

            if (poly.flags != cleanFlags) {
                st.navMesh->setPolyFlags(cp.ref, cleanFlags);
            }

            const float* v0 = &tile->verts[poly.verts[0] * 3];
            cp.bmin[0] = cp.bmax[0] = v0[0];
            cp.bmin[1] = cp.bmax[1] = v0[1];
            cp.bmin[2] = cp.bmax[2] = v0[2];
            cp.verts[0] = v0[0];
            cp.verts[1] = v0[1];
            cp.verts[2] = v0[2];

            for (int k = 1; k < cp.vertCount; ++k) {
                const float* vk = &tile->verts[poly.verts[k] * 3];
                cp.verts[k * 3 + 0] = vk[0];
                cp.verts[k * 3 + 1] = vk[1];
                cp.verts[k * 3 + 2] = vk[2];
                if (vk[0] < cp.bmin[0]) cp.bmin[0] = vk[0];
                if (vk[1] < cp.bmin[1]) cp.bmin[1] = vk[1];
                if (vk[2] < cp.bmin[2]) cp.bmin[2] = vk[2];
                if (vk[0] > cp.bmax[0]) cp.bmax[0] = vk[0];
                if (vk[1] > cp.bmax[1]) cp.bmax[1] = vk[1];
                if (vk[2] > cp.bmax[2]) cp.bmax[2] = vk[2];
            }

            st.cachedPolys.push_back(cp);
        }
    }
}

void RecomputeBlockedPolysLocked(NavState& st) {
    if (!st.navMesh) {
        st.blockedPolyCount = 0u;
        return;
    }

    std::uint32_t blockedCount = 0u;
    const bool hasObstacles = !st.obstacles.empty();

    for (auto& cp : st.cachedPolys) {
        bool shouldBlock = false;
        if (hasObstacles) {
            for (const auto& kv : st.obstacles) {
                if (PolyIntersectsObstacle(cp, kv.second)) {
                    shouldBlock = true;
                    break;
                }
            }
        }

        if (shouldBlock != cp.blocked) {
            cp.blocked = shouldBlock;
            const std::uint16_t newFlags = shouldBlock
                ? static_cast<std::uint16_t>(cp.baseFlags | SE_NAV_FLAG_BLOCKED)
                : cp.baseFlags;
            st.navMesh->setPolyFlags(cp.ref, newFlags);
        }
        if (cp.blocked) {
            ++blockedCount;
        }
    }

    st.blockedPolyCount = blockedCount;
}

void InstallMeshLocked(NavState& st, dtNavMesh* mesh, dtNavMeshQuery* query) {
    st.FreeLocked();
    st.navMesh = mesh;
    st.navQuery = query;
    RebuildPolyCacheLocked(st);
    g_loaded.store(true, std::memory_order_release);
}

void CopyTileWithCleanBaseFlags(const NavState& st,
                                int tileIndex,
                                const dtMeshTile* tile,
                                std::vector<unsigned char>& outCopy) {
    outCopy.assign(tile->data, tile->data + tile->dataSize);
    if (!tile->polys || !tile->data || !tile->header) return;

    const auto* dataBegin = tile->data;
    const auto* polyBegin = reinterpret_cast<const unsigned char*>(tile->polys);
    if (polyBegin < dataBegin) return;

    const std::size_t polyOffset = static_cast<std::size_t>(polyBegin - dataBegin);
    const std::size_t polysBytes = static_cast<std::size_t>(tile->header->polyCount) * sizeof(dtPoly);
    if (polyOffset + polysBytes > outCopy.size()) return;

    auto* dstPolys = reinterpret_cast<dtPoly*>(outCopy.data() + polyOffset);
    for (const auto& cp : st.cachedPolys) {
        if (cp.tileIndex == tileIndex &&
            cp.polyIndex >= 0 &&
            cp.polyIndex < tile->header->polyCount) {
            dstPolys[cp.polyIndex].flags = cp.baseFlags;
        }
    }
}

} // namespace

bool IsLoaded() noexcept {
    return g_loaded.load(std::memory_order_acquire);
}

bool BuildBoxGrid(const float mins[3], const float maxs[3], float cellSize) {
    if (!IsFiniteVec3(mins) || !IsFiniteVec3(maxs) ||
        !std::isfinite(cellSize) || cellSize < 1.0f) {
        return false;
    }

    for (int i = 0; i < 3; ++i) {
        if (std::fabs(mins[i]) > kMaxGridWorldCoord || std::fabs(maxs[i]) > kMaxGridWorldCoord) {
            return false;
        }
    }

    const float minX = std::min(mins[0], maxs[0]);
    const float maxX = std::max(mins[0], maxs[0]);
    const float minY = std::min(mins[1], maxs[1]);
    const float maxY = std::max(mins[1], maxs[1]);
    const float minZ = std::min(mins[2], maxs[2]);
    const float maxZ = std::max(mins[2], maxs[2]);

    const float spanX = maxX - minX;
    const float spanY = maxY - minY;
    const float spanZ = maxZ - minZ;
    if (!std::isfinite(spanX) || !std::isfinite(spanY) || !std::isfinite(spanZ) ||
        spanX <= 0.0f || spanY <= 0.0f || spanZ < 0.0f ||
        spanX > kMaxGridSpanPerAxis || spanY > kMaxGridSpanPerAxis || spanZ > kMaxGridSpanPerAxis) {
        return false;
    }

    float cs = cellSize;
    const float maxSpan = std::max(spanX, spanY);
    if (maxSpan / cs > static_cast<float>(kMaxGridDim)) {
        cs = maxSpan / static_cast<float>(kMaxGridDim);
    }
    if (!std::isfinite(cs) || cs <= 0.0f) {
        return false;
    }

    const float colsF = std::ceil((spanX / cs) - 1e-4f);
    const float rowsF = std::ceil((spanY / cs) - 1e-4f);
    if (!std::isfinite(colsF) || !std::isfinite(rowsF)) {
        return false;
    }
    const int nx = static_cast<int>(std::clamp(colsF, 1.0f, static_cast<float>(kMaxGridDim)));
    const int nz = static_cast<int>(std::clamp(rowsF, 1.0f, static_cast<float>(kMaxGridDim)));

    constexpr int kNvp = 4;
    constexpr unsigned short kNullIdx = 0xFFFFu;

    const int vertCount = (nx + 1) * (nz + 1);
    const int polyCount = nx * nz;

    std::vector<unsigned short> verts(static_cast<std::size_t>(vertCount) * 3u, 0u);
    auto vertIdx = [nx](int ix, int iz) -> unsigned short {
        return static_cast<unsigned short>(iz * (nx + 1) + ix);
    };

    for (int iz = 0; iz <= nz; ++iz) {
        for (int ix = 0; ix <= nx; ++ix) {
            const std::size_t v = static_cast<std::size_t>(vertIdx(ix, iz)) * 3u;
            verts[v + 0u] = static_cast<unsigned short>(ix);
            verts[v + 1u] = 0u;
            verts[v + 2u] = static_cast<unsigned short>(iz);
        }
    }

    std::vector<unsigned short> polys(static_cast<std::size_t>(polyCount) * 2u * kNvp, kNullIdx);
    std::vector<unsigned short> polyFlags(static_cast<std::size_t>(polyCount), kNavFlagWalk);
    std::vector<unsigned char> polyAreas(static_cast<std::size_t>(polyCount), 0u);

    auto polyIdx = [nx](int ix, int iz) -> unsigned short {
        return static_cast<unsigned short>(iz * nx + ix);
    };

    for (int iz = 0; iz < nz; ++iz) {
        for (int ix = 0; ix < nx; ++ix) {
            const int pi = iz * nx + ix;
            unsigned short* p = &polys[static_cast<std::size_t>(pi) * 2u * kNvp];

            // Clockwise winding viewed from +Y in Detour XZ plane (dtTriArea2D > 0):
            // Edge 0 (v0->v1): -X side -> (ix - 1, iz)
            // Edge 1 (v1->v2): +Z side -> (ix, iz + 1)
            // Edge 2 (v2->v3): +X side -> (ix + 1, iz)
            // Edge 3 (v3->v0): -Z side -> (ix, iz - 1)
            p[0] = vertIdx(ix, iz);
            p[1] = vertIdx(ix, iz + 1);
            p[2] = vertIdx(ix + 1, iz + 1);
            p[3] = vertIdx(ix + 1, iz);

            p[kNvp + 0] = (ix > 0) ? polyIdx(ix - 1, iz) : kNullIdx;
            p[kNvp + 1] = (iz + 1 < nz) ? polyIdx(ix, iz + 1) : kNullIdx;
            p[kNvp + 2] = (ix + 1 < nx) ? polyIdx(ix + 1, iz) : kNullIdx;
            p[kNvp + 3] = (iz > 0) ? polyIdx(ix, iz - 1) : kNullIdx;
        }
    }

    dtNavMeshCreateParams params{};
    params.verts = verts.data();
    params.vertCount = vertCount;
    params.polys = polys.data();
    params.polyFlags = polyFlags.data();
    params.polyAreas = polyAreas.data();
    params.polyCount = polyCount;
    params.nvp = kNvp;

    // BO1 (minX, minY, minZ) -> Detour (minX, minZ, minY)
    params.bmin[0] = minX;
    params.bmin[1] = minZ;
    params.bmin[2] = minY;
    params.bmax[0] = minX + static_cast<float>(nx) * cs;
    params.bmax[1] = std::max(maxZ, minZ + kDefaultWalkableHeight);
    params.bmax[2] = minY + static_cast<float>(nz) * cs;

    params.walkableHeight = kDefaultWalkableHeight;
    params.walkableRadius = kDefaultWalkableRadius;
    params.walkableClimb = kDefaultWalkableClimb;
    params.cs = cs;
    params.ch = 1.0f;
    params.buildBvTree = true;

    unsigned char* navData = nullptr;
    int navDataSize = 0;
    if (!dtCreateNavMeshData(&params, &navData, &navDataSize) || !navData || navDataSize <= 0) {
        return false;
    }

    dtNavMesh* mesh = dtAllocNavMesh();
    if (!mesh) {
        dtFree(navData);
        return false;
    }

    if (dtStatusFailed(mesh->init(navData, navDataSize, DT_TILE_FREE_DATA))) {
        dtFreeNavMesh(mesh);
        dtFree(navData);
        return false;
    }

    dtNavMeshQuery* query = dtAllocNavMeshQuery();
    if (!query || dtStatusFailed(query->init(mesh, kMaxSearchNodes))) {
        if (query) dtFreeNavMeshQuery(query);
        dtFreeNavMesh(mesh);
        return false;
    }

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    InstallMeshLocked(st, mesh, query);
    return true;
}

bool LoadMeshFile(const std::filesystem::path& sandboxRoot,
                  std::string_view relNavPath,
                  std::string* outError) {
    static const std::vector<std::string> kAllowedExts = { ".nav", ".bin", ".navmesh" };

    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::ResolveReadableModAsset(sandboxRoot, relNavPath, kAllowedExts, absPath, &reason)) {
        if (outError) *outError = reason.empty() ? "sandbox path validation failed" : reason;
        return false;
    }

    std::error_code ec;
    const auto fileSize = std::filesystem::file_size(absPath, ec);
    if (ec || fileSize == 0u || fileSize > kMaxNavFileBytes) {
        if (outError) *outError = "invalid navmesh file size";
        return false;
    }

    std::ifstream ifs(absPath, std::ios::binary);
    if (!ifs.is_open()) {
        if (outError) *outError = "failed to open navmesh file";
        return false;
    }

    std::vector<unsigned char> bytes(static_cast<std::size_t>(fileSize));
    if (!ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        if (outError) *outError = "failed to read navmesh file";
        return false;
    }

    if (bytes.size() < sizeof(int)) {
        if (outError) *outError = "navmesh file truncated";
        return false;
    }

    int magic = 0;
    std::memcpy(&magic, bytes.data(), sizeof(int));

    dtNavMesh* mesh = dtAllocNavMesh();
    if (!mesh) {
        if (outError) *outError = "failed to allocate dtNavMesh";
        return false;
    }

    if (magic == kNavMeshSetMagic) {
        if (bytes.size() < sizeof(NavMeshSetHeader)) {
            dtFreeNavMesh(mesh);
            if (outError) *outError = "MSET header truncated";
            return false;
        }
        NavMeshSetHeader setHdr{};
        std::memcpy(&setHdr, bytes.data(), sizeof(NavMeshSetHeader));
        if (setHdr.version != kNavMeshSetVersion ||
            setHdr.numTiles <= 0 || setHdr.numTiles > kMaxLoadedTiles ||
            setHdr.params.maxTiles <= 0 || setHdr.params.maxTiles > kMaxLoadedTiles ||
            setHdr.numTiles > setHdr.params.maxTiles ||
            setHdr.params.maxPolys <= 0 || setHdr.params.maxPolys > kMaxLoadedPolys ||
            !IsFiniteVec3(setHdr.params.orig) ||
            !std::isfinite(setHdr.params.tileWidth) || setHdr.params.tileWidth <= 0.0f ||
            !std::isfinite(setHdr.params.tileHeight) || setHdr.params.tileHeight <= 0.0f) {
            dtFreeNavMesh(mesh);
            if (outError) *outError = "invalid MSET header parameters";
            return false;
        }

        const unsigned int tileBits = dtIlog2(dtNextPow2(static_cast<unsigned int>(setHdr.params.maxTiles)));
        const unsigned int polyBits = dtIlog2(dtNextPow2(static_cast<unsigned int>(setHdr.params.maxPolys)));
        if (tileBits + polyBits > kMaxDetourTilePolyBits) {
            dtFreeNavMesh(mesh);
            if (outError) *outError = "MSET tileBits + polyBits exceeds Detour 22-bit budget";
            return false;
        }

        if (dtStatusFailed(mesh->init(&setHdr.params))) {
            dtFreeNavMesh(mesh);
            if (outError) *outError = "dtNavMesh::init failed for MSET";
            return false;
        }

        std::size_t offset = sizeof(NavMeshSetHeader);
        int loadedTiles = 0;
        for (int i = 0; i < setHdr.numTiles; ++i) {
            if (offset + sizeof(NavMeshTileHeader) > bytes.size()) {
                dtFreeNavMesh(mesh);
                if (outError) *outError = "MSET tile header truncated";
                return false;
            }
            NavMeshTileHeader tileHdr{};
            std::memcpy(&tileHdr, bytes.data() + offset, sizeof(NavMeshTileHeader));
            offset += sizeof(NavMeshTileHeader);

            if (!tileHdr.tileRef || tileHdr.dataSize <= 0) {
                break;
            }
            if (static_cast<std::size_t>(tileHdr.dataSize) > bytes.size() - offset) {
                dtFreeNavMesh(mesh);
                if (outError) *outError = "MSET tile payload truncated";
                return false;
            }
            if (!ValidateTileBuffer(bytes.data() + offset, tileHdr.dataSize)) {
                dtFreeNavMesh(mesh);
                if (outError) *outError = "invalid Detour tile payload inside MSET";
                return false;
            }

            auto* tileBuf = static_cast<unsigned char*>(dtAlloc(tileHdr.dataSize, DT_ALLOC_PERM));
            if (!tileBuf) {
                dtFreeNavMesh(mesh);
                if (outError) *outError = "out of memory allocating Detour tile";
                return false;
            }
            std::memcpy(tileBuf, bytes.data() + offset, static_cast<std::size_t>(tileHdr.dataSize));
            offset += static_cast<std::size_t>(tileHdr.dataSize);

            if (dtStatusFailed(mesh->addTile(tileBuf, tileHdr.dataSize, DT_TILE_FREE_DATA, tileHdr.tileRef, nullptr))) {
                dtFree(tileBuf);
                dtFreeNavMesh(mesh);
                if (outError) *outError = "dtNavMesh::addTile failed";
                return false;
            }
            ++loadedTiles;
        }

        if (loadedTiles == 0) {
            dtFreeNavMesh(mesh);
            if (outError) *outError = "MSET contained no valid tiles";
            return false;
        }
    } else if (magic == DT_NAVMESH_MAGIC) {
        const int tileSize = static_cast<int>(bytes.size());
        if (!ValidateTileBuffer(bytes.data(), tileSize)) {
            dtFreeNavMesh(mesh);
            if (outError) *outError = "invalid single-tile Detour header or size";
            return false;
        }

        auto* tileBuf = static_cast<unsigned char*>(dtAlloc(tileSize, DT_ALLOC_PERM));
        if (!tileBuf) {
            dtFreeNavMesh(mesh);
            if (outError) *outError = "out of memory allocating single-tile buffer";
            return false;
        }
        std::memcpy(tileBuf, bytes.data(), bytes.size());

        if (dtStatusFailed(mesh->init(tileBuf, tileSize, DT_TILE_FREE_DATA))) {
            dtFree(tileBuf);
            dtFreeNavMesh(mesh);
            if (outError) *outError = "dtNavMesh::init failed for single-tile file";
            return false;
        }
    } else {
        dtFreeNavMesh(mesh);
        if (outError) *outError = "unrecognized navmesh magic (expected MSET or DNAV)";
        return false;
    }

    dtNavMeshQuery* query = dtAllocNavMeshQuery();
    if (!query || dtStatusFailed(query->init(mesh, kMaxSearchNodes))) {
        if (query) dtFreeNavMeshQuery(query);
        dtFreeNavMesh(mesh);
        if (outError) *outError = "dtNavMeshQuery::init failed";
        return false;
    }

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    InstallMeshLocked(st, mesh, query);
    return true;
}

bool SaveMeshFile(const std::filesystem::path& sandboxRoot,
                  std::string_view relNavPath,
                  std::string* outError) {
    if (!IsLoaded()) {
        if (outError) *outError = "no navmesh loaded";
        return false;
    }
    if (!HasAllowedNavExt(relNavPath)) {
        if (outError) *outError = "disallowed navmesh file extension";
        return false;
    }

    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::ResolveSandboxPath(sandboxRoot, relNavPath, true, absPath, &reason)) {
        if (outError) *outError = reason.empty() ? "sandbox path validation failed" : reason;
        return false;
    }

    std::string payload;
    {
        auto& st = State();
        std::lock_guard<std::mutex> lock(st.mutex);
        if (!st.navMesh) {
            if (outError) *outError = "no navmesh loaded";
            return false;
        }

        const dtNavMesh* constNav = st.navMesh;
        NavMeshSetHeader setHdr{};
        setHdr.magic = kNavMeshSetMagic;
        setHdr.version = kNavMeshSetVersion;
        setHdr.numTiles = 0;
        std::memcpy(&setHdr.params, constNav->getParams(), sizeof(dtNavMeshParams));

        const int maxTiles = constNav->getMaxTiles();
        for (int ti = 0; ti < maxTiles; ++ti) {
            const dtMeshTile* tile = constNav->getTile(ti);
            if (!tile || !tile->header || !tile->data || tile->dataSize <= 0) continue;
            ++setHdr.numTiles;
        }
        if (setHdr.numTiles == 0) {
            if (outError) *outError = "navmesh has no tiles to save";
            return false;
        }

        payload.append(reinterpret_cast<const char*>(&setHdr), sizeof(setHdr));
        std::vector<unsigned char> tileCopy;
        for (int ti = 0; ti < maxTiles; ++ti) {
            const dtMeshTile* tile = constNav->getTile(ti);
            if (!tile || !tile->header || !tile->data || tile->dataSize <= 0) continue;

            NavMeshTileHeader tileHdr{};
            tileHdr.tileRef = constNav->getTileRef(tile);
            tileHdr.dataSize = tile->dataSize;

            CopyTileWithCleanBaseFlags(st, ti, tile, tileCopy);
            payload.append(reinterpret_cast<const char*>(&tileHdr), sizeof(tileHdr));
            payload.append(reinterpret_cast<const char*>(tileCopy.data()), tileCopy.size());
        }
    }

    if (!se::sfs::AtomicWriteFile(absPath, payload)) {
        if (outError) *outError = "failed to write navmesh file";
        return false;
    }
    return true;
}

bool SaveSingleTileFile(const std::filesystem::path& sandboxRoot,
                        std::string_view relNavPath,
                        std::string* outError) {
    if (!IsLoaded()) {
        if (outError) *outError = "no navmesh loaded";
        return false;
    }
    if (!HasAllowedNavExt(relNavPath)) {
        if (outError) *outError = "disallowed navmesh file extension";
        return false;
    }

    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::ResolveSandboxPath(sandboxRoot, relNavPath, true, absPath, &reason)) {
        if (outError) *outError = reason.empty() ? "sandbox path validation failed" : reason;
        return false;
    }

    std::vector<unsigned char> tileCopy;
    {
        auto& st = State();
        std::lock_guard<std::mutex> lock(st.mutex);
        if (!st.navMesh) {
            if (outError) *outError = "no navmesh loaded";
            return false;
        }

        const dtNavMesh* constNav = st.navMesh;
        const int maxTiles = constNav->getMaxTiles();
        bool found = false;
        for (int ti = 0; ti < maxTiles; ++ti) {
            const dtMeshTile* tile = constNav->getTile(ti);
            if (!tile || !tile->header || !tile->data || tile->dataSize <= 0) continue;
            CopyTileWithCleanBaseFlags(st, ti, tile, tileCopy);
            found = true;
            break;
        }
        if (!found) {
            if (outError) *outError = "navmesh has no tiles to save";
            return false;
        }
    }

    const std::string_view view(reinterpret_cast<const char*>(tileCopy.data()), tileCopy.size());
    if (!se::sfs::AtomicWriteFile(absPath, view)) {
        if (outError) *outError = "failed to write single-tile navmesh file";
        return false;
    }
    return true;
}

bool AddObstacle(std::string_view id, const float mins[3], const float maxs[3]) {
    if (id.empty() || id.size() > kMaxObstacleIdLen) {
        return false;
    }
    if (!IsReasonableWorldVec3(mins) || !IsReasonableWorldVec3(maxs)) {
        return false;
    }

    float dtA[3]{};
    float dtB[3]{};
    Bo1ToDetour(mins, dtA);
    Bo1ToDetour(maxs, dtB);

    ObstacleEntry obs{};
    obs.dtMin[0] = std::min(dtA[0], dtB[0]);
    obs.dtMin[1] = std::min(dtA[1], dtB[1]);
    obs.dtMin[2] = std::min(dtA[2], dtB[2]);
    obs.dtMax[0] = std::max(dtA[0], dtB[0]);
    obs.dtMax[1] = std::max(dtA[1], dtB[1]);
    obs.dtMax[2] = std::max(dtA[2], dtB[2]);
    BuildObstacleQuad(obs);

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);

    const std::string key(id);
    auto it = st.obstacles.find(key);
    if (it == st.obstacles.end()) {
        if (st.obstacles.size() >= kMaxObstacles) {
            return false;
        }
        st.obstacles.emplace(key, obs);
    } else {
        it->second = obs;
    }

    if (st.navMesh) {
        RecomputeBlockedPolysLocked(st);
    }
    return true;
}

bool RemoveObstacle(std::string_view id) {
    if (id.empty()) return false;

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);

    const auto it = st.obstacles.find(std::string(id));
    if (it == st.obstacles.end()) {
        return false;
    }
    st.obstacles.erase(it);

    if (st.navMesh) {
        RecomputeBlockedPolysLocked(st);
    }
    return true;
}

void ClearObstacles() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.obstacles.empty()) return;
    st.obstacles.clear();
    if (st.navMesh) {
        RecomputeBlockedPolysLocked(st);
    }
}

bool FindPath(const float start[3],
              const float end[3],
              std::vector<NavVec3>& outWaypoints,
              std::uint16_t includeFlags) {
    outWaypoints.clear();
    if (!IsLoaded()) return false;
    if (!IsReasonableWorldVec3(start) || !IsReasonableWorldVec3(end)) return false;

    const std::uint16_t effectiveInclude = static_cast<std::uint16_t>(includeFlags & ~SE_NAV_FLAG_BLOCKED);
    if (effectiveInclude == 0u) return false;

    float dtStart[3]{};
    float dtEnd[3]{};
    Bo1ToDetour(start, dtStart);
    Bo1ToDetour(end, dtEnd);

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (!st.navMesh || !st.navQuery) return false;
    if (!IsQueryBoxSafeForMesh(st.navMesh, dtStart, kDefaultHalfExtentsDt) ||
        !IsQueryBoxSafeForMesh(st.navMesh, dtEnd, kDefaultHalfExtentsDt)) {
        return false;
    }

    dtQueryFilter filter;
    filter.setIncludeFlags(effectiveInclude);
    filter.setExcludeFlags(SE_NAV_FLAG_BLOCKED);

    dtPolyRef startRef = 0;
    dtPolyRef endRef = 0;
    float startNearest[3]{};
    float endNearest[3]{};

    if (dtStatusFailed(st.navQuery->findNearestPoly(dtStart, kDefaultHalfExtentsDt, &filter, &startRef, startNearest)) ||
        startRef == 0) {
        return false;
    }
    if (dtStatusFailed(st.navQuery->findNearestPoly(dtEnd, kDefaultHalfExtentsDt, &filter, &endRef, endNearest)) ||
        endRef == 0) {
        return false;
    }

    std::array<dtPolyRef, kMaxPathPolys> polyPath{};
    int polyCount = 0;
    const dtStatus pathStatus = st.navQuery->findPath(
        startRef, endRef, startNearest, endNearest, &filter,
        polyPath.data(), &polyCount, kMaxPathPolys);
    if (dtStatusFailed(pathStatus) || polyCount <= 0) {
        return false;
    }

    float actualEnd[3]{ endNearest[0], endNearest[1], endNearest[2] };
    if (polyPath[static_cast<std::size_t>(polyCount - 1)] != endRef) {
        st.navQuery->closestPointOnPoly(
            polyPath[static_cast<std::size_t>(polyCount - 1)],
            endNearest, actualEnd, nullptr);
    }

    std::array<float, kMaxStraightPath * 3> straightPts{};
    std::array<unsigned char, kMaxStraightPath> straightFlags{};
    std::array<dtPolyRef, kMaxStraightPath> straightRefs{};
    int straightCount = 0;

    const dtStatus straightStatus = st.navQuery->findStraightPath(
        startNearest, actualEnd,
        polyPath.data(), polyCount,
        straightPts.data(), straightFlags.data(), straightRefs.data(),
        &straightCount, kMaxStraightPath, 0);
    if (dtStatusFailed(straightStatus) || straightCount <= 0) {
        return false;
    }

    outWaypoints.reserve(static_cast<std::size_t>(straightCount));
    for (int i = 0; i < straightCount; ++i) {
        float bo1[3]{};
        DetourToBo1(&straightPts[static_cast<std::size_t>(i) * 3u], bo1);
        outWaypoints.push_back(NavVec3{ bo1[0], bo1[1], bo1[2] });
    }

    // Remove redundant collinear interior vertices that Detour's funnel can emit
    // when a straight path runs directly along a shared polygon grid seam.
    if (outWaypoints.size() > 2u) {
        std::vector<NavVec3> simplified;
        simplified.reserve(outWaypoints.size());
        simplified.push_back(outWaypoints.front());
        for (std::size_t i = 1u; i + 1u < outWaypoints.size(); ++i) {
            const NavVec3& a = simplified.back();
            const NavVec3& b = outWaypoints[i];
            const NavVec3& c = outWaypoints[i + 1u];

            const float abx = b.x - a.x;
            const float aby = b.y - a.y;
            const float abz = b.z - a.z;
            const float acx = c.x - a.x;
            const float acy = c.y - a.y;
            const float acz = c.z - a.z;

            const float acLenSq = acx * acx + acy * acy + acz * acz;
            const float dot = abx * acx + aby * acy + abz * acz;
            bool collinear = false;
            if (acLenSq > 1e-8f && dot >= 0.0f && dot <= acLenSq) {
                const float t = dot / acLenSq;
                const float px = a.x + acx * t - b.x;
                const float py = a.y + acy * t - b.y;
                const float pz = a.z + acz * t - b.z;
                if ((px * px + py * py + pz * pz) <= 1e-4f) {
                    collinear = true;
                }
            }
            if (!collinear) {
                simplified.push_back(b);
            }
        }
        simplified.push_back(outWaypoints.back());
        outWaypoints.swap(simplified);
    }

    return !outWaypoints.empty();
}

bool Raycast(const float start[3],
             const float end[3],
             NavRaycastResult& outResult,
             std::uint16_t includeFlags) {
    outResult = NavRaycastResult{};
    if (end) {
        outResult.hitPos = NavVec3{ end[0], end[1], end[2] };
    }
    if (!IsLoaded()) return false;
    if (!IsReasonableWorldVec3(start) || !IsReasonableWorldVec3(end)) return false;

    const std::uint16_t effectiveInclude = static_cast<std::uint16_t>(includeFlags & ~SE_NAV_FLAG_BLOCKED);
    if (effectiveInclude == 0u) return false;

    float dtStart[3]{};
    float dtEnd[3]{};
    Bo1ToDetour(start, dtStart);
    Bo1ToDetour(end, dtEnd);

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (!st.navMesh || !st.navQuery) return false;
    if (!IsQueryBoxSafeForMesh(st.navMesh, dtStart, kDefaultHalfExtentsDt)) {
        return false;
    }

    dtQueryFilter filter;
    filter.setIncludeFlags(effectiveInclude);
    filter.setExcludeFlags(SE_NAV_FLAG_BLOCKED);

    dtPolyRef startRef = 0;
    float startNearest[3]{};
    if (dtStatusFailed(st.navQuery->findNearestPoly(dtStart, kDefaultHalfExtentsDt, &filter, &startRef, startNearest)) ||
        startRef == 0) {
        return false;
    }

    std::array<dtPolyRef, kMaxPathPolys> visited{};
    dtRaycastHit dtHit{};
    dtHit.path = visited.data();
    dtHit.maxPath = kMaxPathPolys;

    const dtStatus rcStatus = st.navQuery->raycast(startRef, startNearest, dtEnd, &filter, 0u, &dtHit);
    if (dtStatusFailed(rcStatus)) {
        return false;
    }

    if (dtHit.t >= 1.0f || dtHit.t >= FLT_MAX * 0.5f) {
        outResult.hit = false;
        outResult.t = 1.0f;
        outResult.hitPos = NavVec3{ end[0], end[1], end[2] };
        outResult.hitNormal = NavVec3{ 0.0f, 0.0f, 0.0f };
    } else {
        const float clampedT = std::clamp(dtHit.t, 0.0f, 1.0f);
        float dtHitPos[3]{
            startNearest[0] + (dtEnd[0] - startNearest[0]) * clampedT,
            startNearest[1] + (dtEnd[1] - startNearest[1]) * clampedT,
            startNearest[2] + (dtEnd[2] - startNearest[2]) * clampedT
        };
        float bo1Pos[3]{};
        float bo1Norm[3]{};
        DetourToBo1(dtHitPos, bo1Pos);
        DetourToBo1(dtHit.hitNormal, bo1Norm);

        outResult.hit = true;
        outResult.t = clampedT;
        outResult.hitPos = NavVec3{ bo1Pos[0], bo1Pos[1], bo1Pos[2] };
        outResult.hitNormal = NavVec3{ bo1Norm[0], bo1Norm[1], bo1Norm[2] };
    }
    return true;
}

bool FindNearestPoint(const float pos[3],
                      const float extents[3],
                      NavVec3& outPoint,
                      std::uint16_t includeFlags) {
    outPoint = NavVec3{};
    if (!IsLoaded()) return false;
    if (!IsReasonableWorldVec3(pos)) return false;

    const std::uint16_t effectiveInclude = static_cast<std::uint16_t>(includeFlags & ~SE_NAV_FLAG_BLOCKED);
    if (effectiveInclude == 0u) return false;

    float dtPos[3]{};
    Bo1ToDetour(pos, dtPos);

    float dtExt[3]{ kDefaultHalfExtentsDt[0], kDefaultHalfExtentsDt[1], kDefaultHalfExtentsDt[2] };
    if (extents != nullptr) {
        if (!IsFiniteVec3(extents)) return false;
        float rawExt[3]{};
        Bo1ToDetour(extents, rawExt);
        constexpr float kMaxQueryExtent = 65536.0f;
        dtExt[0] = std::min(std::fabs(rawExt[0]), kMaxQueryExtent);
        dtExt[1] = std::min(std::fabs(rawExt[1]), kMaxQueryExtent);
        dtExt[2] = std::min(std::fabs(rawExt[2]), kMaxQueryExtent);
        if (dtExt[0] <= 0.0f && dtExt[1] <= 0.0f && dtExt[2] <= 0.0f) {
            dtExt[0] = kDefaultHalfExtentsDt[0];
            dtExt[1] = kDefaultHalfExtentsDt[1];
            dtExt[2] = kDefaultHalfExtentsDt[2];
        }
    }

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (!st.navMesh || !st.navQuery) return false;
    if (!IsQueryBoxSafeForMesh(st.navMesh, dtPos, dtExt)) {
        return false;
    }

    dtQueryFilter filter;
    filter.setIncludeFlags(effectiveInclude);
    filter.setExcludeFlags(SE_NAV_FLAG_BLOCKED);

    dtPolyRef nearestRef = 0;
    float dtNearest[3]{};
    const dtStatus ns = st.navQuery->findNearestPoly(dtPos, dtExt, &filter, &nearestRef, dtNearest);
    if (dtStatusFailed(ns) || nearestRef == 0) {
        return false;
    }

    float bo1[3]{};
    DetourToBo1(dtNearest, bo1);
    outPoint = NavVec3{ bo1[0], bo1[1], bo1[2] };
    return true;
}

NavStats GetStats() {
    NavStats out{};
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    out.loaded = (st.navMesh != nullptr && st.navQuery != nullptr);
    out.polyCount = static_cast<std::uint32_t>(st.cachedPolys.size());
    out.tileCount = st.tileCount;
    out.obstacleCount = static_cast<std::uint32_t>(st.obstacles.size());
    out.blockedPolyCount = st.blockedPolyCount;
    return out;
}

void ResetAll() {
    g_loaded.store(false, std::memory_order_release);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.FreeLocked();
}

} // namespace se::navmesh
