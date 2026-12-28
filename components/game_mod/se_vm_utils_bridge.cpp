#include "stdafx.h"
#include "se_vm_utils_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_stdlib_bridge.hpp"
#include "bg_weapons.h"
#include "g_main_mp.h"

#include "../se_core/se_async_worker.hpp"
#include "../se_core/se_collections.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../se_core/se_spatial.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using G_TraceCapsule_t = void(__cdecl*)(trace_t* results, const float* start, const float* mins,
                                        const float* maxs, const float* end, int passEntityNum,
                                        int contentMask, void* colContext);
using ColContextInit_t = void(__thiscall*)(void* ctx);
const auto kG_TraceCapsule = reinterpret_cast<G_TraceCapsule_t>(0x004EE360u);
const auto kColContextInit = reinterpret_cast<ColContextInit_t>(0x004B3E90u);

// Async job callback registry (jobId -> VAR_FUNCTION handle + scriptInst)
struct AsyncCallbackRec {
    unsigned int funcHandle = 0u;
    scriptInstance_t inst = SCRIPTINSTANCE_SERVER;
};

std::mutex g_asyncCbMutex;
std::unordered_map<std::uint32_t, AsyncCallbackRec> g_asyncCallbacks;
std::atomic<std::uint32_t> g_nextAsyncJobId{1u};

bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

int SafeFloatToInt(float v, int defVal) noexcept {
    if (!std::isfinite(v)) return defVal;
    const double d = static_cast<double>(v);
    if (d >= static_cast<double>((std::numeric_limits<int>::max)())) {
        return (std::numeric_limits<int>::max)();
    }
    if (d <= static_cast<double>((std::numeric_limits<int>::min)())) {
        return (std::numeric_limits<int>::min)();
    }
    return static_cast<int>(d);
}

const char* ReadStringArgSafe(unsigned int idx, scriptInstance_t inst) {
    if (idx >= se::vm::GetNumParam(inst)) return nullptr;
    const int t = se::vm::GetType(idx, inst);
    if (t != se::vm::kVarString && t != se::vm::kVarIString) return nullptr;
    return se::vm::GetString(idx, inst);
}

se::collections::ColValue ReadColValueArg(unsigned int idx, scriptInstance_t inst) {
    using se::collections::ColValue;
    if (idx >= se::vm::GetNumParam(inst)) return ColValue::MakeNull();
    const int t = se::vm::GetType(idx, inst);
    switch (t) {
    case se::vm::kVarInteger:
        return ColValue::MakeInt(se::vm::GetInt(idx, inst));
    case se::vm::kVarFloat: {
        const float f = se::vm::GetFloat(idx, inst);
        return std::isfinite(f) ? ColValue::MakeFloat(static_cast<double>(f)) : ColValue::MakeNull();
    }
    case se::vm::kVarString:
    case se::vm::kVarIString: {
        const char* s = se::vm::GetString(idx, inst);
        return ColValue::MakeString(s ? s : "");
    }
    case se::vm::kVarVector: {
        float v[3]{0.0f, 0.0f, 0.0f};
        se::vm::GetVector(idx, v, inst);
        return IsFiniteVec3(v) ? ColValue::MakeVec3(v) : ColValue::MakeNull();
    }
    default:
        return ColValue::MakeNull();
    }
}

void PushColValueReturn(const se::collections::ColValue& val, scriptInstance_t inst) {
    using se::collections::ValueType;
    switch (val.type) {
    case ValueType::Bool:
        se::vm::AddBool(val.boolVal, inst);
        break;
    case ValueType::Int:
        se::vm::AddInt(static_cast<int>(val.intVal), inst);
        break;
    case ValueType::Float:
        se::vm::AddFloat(static_cast<float>(val.floatVal), inst);
        break;
    case ValueType::String:
        se::vm::AddString(val.strVal.c_str(), inst);
        break;
    case ValueType::Vec3:
        se::vm::AddVector(val.vec3Val, inst);
        break;
    case ValueType::Null:
    default:
        se::vm::AddUndefined(inst);
        break;
    }
}

int ReadIntArg(unsigned int idx, scriptInstance_t inst, int defVal = 0) {
    if (idx >= se::vm::GetNumParam(inst)) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return SafeFloatToInt(se::vm::GetFloat(idx, inst), defVal);
    return defVal;
}

std::uint32_t ReadHandleArg(unsigned int idx, scriptInstance_t inst) {
    const int raw = ReadIntArg(idx, inst, 0);
    return (raw > 0) ? static_cast<std::uint32_t>(raw) : 0u;
}

bool TryReadFiniteFloatArg(unsigned int idx, scriptInstance_t inst, float& outVal) {
    if (idx >= se::vm::GetNumParam(inst)) return false;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(idx, inst);
        if (!std::isfinite(v)) return false;
        outVal = v;
        return true;
    }
    if (t == se::vm::kVarInteger) {
        outVal = static_cast<float>(se::vm::GetInt(idx, inst));
        return true;
    }
    return false;
}

bool ReadOptionalFiniteFloatArg(unsigned int idx, scriptInstance_t inst, float defVal, float& outVal) {
    if (idx >= se::vm::GetNumParam(inst) || se::vm::GetType(idx, inst) == se::vm::kVarUndefined) {
        outVal = defVal;
        return true;
    }
    return TryReadFiniteFloatArg(idx, inst, outVal);
}

float ReadFloatArg(unsigned int idx, scriptInstance_t inst, float defVal = 0.0f) {
    float v = defVal;
    return TryReadFiniteFloatArg(idx, inst, v) ? v : defVal;
}

// =========================================================================
// 1. Off-VM Hash Maps (SE_Map*)
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_MapCreate() {
    se::vm::AddInt(static_cast<int>(se::collections::MapCreate(static_cast<int>(Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_MapSet() {
    if (se::vm::GetNumParam(Inst) < 3u) { se::vm::AddBool(false, Inst); return; }
    const auto h = ReadHandleArg(0u, Inst);
    const char* k = ReadStringArgSafe(1u, Inst);
    if (!k) { se::vm::AddBool(false, Inst); return; }
    se::vm::AddBool(se::collections::MapSet(h, k, ReadColValueArg(2u, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_MapGet() {
    if (se::vm::GetNumParam(Inst) < 2u) { se::vm::AddUndefined(Inst); return; }
    const auto h = ReadHandleArg(0u, Inst);
    const char* k = ReadStringArgSafe(1u, Inst);
    se::collections::ColValue val{};
    if (!k || !se::collections::MapGet(h, k, val)) {
        if (se::vm::GetNumParam(Inst) >= 3u) {
            PushColValueReturn(ReadColValueArg(2u, Inst), Inst);
        } else {
            se::vm::AddUndefined(Inst);
        }
        return;
    }
    PushColValueReturn(val, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_MapHas() {
    if (se::vm::GetNumParam(Inst) < 2u) { se::vm::AddBool(false, Inst); return; }
    const auto h = ReadHandleArg(0u, Inst);
    const char* k = ReadStringArgSafe(1u, Inst);
    se::vm::AddBool(k ? se::collections::MapHas(h, k) : false, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_MapRemove() {
    if (se::vm::GetNumParam(Inst) < 2u) { se::vm::AddBool(false, Inst); return; }
    const auto h = ReadHandleArg(0u, Inst);
    const char* k = ReadStringArgSafe(1u, Inst);
    se::vm::AddBool(k ? se::collections::MapRemove(h, k) : false, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_MapKeys() {
    const auto h = ReadHandleArg(0u, Inst);
    const auto keys = se::collections::MapKeys(h);
    se::vm::MakeArray(Inst);
    for (const auto& k : keys) {
        se::vm::AddString(k.c_str(), Inst);
        se::vm::AddArray(Inst);
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_MapSize() {
    const auto h = ReadHandleArg(0u, Inst);
    se::vm::AddInt(static_cast<int>(se::collections::MapSize(h)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_MapClear() {
    const auto h = ReadHandleArg(0u, Inst);
    se::vm::AddBool(se::collections::MapClear(h), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_MapDestroy() {
    const auto h = ReadHandleArg(0u, Inst);
    se::vm::AddBool(se::collections::MapDestroy(h), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_MapToJson() {
    const auto h = ReadHandleArg(0u, Inst);
    const bool pretty = ReadIntArg(1u, Inst, 0) != 0;
    std::string out;
    if (!se::collections::MapToJson(h, out, pretty)) {
        se::vm::AddString("{}", Inst);
        return;
    }
    se::vm::AddString(out.c_str(), Inst);
}

// =========================================================================
// 2. Off-VM Lists (SE_List*)
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ListCreate() {
    se::vm::AddInt(static_cast<int>(se::collections::ListCreate(static_cast<int>(Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ListPush() {
    if (se::vm::GetNumParam(Inst) < 2u) { se::vm::AddBool(false, Inst); return; }
    const auto h = ReadHandleArg(0u, Inst);
    se::vm::AddBool(se::collections::ListPush(h, ReadColValueArg(1u, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ListPop() {
    const auto h = ReadHandleArg(0u, Inst);
    se::collections::ColValue v{};
    if (!se::collections::ListPop(h, v)) { se::vm::AddUndefined(Inst); return; }
    PushColValueReturn(v, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ListGet() {
    if (se::vm::GetNumParam(Inst) < 2u) { se::vm::AddUndefined(Inst); return; }
    const auto h = ReadHandleArg(0u, Inst);
    const int idx = ReadIntArg(1u, Inst, -1);
    se::collections::ColValue v{};
    if (idx < 0 || !se::collections::ListGet(h, static_cast<std::size_t>(idx), v)) {
        se::vm::AddUndefined(Inst);
        return;
    }
    PushColValueReturn(v, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ListSet() {
    if (se::vm::GetNumParam(Inst) < 3u) { se::vm::AddBool(false, Inst); return; }
    const auto h = ReadHandleArg(0u, Inst);
    const int idx = ReadIntArg(1u, Inst, -1);
    if (idx < 0) { se::vm::AddBool(false, Inst); return; }
    se::vm::AddBool(se::collections::ListSet(h, static_cast<std::size_t>(idx), ReadColValueArg(2u, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ListSort() {
    const auto h = ReadHandleArg(0u, Inst);
    const bool desc = ReadIntArg(1u, Inst, 0) != 0;
    se::vm::AddBool(se::collections::ListSort(h, desc), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ListSlice() {
    const auto h = ReadHandleArg(0u, Inst);
    const int s = ReadIntArg(1u, Inst, 0);
    const int e = ReadIntArg(2u, Inst, static_cast<int>(se::collections::ListSize(h)));
    const auto slice = se::collections::ListSlice(h, s, e);
    se::vm::MakeArray(Inst);
    for (const auto& v : slice) {
        PushColValueReturn(v, Inst);
        se::vm::AddArray(Inst);
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ListSize() {
    se::vm::AddInt(static_cast<int>(se::collections::ListSize(ReadHandleArg(0u, Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ListClear() {
    se::vm::AddBool(se::collections::ListClear(ReadHandleArg(0u, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ListDestroy() {
    se::vm::AddBool(se::collections::ListDestroy(ReadHandleArg(0u, Inst)), Inst);
}

// =========================================================================
// 3. Off-VM String Sets (SE_Set*) & Priority Queues (SE_PQueue*)
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetCreate() {
    se::vm::AddInt(static_cast<int>(se::collections::SetCreate(static_cast<int>(Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetAdd() {
    if (se::vm::GetNumParam(Inst) < 2u) { se::vm::AddBool(false, Inst); return; }
    const auto h = ReadHandleArg(0u, Inst);
    const char* k = ReadStringArgSafe(1u, Inst);
    se::vm::AddBool(k ? se::collections::SetAdd(h, k) : false, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetHas() {
    if (se::vm::GetNumParam(Inst) < 2u) { se::vm::AddBool(false, Inst); return; }
    const auto h = ReadHandleArg(0u, Inst);
    const char* k = ReadStringArgSafe(1u, Inst);
    se::vm::AddBool(k ? se::collections::SetHas(h, k) : false, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetRemove() {
    if (se::vm::GetNumParam(Inst) < 2u) { se::vm::AddBool(false, Inst); return; }
    const auto h = ReadHandleArg(0u, Inst);
    const char* k = ReadStringArgSafe(1u, Inst);
    se::vm::AddBool(k ? se::collections::SetRemove(h, k) : false, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetToArray() {
    const auto h = ReadHandleArg(0u, Inst);
    const auto items = se::collections::SetToArray(h);
    se::vm::MakeArray(Inst);
    for (const auto& s : items) {
        se::vm::AddString(s.c_str(), Inst);
        se::vm::AddArray(Inst);
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetSize() {
    se::vm::AddInt(static_cast<int>(se::collections::SetSize(ReadHandleArg(0u, Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetClear() {
    se::vm::AddBool(se::collections::SetClear(ReadHandleArg(0u, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetDestroy() {
    se::vm::AddBool(se::collections::SetDestroy(ReadHandleArg(0u, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_PQueueCreate() {
    se::vm::AddInt(static_cast<int>(se::collections::PQueueCreate(static_cast<int>(Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_PQueuePush() {
    if (se::vm::GetNumParam(Inst) < 3u) { se::vm::AddBool(false, Inst); return; }
    const auto h = ReadHandleArg(0u, Inst);
    float prio = 0.0f;
    if (!TryReadFiniteFloatArg(1u, Inst, prio)) { se::vm::AddBool(false, Inst); return; }
    se::vm::AddBool(se::collections::PQueuePush(h, prio, ReadColValueArg(2u, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_PQueuePop() {
    const auto h = ReadHandleArg(0u, Inst);
    se::collections::ColValue v{};
    float prio = 0.0f;
    if (!se::collections::PQueuePop(h, v, prio)) { se::vm::AddUndefined(Inst); return; }
    PushColValueReturn(v, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_PQueuePeek() {
    const auto h = ReadHandleArg(0u, Inst);
    se::collections::ColValue v{};
    float prio = 0.0f;
    if (!se::collections::PQueuePeek(h, v, prio)) { se::vm::AddUndefined(Inst); return; }
    PushColValueReturn(v, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_PQueueSize() {
    se::vm::AddInt(static_cast<int>(se::collections::PQueueSize(ReadHandleArg(0u, Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_PQueueClear() {
    se::vm::AddBool(se::collections::PQueueClear(ReadHandleArg(0u, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_PQueueDestroy() {
    se::vm::AddBool(se::collections::PQueueDestroy(ReadHandleArg(0u, Inst)), Inst);
}

// =========================================================================
// 4. Spatial Index, World Anchors, Safe Placement & Loaded Weapon Roster
// =========================================================================

std::uint32_t ParseCategoryMask(const char* filterStr) {
    if (!filterStr || !filterStr[0] || _stricmp(filterStr, "all") == 0 || _stricmp(filterStr, "any") == 0) {
        return se::spatial::kCategoryAny;
    }
    std::uint32_t mask = 0u;
    std::string s(filterStr);
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (s.find("player") != std::string::npos) mask |= se::spatial::kCategoryPlayer;
    if (s.find("actor") != std::string::npos || s.find("ai") != std::string::npos || s.find("zombie") != std::string::npos) {
        mask |= se::spatial::kCategoryActor;
    }
    if (s.find("item") != std::string::npos) mask |= se::spatial::kCategoryItem;
    if (s.find("trigger") != std::string::npos) mask |= se::spatial::kCategoryTrigger;
    if (s.find("anchor") != std::string::npos) mask |= se::spatial::kCategoryAnchor;
    return mask;
}

void RebuildSpatialIndexFromLiveEntities() {
    std::vector<se::spatial::SpatialEntity> ents;
    ents.reserve(256u);
    for (int i = 0; i < MAX_GENTITIES; ++i) {
        const auto* raw = reinterpret_cast<const std::uint8_t*>(&g_entities[i]);
        if (raw[0xDDu] == 0u) continue; // !r.inuse
        se::spatial::SpatialEntity e{};
        e.entNum = i;
        std::memcpy(e.origin, raw + 0x11Cu, sizeof(e.origin)); // r.currentOrigin
        std::uint16_t clsId = 0u;
        std::uint16_t tgtId = 0u;
        std::memcpy(&clsId, raw + 0x15Cu, sizeof(clsId));
        std::memcpy(&tgtId, raw + 0x164u, sizeof(tgtId));
        const char* cls = clsId ? se::vm::SL_ConvertToString(clsId, SCRIPTINSTANCE_SERVER) : "";
        const char* tgt = tgtId ? se::vm::SL_ConvertToString(tgtId, SCRIPTINSTANCE_SERVER) : "";
        e.classname = cls ? cls : "";
        e.targetname = tgt ? tgt : "";

        std::uint32_t mask = se::spatial::kCategoryCustom;
        if (g_entities[i].client != nullptr) {
            mask = se::spatial::kCategoryPlayer;
        } else if (e.classname.rfind("actor_", 0) == 0) {
            mask = se::spatial::kCategoryActor;
        } else if (e.classname.rfind("trigger_", 0) == 0) {
            mask = se::spatial::kCategoryTrigger;
        } else if (e.classname.rfind("weapon_", 0) == 0 || e.classname.rfind("item_", 0) == 0) {
            mask = se::spatial::kCategoryItem;
        }
        if (!se::spatial::ClassifyAnchorKind(e.classname, e.targetname).empty()) {
            mask |= se::spatial::kCategoryAnchor;
        }
        e.categoryMask = mask;
        ents.push_back(std::move(e));
    }
    se::spatial::GlobalSpatialHash().Rebuild(ents);
}

void PushSpatialHitsAsEntityArray(const std::vector<se::spatial::SpatialQueryHit>& hits) {
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    for (const auto& h : hits) {
        if (h.entity.entNum < 0 || h.entity.entNum >= MAX_GENTITIES) continue;
        se::vm::AddEntity(&g_entities[h.entity.entNum], SCRIPTINSTANCE_SERVER);
        se::vm::AddArray(SCRIPTINSTANCE_SERVER);
    }
}

void __cdecl GScr_SE_SpatialRebuild() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) >= 1u) {
        const float cell = ReadFloatArg(0u, SCRIPTINSTANCE_SERVER, se::spatial::kDefaultCellSize);
        if (cell >= 32.0f && cell <= 4096.0f) {
            se::spatial::GlobalSpatialHash().SetCellSize(cell);
        }
    }
    RebuildSpatialIndexFromLiveEntities();
    se::vm::AddInt(static_cast<int>(se::spatial::GlobalSpatialHash().EntityCount()), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_SpatialQueryRadius() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2u ||
        se::vm::GetType(0u, SCRIPTINSTANCE_SERVER) != se::vm::kVarVector) {
        se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
        return;
    }
    float org[3]{};
    se::vm::GetVector(0u, org, SCRIPTINSTANCE_SERVER);
    float radius = 256.0f;
    if (!IsFiniteVec3(org) || !TryReadFiniteFloatArg(1u, SCRIPTINSTANCE_SERVER, radius)) {
        se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
        return;
    }
    if (se::spatial::GlobalSpatialHash().IsEmpty()) {
        RebuildSpatialIndexFromLiveEntities();
    }
    const char* filterStr = ReadStringArgSafe(2u, SCRIPTINSTANCE_SERVER);
    const auto hits = se::spatial::GlobalSpatialHash().QueryRadius(org, radius, ParseCategoryMask(filterStr));
    PushSpatialHitsAsEntityArray(hits);
}

void __cdecl GScr_SE_SpatialGetNearest() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2u ||
        se::vm::GetType(0u, SCRIPTINSTANCE_SERVER) != se::vm::kVarVector) {
        se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
        return;
    }
    float org[3]{};
    se::vm::GetVector(0u, org, SCRIPTINSTANCE_SERVER);
    float maxDist = 2048.0f;
    if (!IsFiniteVec3(org) || !ReadOptionalFiniteFloatArg(2u, SCRIPTINSTANCE_SERVER, 2048.0f, maxDist)) {
        se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
        return;
    }
    if (se::spatial::GlobalSpatialHash().IsEmpty()) {
        RebuildSpatialIndexFromLiveEntities();
    }
    const int count = (std::max)(1, (std::min)(128, ReadIntArg(1u, SCRIPTINSTANCE_SERVER, 8)));
    const char* filterStr = ReadStringArgSafe(3u, SCRIPTINSTANCE_SERVER);
    const auto hits = se::spatial::GlobalSpatialHash().GetNearest(org, static_cast<std::size_t>(count), maxDist, ParseCategoryMask(filterStr));
    PushSpatialHitsAsEntityArray(hits);
}

void __cdecl GScr_SE_SpatialGetVisibleInFov() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 4u ||
        se::vm::GetType(0u, SCRIPTINSTANCE_SERVER) != se::vm::kVarVector ||
        se::vm::GetType(3u, SCRIPTINSTANCE_SERVER) != se::vm::kVarVector) {
        se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
        return;
    }
    float eye[3]{};
    float fwd[3]{};
    se::vm::GetVector(0u, eye, SCRIPTINSTANCE_SERVER);
    se::vm::GetVector(3u, fwd, SCRIPTINSTANCE_SERVER);
    float radius = 512.0f;
    float fovDeg = 90.0f;
    if (!IsFiniteVec3(eye) || !IsFiniteVec3(fwd) ||
        !TryReadFiniteFloatArg(1u, SCRIPTINSTANCE_SERVER, radius) ||
        !TryReadFiniteFloatArg(2u, SCRIPTINSTANCE_SERVER, fovDeg)) {
        se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
        return;
    }
    if (se::spatial::GlobalSpatialHash().IsEmpty()) {
        RebuildSpatialIndexFromLiveEntities();
    }
    const char* filterStr = ReadStringArgSafe(4u, SCRIPTINSTANCE_SERVER);
    const auto hits = se::spatial::GlobalSpatialHash().GetVisibleInFov(eye, radius, fovDeg, fwd, ParseCategoryMask(filterStr));
    PushSpatialHitsAsEntityArray(hits);
}

void __cdecl GScr_SE_GetWorldAnchors() {
    const char* kindFilter = ReadStringArgSafe(0u, SCRIPTINSTANCE_SERVER);
    std::string filterLower;
    if (kindFilter && kindFilter[0]) {
        filterLower = kindFilter;
        std::transform(filterLower.begin(), filterLower.end(), filterLower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    }

    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    for (int i = 0; i < MAX_GENTITIES; ++i) {
        const auto* raw = reinterpret_cast<const std::uint8_t*>(&g_entities[i]);
        if (raw[0xDDu] == 0u) continue;
        std::uint16_t clsId = 0u;
        std::uint16_t tgtId = 0u;
        std::memcpy(&clsId, raw + 0x15Cu, sizeof(clsId));
        std::memcpy(&tgtId, raw + 0x164u, sizeof(tgtId));
        const char* cls = clsId ? se::vm::SL_ConvertToString(clsId, SCRIPTINSTANCE_SERVER) : "";
        const char* tgt = tgtId ? se::vm::SL_ConvertToString(tgtId, SCRIPTINSTANCE_SERVER) : "";
        const std::string kind = se::spatial::ClassifyAnchorKind(cls ? cls : "", tgt ? tgt : "");
        if (kind.empty()) continue;
        if (!filterLower.empty() && filterLower != "all" && kind != filterLower) continue;

        float org[3]{};
        std::memcpy(org, raw + 0x11Cu, sizeof(org));
        se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
        se::vm::AddArrayKeyString("kind", kind.c_str(), SCRIPTINSTANCE_SERVER);
        se::vm::AddVector(org, SCRIPTINSTANCE_SERVER);
        {
            const unsigned int kOrg = se::vm::SL_GetString("origin", 0u, SCRIPTINSTANCE_SERVER);
            se::vm::AddArrayStringIndexed(kOrg, SCRIPTINSTANCE_SERVER);
            se::vm::SL_RemoveRefToString(SCRIPTINSTANCE_SERVER, kOrg);
        }
        se::vm::AddArrayKeyString("classname", cls ? cls : "", SCRIPTINSTANCE_SERVER);
        se::vm::AddArrayKeyString("targetname", tgt ? tgt : "", SCRIPTINSTANCE_SERVER);
        se::vm::AddArrayKeyInt("entnum", i, SCRIPTINSTANCE_SERVER);
        se::vm::AddArray(SCRIPTINSTANCE_SERVER);
    }
}

void __cdecl GScr_SE_FindSafePlacementNear() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1u ||
        se::vm::GetType(0u, SCRIPTINSTANCE_SERVER) != se::vm::kVarVector) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    float org[3]{};
    se::vm::GetVector(0u, org, SCRIPTINSTANCE_SERVER);
    float minR = 32.0f;
    float maxR = 256.0f;
    float clearance = 24.0f;
    if (!IsFiniteVec3(org) ||
        !ReadOptionalFiniteFloatArg(1u, SCRIPTINSTANCE_SERVER, 32.0f, minR) ||
        !ReadOptionalFiniteFloatArg(2u, SCRIPTINSTANCE_SERVER, 256.0f, maxR) ||
        !ReadOptionalFiniteFloatArg(3u, SCRIPTINSTANCE_SERVER, 24.0f, clearance) ||
        minR < 0.0f || maxR < minR || clearance < 0.0f) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }

    auto traceFloor = [](const float probePos[3], float& outFloorZ) -> bool {
        if (!IsFiniteVec3(probePos)) return false;
        alignas(16) std::uint8_t colCtx[0x28]{};
        kColContextInit(colCtx);
        trace_t tr{};
        tr.fraction = 1.0f;
        const float start[3] = {probePos[0], probePos[1], probePos[2] + 48.0f};
        const float end[3]   = {probePos[0], probePos[1], probePos[2] - 128.0f};
        const float zero[3]  = {0.0f, 0.0f, 0.0f};
        kG_TraceCapsule(&tr, start, zero, zero, end, 1023, 0x02810011, colCtx);
        if (tr.fraction >= 0.999f || tr.fraction <= 0.001f) return false;
        outFloorZ = start[2] + (end[2] - start[2]) * tr.fraction;
        return std::isfinite(outFloorZ);
    };

    auto traceClear = [](const float pos[3], float rad) -> bool {
        if (!IsFiniteVec3(pos) || !std::isfinite(rad) || rad < 0.0f) return false;
        alignas(16) std::uint8_t colCtx[0x28]{};
        kColContextInit(colCtx);
        trace_t tr{};
        tr.fraction = 1.0f;
        const float start[3] = {pos[0], pos[1], pos[2] + 8.0f};
        const float end[3]   = {pos[0], pos[1], pos[2] + 64.0f};
        const float mins[3]  = {-rad, -rad, 0.0f};
        const float maxs[3]  = {rad, rad, 16.0f};
        kG_TraceCapsule(&tr, start, mins, maxs, end, 1023, 0x02810011, colCtx);
        return tr.fraction >= 0.99f;
    };

    const auto res = se::spatial::FindSafePlacementNear(org, minR, maxR, clearance, traceFloor, traceClear, {});
    if (!res.found) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddVector(res.origin, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_GetLoadedWeaponRoster() {
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    const int count = static_cast<int>(BG_GetNumWeapons());
    for (int i = 1; i < count; ++i) {
        const WeaponVariantDef* wvd = BG_GetWeaponVariantDef(static_cast<unsigned int>(i));
        if (!wvd || !wvd->szInternalName || !wvd->szInternalName[0]) continue;
        se::vm::AddString(wvd->szInternalName, SCRIPTINSTANCE_SERVER);
        se::vm::AddArray(SCRIPTINSTANCE_SERVER);
    }
}

// =========================================================================
// 5. Synchronous LZ4 + Background Async Worker Pool (SE_Async*)
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_CompressLZ4() {
    if (se::vm::GetNumParam(Inst) < 1u) { se::vm::AddString("", Inst); return; }
    const char* s = ReadStringArgSafe(0u, Inst);
    std::string b64;
    if (!s || !se::async_worker::CompressLZ4Base64(s, b64)) {
        se::vm::AddString("", Inst);
        return;
    }
    se::vm::AddString(b64.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_DecompressLZ4() {
    if (se::vm::GetNumParam(Inst) < 1u) { se::vm::AddString("", Inst); return; }
    const char* s = ReadStringArgSafe(0u, Inst);
    std::string raw;
    if (!s || !se::async_worker::DecompressLZ4Base64(s, raw)) {
        se::vm::AddString("", Inst);
        return;
    }
    se::vm::AddString(raw.c_str(), Inst);
}

unsigned int TryReadCallbackArg(unsigned int idx, scriptInstance_t inst) {
    if (idx >= se::vm::GetNumParam(inst)) return 0u;
    if (se::vm::GetType(idx, inst) != se::vm::kVarFunction) return 0u;
    return static_cast<unsigned int>(se::vm::GetFunc(idx, inst));
}

void RegisterAsyncCallback(std::uint32_t jobId, unsigned int fn, scriptInstance_t inst) {
    if (fn == 0u) return;
    std::lock_guard<std::mutex> lock(g_asyncCbMutex);
    g_asyncCallbacks[jobId] = AsyncCallbackRec{fn, inst};
}

void __cdecl GScr_SE_AsyncWriteFile() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2u) { se::vm::AddInt(0, SCRIPTINSTANCE_SERVER); return; }
    const char* rel = ReadStringArgSafe(0u, SCRIPTINSTANCE_SERVER);
    const char* data = ReadStringArgSafe(1u, SCRIPTINSTANCE_SERVER);
    const unsigned int cb = TryReadCallbackArg(2u, SCRIPTINSTANCE_SERVER);
    const bool compress = ReadIntArg(3u, SCRIPTINSTANCE_SERVER, 0) != 0;
    if (!rel || !rel[0] || !data) { se::vm::AddInt(0, SCRIPTINSTANCE_SERVER); return; }

    const std::uint32_t id = g_nextAsyncJobId.fetch_add(1u, std::memory_order_relaxed);
    RegisterAsyncCallback(id, cb, SCRIPTINSTANCE_SERVER);
    const bool ok = se::async_worker::GlobalPool().SubmitWriteFile(
        id, se::sfs::GlobalFs().GetRoot(), rel, data, compress, "write", static_cast<int>(SCRIPTINSTANCE_SERVER));
    if (!ok) {
        std::lock_guard<std::mutex> lock(g_asyncCbMutex);
        g_asyncCallbacks.erase(id);
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddInt(static_cast<int>(id), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_AsyncReadFile() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1u) { se::vm::AddInt(0, SCRIPTINSTANCE_SERVER); return; }
    const char* rel = ReadStringArgSafe(0u, SCRIPTINSTANCE_SERVER);
    const unsigned int cb = TryReadCallbackArg(1u, SCRIPTINSTANCE_SERVER);
    const bool decomp = ReadIntArg(2u, SCRIPTINSTANCE_SERVER, 0) != 0;
    if (!rel || !rel[0]) { se::vm::AddInt(0, SCRIPTINSTANCE_SERVER); return; }

    const std::uint32_t id = g_nextAsyncJobId.fetch_add(1u, std::memory_order_relaxed);
    RegisterAsyncCallback(id, cb, SCRIPTINSTANCE_SERVER);
    const bool ok = se::async_worker::GlobalPool().SubmitReadFile(
        id, se::sfs::GlobalFs().GetRoot(), rel, decomp, "read", static_cast<int>(SCRIPTINSTANCE_SERVER));
    if (!ok) {
        std::lock_guard<std::mutex> lock(g_asyncCbMutex);
        g_asyncCallbacks.erase(id);
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddInt(static_cast<int>(id), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_AsyncJsonParse() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1u) { se::vm::AddInt(0, SCRIPTINSTANCE_SERVER); return; }
    const char* txt = ReadStringArgSafe(0u, SCRIPTINSTANCE_SERVER);
    const unsigned int cb = TryReadCallbackArg(1u, SCRIPTINSTANCE_SERVER);
    if (!txt) { se::vm::AddInt(0, SCRIPTINSTANCE_SERVER); return; }

    const std::uint32_t id = g_nextAsyncJobId.fetch_add(1u, std::memory_order_relaxed);
    RegisterAsyncCallback(id, cb, SCRIPTINSTANCE_SERVER);
    const bool ok = se::async_worker::GlobalPool().SubmitJsonParse(
        id, txt, "json_parse", static_cast<int>(SCRIPTINSTANCE_SERVER));
    if (!ok) {
        std::lock_guard<std::mutex> lock(g_asyncCbMutex);
        g_asyncCallbacks.erase(id);
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddInt(static_cast<int>(id), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_AsyncJsonStringify() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1u) { se::vm::AddInt(0, SCRIPTINSTANCE_SERVER); return; }
    const char* txt = ReadStringArgSafe(0u, SCRIPTINSTANCE_SERVER);
    const unsigned int cb = TryReadCallbackArg(1u, SCRIPTINSTANCE_SERVER);
    const bool pretty = ReadIntArg(2u, SCRIPTINSTANCE_SERVER, 0) != 0;
    if (!txt) { se::vm::AddInt(0, SCRIPTINSTANCE_SERVER); return; }

    const std::uint32_t id = g_nextAsyncJobId.fetch_add(1u, std::memory_order_relaxed);
    RegisterAsyncCallback(id, cb, SCRIPTINSTANCE_SERVER);
    const bool ok = se::async_worker::GlobalPool().SubmitJsonStringify(
        id, txt, pretty, "json_stringify", static_cast<int>(SCRIPTINSTANCE_SERVER));
    if (!ok) {
        std::lock_guard<std::mutex> lock(g_asyncCbMutex);
        g_asyncCallbacks.erase(id);
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddInt(static_cast<int>(id), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_AsyncHashFile() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1u) { se::vm::AddInt(0, SCRIPTINSTANCE_SERVER); return; }
    const char* rel = ReadStringArgSafe(0u, SCRIPTINSTANCE_SERVER);
    const unsigned int cb = TryReadCallbackArg(1u, SCRIPTINSTANCE_SERVER);
    if (!rel || !rel[0]) { se::vm::AddInt(0, SCRIPTINSTANCE_SERVER); return; }

    const std::uint32_t id = g_nextAsyncJobId.fetch_add(1u, std::memory_order_relaxed);
    RegisterAsyncCallback(id, cb, SCRIPTINSTANCE_SERVER);
    const bool ok = se::async_worker::GlobalPool().SubmitHashFile(
        id, se::sfs::GlobalFs().GetRoot(), rel, "hash", static_cast<int>(SCRIPTINSTANCE_SERVER));
    if (!ok) {
        std::lock_guard<std::mutex> lock(g_asyncCbMutex);
        g_asyncCallbacks.erase(id);
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddInt(static_cast<int>(id), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_AsyncCancelAll() {
    se::async_worker::GlobalPool().ResetInstance(static_cast<int>(SCRIPTINSTANCE_SERVER));
    {
        std::lock_guard<std::mutex> lock(g_asyncCbMutex);
        g_asyncCallbacks.clear();
    }
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

} // namespace

void SE_RegisterVmUtilsBuiltins() {
    using namespace se::script_reg;

    RegisterFeature("collections");
    RegisterFeature("spatial_queries");
    RegisterFeature("world_anchors");
    RegisterFeature("lz4_compression");
    RegisterFeature("async_worker");

    auto regBoth = [](const char* name, void* srv, void* cli) {
        Register(Domain::ServerFunc, name, srv);
        Register(Domain::ClientFunc, name, cli);
    };

    // Collections (GSC + CSC)
    regBoth("se_mapcreate",   (void*)&Builtin_SE_MapCreate<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_MapCreate<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_mapset",      (void*)&Builtin_SE_MapSet<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_MapSet<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_mapget",      (void*)&Builtin_SE_MapGet<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_MapGet<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_maphas",      (void*)&Builtin_SE_MapHas<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_MapHas<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_mapremove",   (void*)&Builtin_SE_MapRemove<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_MapRemove<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_mapkeys",     (void*)&Builtin_SE_MapKeys<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_MapKeys<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_mapsize",     (void*)&Builtin_SE_MapSize<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_MapSize<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_mapclear",    (void*)&Builtin_SE_MapClear<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_MapClear<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_mapdestroy",  (void*)&Builtin_SE_MapDestroy<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_MapDestroy<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_maptojson",   (void*)&Builtin_SE_MapToJson<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_MapToJson<SCRIPTINSTANCE_CLIENT>);

    regBoth("se_listcreate",  (void*)&Builtin_SE_ListCreate<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_ListCreate<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_listpush",    (void*)&Builtin_SE_ListPush<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_ListPush<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_listpop",     (void*)&Builtin_SE_ListPop<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_ListPop<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_listget",     (void*)&Builtin_SE_ListGet<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_ListGet<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_listset",     (void*)&Builtin_SE_ListSet<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_ListSet<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_listsort",    (void*)&Builtin_SE_ListSort<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_ListSort<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_listslice",   (void*)&Builtin_SE_ListSlice<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_ListSlice<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_listsize",    (void*)&Builtin_SE_ListSize<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_ListSize<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_listclear",   (void*)&Builtin_SE_ListClear<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_ListClear<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_listdestroy", (void*)&Builtin_SE_ListDestroy<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_ListDestroy<SCRIPTINSTANCE_CLIENT>);

    regBoth("se_setcreate",   (void*)&Builtin_SE_SetCreate<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_SetCreate<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setadd",      (void*)&Builtin_SE_SetAdd<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_SetAdd<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_sethas",      (void*)&Builtin_SE_SetHas<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_SetHas<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setremove",   (void*)&Builtin_SE_SetRemove<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_SetRemove<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_settoarray",  (void*)&Builtin_SE_SetToArray<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_SetToArray<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setsize",     (void*)&Builtin_SE_SetSize<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_SetSize<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setclear",    (void*)&Builtin_SE_SetClear<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_SetClear<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setdestroy",  (void*)&Builtin_SE_SetDestroy<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_SetDestroy<SCRIPTINSTANCE_CLIENT>);

    regBoth("se_pqueuecreate",  (void*)&Builtin_SE_PQueueCreate<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_PQueueCreate<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_pqueuepush",    (void*)&Builtin_SE_PQueuePush<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_PQueuePush<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_pqueuepop",     (void*)&Builtin_SE_PQueuePop<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_PQueuePop<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_pqueuepeek",    (void*)&Builtin_SE_PQueuePeek<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_PQueuePeek<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_pqueuesize",    (void*)&Builtin_SE_PQueueSize<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_PQueueSize<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_pqueueclear",   (void*)&Builtin_SE_PQueueClear<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_PQueueClear<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_pqueuedestroy", (void*)&Builtin_SE_PQueueDestroy<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_PQueueDestroy<SCRIPTINSTANCE_CLIENT>);

    // LZ4 (GSC + CSC)
    regBoth("se_compresslz4",   (void*)&Builtin_SE_CompressLZ4<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_CompressLZ4<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_decompresslz4", (void*)&Builtin_SE_DecompressLZ4<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_DecompressLZ4<SCRIPTINSTANCE_CLIENT>);

    // Spatial, World Anchors, Roster & Async Worker (Server GSC)
    Register(Domain::ServerFunc, "se_spatialrebuild",         (void*)&GScr_SE_SpatialRebuild);
    Register(Domain::ServerFunc, "se_spatialqueryradius",     (void*)&GScr_SE_SpatialQueryRadius);
    Register(Domain::ServerFunc, "se_spatialgetnearest",      (void*)&GScr_SE_SpatialGetNearest);
    Register(Domain::ServerFunc, "se_spatialgetvisibleinfov", (void*)&GScr_SE_SpatialGetVisibleInFov);
    Register(Domain::ServerFunc, "se_getworldanchors",        (void*)&GScr_SE_GetWorldAnchors);
    Register(Domain::ServerFunc, "se_findsafeplacementnear",  (void*)&GScr_SE_FindSafePlacementNear);
    Register(Domain::ServerFunc, "se_getloadedweaponroster",  (void*)&GScr_SE_GetLoadedWeaponRoster);

    Register(Domain::ServerFunc, "se_asyncwritefile",         (void*)&GScr_SE_AsyncWriteFile);
    Register(Domain::ServerFunc, "se_asyncreadfile",          (void*)&GScr_SE_AsyncReadFile);
    Register(Domain::ServerFunc, "se_asyncjsonparse",         (void*)&GScr_SE_AsyncJsonParse);
    Register(Domain::ServerFunc, "se_asyncjsonstringify",     (void*)&GScr_SE_AsyncJsonStringify);
    Register(Domain::ServerFunc, "se_asynchashfile",          (void*)&GScr_SE_AsyncHashFile);
    Register(Domain::ServerFunc, "se_asynccancelall",         (void*)&GScr_SE_AsyncCancelAll);
}

void SE_VmUtilsTickServer() {
    auto& pool = se::async_worker::GlobalPool();
    if (!pool.HasCompletedJobs() || !se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        return;
    }

    std::vector<se::async_worker::AsyncJobResult> results;
    pool.PollCompleted(results, static_cast<int>(SCRIPTINSTANCE_SERVER));
    for (const auto& r : results) {
        unsigned int fn = 0u;
        {
            std::lock_guard<std::mutex> lock(g_asyncCbMutex);
            auto it = g_asyncCallbacks.find(r.jobId);
            if (it != g_asyncCallbacks.end()) {
                fn = it->second.funcHandle;
                g_asyncCallbacks.erase(it);
            }
        }
        if (fn == 0u) continue;

        std::vector<se::vm::SavedValue> args;
        args.reserve(4);
        args.push_back(se::vm::MakeIntValue(static_cast<int>(r.jobId)));
        args.push_back(se::vm::MakeIntValue(r.success ? 1 : 0));
        args.push_back(se::vm::MakeStringValue(r.data.c_str()));
        args.push_back(se::vm::MakeStringValue(r.error.c_str()));

        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, fn, args, ret);
        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
        se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
    }
}

void SE_ShutdownVmUtils(scriptInstance_t inst) {
    se::collections::ResetInstance(static_cast<int>(inst));
    se::async_worker::GlobalPool().ResetInstance(static_cast<int>(inst));
    if (inst == SCRIPTINSTANCE_SERVER) {
        se::spatial::ResetAll();
        std::lock_guard<std::mutex> lock(g_asyncCbMutex);
        g_asyncCallbacks.clear();
    }
}
