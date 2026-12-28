#include "stdafx.h"
#include "se_navmesh_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_stdlib_bridge.hpp"

#include "../se_core/se_log.hpp"
#include "../se_core/se_navmesh.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace {

bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

int SafeFloatToInt(float v, int fallback) noexcept {
    if (!std::isfinite(v)) return fallback;
    const double d = static_cast<double>(v);
    if (d >= static_cast<double>((std::numeric_limits<int>::max)())) {
        return (std::numeric_limits<int>::max)();
    }
    if (d <= static_cast<double>((std::numeric_limits<int>::min)())) {
        return (std::numeric_limits<int>::min)();
    }
    return static_cast<int>(d);
}

const char* ReadParamStringSafe(unsigned int idx, scriptInstance_t inst) {
    if (se::vm::GetNumParam(inst) <= idx) return nullptr;
    const int t = se::vm::GetType(idx, inst);
    if (t != se::vm::kVarString && t != se::vm::kVarIString) return nullptr;
    return se::vm::GetString(idx, inst);
}

float ReadParamFloat(unsigned int idx, scriptInstance_t inst, float fallback) {
    if (se::vm::GetNumParam(inst) <= idx) return fallback;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(idx, inst);
        return std::isfinite(v) ? v : fallback;
    }
    if (t == se::vm::kVarInteger) return static_cast<float>(se::vm::GetInt(idx, inst));
    return fallback;
}

int ReadParamInt(unsigned int idx, scriptInstance_t inst, int fallback) {
    if (se::vm::GetNumParam(inst) <= idx) return fallback;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return SafeFloatToInt(se::vm::GetFloat(idx, inst), fallback);
    return fallback;
}

void AddStructFloat(const char* key, float value, scriptInstance_t inst) {
    se::vm::AddFloat(value, inst);
    const unsigned int sl = se::vm::SL_GetString(key, 0u, inst);
    se::vm::AddArrayStringIndexed(sl, inst);
    se::vm::SL_RemoveRefToString(inst, sl);
}

void AddStructVec(const char* key, const float vec[3], scriptInstance_t inst) {
    se::vm::AddVector(vec, inst);
    const unsigned int sl = se::vm::SL_GetString(key, 0u, inst);
    se::vm::AddArrayStringIndexed(sl, inst);
    se::vm::SL_RemoveRefToString(inst, sl);
}

// =========================================================================
// Server GSC Mutator Builtins
// =========================================================================

void __cdecl GScr_SE_NavLoadMesh() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    const char* relPath = ReadParamStringSafe(0u, inst);
    if (!relPath || !relPath[0]) {
        se::vm::AddBool(false, inst);
        return;
    }

    SE_EnsureSandboxRootConfigured();
    const auto root = se::sfs::GlobalFs().GetRoot();

    std::string err;
    const bool ok = se::navmesh::LoadMeshFile(root, relPath, &err);
    if (ok) {
        const auto stats = se::navmesh::GetStats();
        se::log::Info("navmesh", "loaded '%s' (tiles=%u polys=%u)",
                      relPath, stats.tileCount, stats.polyCount);
    } else {
        se::log::Warn("navmesh", "failed to load '%s': %s",
                      relPath, err.empty() ? "unknown error" : err.c_str());
    }
    se::vm::AddBool(ok, inst);
}

void __cdecl GScr_SE_NavBuildBoxGrid() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    if (se::vm::GetNumParam(inst) < 3u ||
        se::vm::GetType(0u, inst) != se::vm::kVarVector ||
        se::vm::GetType(1u, inst) != se::vm::kVarVector) {
        se::vm::AddBool(false, inst);
        return;
    }

    float mins[3]{};
    float maxs[3]{};
    se::vm::GetVector(0u, mins, inst);
    se::vm::GetVector(1u, maxs, inst);
    const float cellSize = ReadParamFloat(2u, inst, 0.0f);
    if (!IsFiniteVec3(mins) || !IsFiniteVec3(maxs) || !std::isfinite(cellSize) || cellSize <= 0.0f) {
        se::vm::AddBool(false, inst);
        return;
    }

    const bool ok = se::navmesh::BuildBoxGrid(mins, maxs, cellSize);
    if (ok) {
        const auto stats = se::navmesh::GetStats();
        se::log::Info("navmesh", "built box grid (polys=%u cellSize=%.2f)",
                      stats.polyCount, cellSize);
    }
    se::vm::AddBool(ok, inst);
}

void __cdecl GScr_SE_NavAddObstacle() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    if (se::vm::GetNumParam(inst) < 3u ||
        se::vm::GetType(1u, inst) != se::vm::kVarVector ||
        se::vm::GetType(2u, inst) != se::vm::kVarVector) {
        se::vm::AddBool(false, inst);
        return;
    }

    const char* id = ReadParamStringSafe(0u, inst);
    float mins[3]{};
    float maxs[3]{};
    se::vm::GetVector(1u, mins, inst);
    se::vm::GetVector(2u, maxs, inst);
    if (!id || !id[0] || !IsFiniteVec3(mins) || !IsFiniteVec3(maxs)) {
        se::vm::AddBool(false, inst);
        return;
    }

    const bool ok = se::navmesh::AddObstacle(id, mins, maxs);
    se::vm::AddBool(ok, inst);
}

void __cdecl GScr_SE_NavRemoveObstacle() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    const char* id = ReadParamStringSafe(0u, inst);
    const bool ok = (id && id[0]) ? se::navmesh::RemoveObstacle(id) : false;
    se::vm::AddBool(ok, inst);
}

void __cdecl GScr_SE_NavClearObstacles() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    se::navmesh::ClearObstacles();
    se::vm::AddBool(true, inst);
}

// =========================================================================
// Shared GSC + CSC Query Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_NavFindPath() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 2u ||
        se::vm::GetType(0u, Inst) != se::vm::kVarVector ||
        se::vm::GetType(1u, Inst) != se::vm::kVarVector) {
        se::vm::MakeArray(Inst);
        return;
    }

    float start[3]{};
    float end[3]{};
    se::vm::GetVector(0u, start, Inst);
    se::vm::GetVector(1u, end, Inst);
    if (!IsFiniteVec3(start) || !IsFiniteVec3(end)) {
        se::vm::MakeArray(Inst);
        return;
    }

    std::uint16_t flags = 0xFFFFu;
    if (argc >= 3u && se::vm::IsDefined(2u, Inst)) {
        const int rawFlags = ReadParamInt(2u, Inst, 0xFFFF);
        flags = static_cast<std::uint16_t>(rawFlags & 0xFFFF);
    }

    std::vector<se::navmesh::NavVec3> waypoints;
    if (se::navmesh::IsLoaded()) {
        se::navmesh::FindPath(start, end, waypoints, flags);
    }

    se::vm::MakeArray(Inst);
    for (const auto& wp : waypoints) {
        const float v[3]{ wp.x, wp.y, wp.z };
        se::vm::AddVector(v, Inst);
        se::vm::AddArray(Inst);
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_NavRaycast() {
    se::navmesh::NavRaycastResult res{};
    float start[3]{0.0f, 0.0f, 0.0f};
    float end[3]{0.0f, 0.0f, 0.0f};

    if (se::vm::GetNumParam(Inst) >= 2u &&
        se::vm::GetType(0u, Inst) == se::vm::kVarVector &&
        se::vm::GetType(1u, Inst) == se::vm::kVarVector) {
        se::vm::GetVector(0u, start, Inst);
        se::vm::GetVector(1u, end, Inst);
        if (IsFiniteVec3(start) && IsFiniteVec3(end)) {
            res.hitPos = se::navmesh::NavVec3{ end[0], end[1], end[2] };
            if (se::navmesh::IsLoaded()) {
                se::navmesh::Raycast(start, end, res);
            }
        }
    }

    const float pos[3]{ res.hitPos.x, res.hitPos.y, res.hitPos.z };
    const float norm[3]{ res.hitNormal.x, res.hitNormal.y, res.hitNormal.z };

    se::vm::MakeArray(Inst);
    se::vm::AddArrayKeyInt("hit", res.hit ? 1 : 0, Inst);
    AddStructFloat("fraction", res.t, Inst);
    AddStructVec("position", pos, Inst);
    AddStructVec("normal", norm, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_NavFindNearestPoint() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 1u || se::vm::GetType(0u, Inst) != se::vm::kVarVector || !se::navmesh::IsLoaded()) {
        se::vm::AddUndefined(Inst);
        return;
    }

    float pos[3]{};
    se::vm::GetVector(0u, pos, Inst);
    if (!IsFiniteVec3(pos)) {
        se::vm::AddUndefined(Inst);
        return;
    }

    float extBuf[3]{};
    const float* extPtr = nullptr;
    if (argc >= 2u && se::vm::GetType(1u, Inst) == se::vm::kVarVector) {
        se::vm::GetVector(1u, extBuf, Inst);
        if (!IsFiniteVec3(extBuf)) {
            se::vm::AddUndefined(Inst);
            return;
        }
        extPtr = extBuf;
    }

    se::navmesh::NavVec3 nearest{};
    if (!se::navmesh::FindNearestPoint(pos, extPtr, nearest)) {
        se::vm::AddUndefined(Inst);
        return;
    }

    const float out[3]{ nearest.x, nearest.y, nearest.z };
    se::vm::AddVector(out, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_NavGetStats() {
    const auto stats = se::navmesh::GetStats();
    se::vm::MakeArray(Inst);
    se::vm::AddArrayKeyInt("loaded", stats.loaded ? 1 : 0, Inst);
    se::vm::AddArrayKeyInt("poly_count", static_cast<int>(stats.polyCount), Inst);
    se::vm::AddArrayKeyInt("obstacle_count", static_cast<int>(stats.obstacleCount), Inst);
    se::vm::AddArrayKeyInt("tile_count", static_cast<int>(stats.tileCount), Inst);
    se::vm::AddArrayKeyInt("blocked_poly_count", static_cast<int>(stats.blockedPolyCount), Inst);
}

} // namespace

// =========================================================================
// Public Coordinator Entry Points
// =========================================================================

void SE_RegisterNavMeshBuiltins() {
    using namespace se::script_reg;

    RegisterFeature("navmesh");
    RegisterFeature("navmesh_detour");

    // Server GSC mutators
    Register(Domain::ServerFunc, "se_navloadmesh",         (void*)&GScr_SE_NavLoadMesh);
    Register(Domain::ServerFunc, "se_navbuildboxgrid",     (void*)&GScr_SE_NavBuildBoxGrid);
    Register(Domain::ServerFunc, "se_navaddobstacle",      (void*)&GScr_SE_NavAddObstacle);
    Register(Domain::ServerFunc, "se_navremoveobstacle",   (void*)&GScr_SE_NavRemoveObstacle);
    Register(Domain::ServerFunc, "se_navclearobstacles",   (void*)&GScr_SE_NavClearObstacles);

    // Server GSC queries
    Register(Domain::ServerFunc, "se_navfindpath",         (void*)&Builtin_SE_NavFindPath<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ServerFunc, "se_navraycast",          (void*)&Builtin_SE_NavRaycast<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ServerFunc, "se_navfindnearestpoint", (void*)&Builtin_SE_NavFindNearestPoint<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ServerFunc, "se_navgetstats",         (void*)&Builtin_SE_NavGetStats<SCRIPTINSTANCE_SERVER>);

    // Client CSC read-only queries
    Register(Domain::ClientFunc, "se_navfindpath",         (void*)&Builtin_SE_NavFindPath<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ClientFunc, "se_navraycast",          (void*)&Builtin_SE_NavRaycast<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ClientFunc, "se_navfindnearestpoint", (void*)&Builtin_SE_NavFindNearestPoint<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ClientFunc, "se_navgetstats",         (void*)&Builtin_SE_NavGetStats<SCRIPTINSTANCE_CLIENT>);
}

void SE_ShutdownNavMesh() {
    se::navmesh::ResetAll();
}

void SE_ShutdownNavMesh(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER) return;
    SE_ShutdownNavMesh();
}
