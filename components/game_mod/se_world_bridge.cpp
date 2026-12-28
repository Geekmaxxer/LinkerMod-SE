#include "stdafx.h"
#include "se_world_bridge.hpp"
#include "se_script_vm.hpp"

#include "../se_core/se_log.hpp"
#include "../se_core/se_overlay_state.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../se_core/se_world_ai_state.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// =========================================================================
// Verified Retail BlackOps.exe Addresses (0x00400000)
// =========================================================================

using G_GetEntAnimTreeSafe_t = void*(__cdecl*)(gentity_s* ent);
using XAnimGetAnimsFromTree_t = void*(__cdecl*)(void* tree);
using XAnimClearTreeGoalWeights_t = int(__cdecl*)(void* tree, unsigned int animIndex, float blendTime, int cmdIndex);
using XAnimGetLength_t = double(__cdecl*)(void* anims, int animIndex);
using XAnimSetGoalWeight_t = int(__cdecl*)(DObj* obj, unsigned int animIndex, float goalWeight,
                                           float goalTime, float rate, unsigned int notifyName,
                                           unsigned int notifyType, int bRestart, int cmdIndex);
using XAnimSetTime_t = void(__cdecl*)(void* tree, unsigned int animIndex, float time, int cmdIndex);

using G_LaunchRocket_t = gentity_s*(__cdecl*)(gentity_s* parent, int weaponIndex, const float* start,
                                              float* dir, const float* gunVel, gentity_s* target,
                                              const float* targetOffset);
using G_ExplodeMissile_t = void(__cdecl*)(gentity_s* ent);
using G_GetWeaponIndexForName_t = int(__cdecl*)(const char* name);

using G_TraceCapsule_t = void(__cdecl*)(trace_t* results, const float* start, const float* mins,
                                        const float* maxs, const float* end, int passEntityNum,
                                        int contentMask, void* colContext);
using ColContextInit_t = void(__thiscall*)(void* ctx);

using R_AddOmniLightToScene_t = void(__cdecl*)(float* origin, int defUnused, float radius,
                                               float r, float g, float b);
using SV_SetFogForClient_t = void(__cdecl*)(int clientNum, const char* fogStr);

using Com_GetServerDObj_t = DObj*(__cdecl*)(int entnum);
using Com_GetClientDObj_t = DObj*(__cdecl*)(int handle, int localClientNum);
using DObjGetBoneIndex_t = int(__cdecl*)(DObj* obj, unsigned short name, unsigned char* index, int modelIndex);
using SL_FindLowercaseString_t = unsigned int(__cdecl*)(const char* str, int inst);

const auto kG_GetEntAnimTreeSafe       = reinterpret_cast<G_GetEntAnimTreeSafe_t>(0x00603120u);
const auto kXAnimGetAnimsFromTree      = reinterpret_cast<XAnimGetAnimsFromTree_t>(0x005F4600u);
const auto kXAnimClearTreeGoalWeights  = reinterpret_cast<XAnimClearTreeGoalWeights_t>(0x0041F500u);
const auto kXAnimGetLength             = reinterpret_cast<XAnimGetLength_t>(0x0058DF80u);
const auto kXAnimSetGoalWeight         = reinterpret_cast<XAnimSetGoalWeight_t>(0x004076C0u);
const auto kXAnimSetTime               = reinterpret_cast<XAnimSetTime_t>(0x005E79C0u);

const auto kG_LaunchRocketRaw          = reinterpret_cast<G_LaunchRocket_t>(0x005FFF20u);
const auto kG_GetWeaponIndexForName    = reinterpret_cast<G_GetWeaponIndexForName_t>(0x005C25C0u);

const auto kG_TraceCapsule             = reinterpret_cast<G_TraceCapsule_t>(0x004EE360u);
const auto kColContextInit             = reinterpret_cast<ColContextInit_t>(0x004B3E90u);

const auto kR_AddOmniLightToScene      = reinterpret_cast<R_AddOmniLightToScene_t>(0x006C02A0u);
const auto kSV_SetFogForClient         = reinterpret_cast<SV_SetFogForClient_t>(0x00460040u);

const auto kCom_GetServerDObj          = reinterpret_cast<Com_GetServerDObj_t>(0x0047E340u);
const auto kCom_GetClientDObj          = reinterpret_cast<Com_GetClientDObj_t>(0x00501850u);
const auto kDObjGetBoneIndex           = reinterpret_cast<DObjGetBoneIndex_t>(0x005F8A90u);
const auto kSL_FindLowercaseString     = reinterpret_cast<SL_FindLowercaseString_t>(0x0055ABF0u);

constexpr std::uintptr_t kXAnimInfoPoolAddr    = 0x02770FD8u;
constexpr std::uintptr_t kCgEntitiesPtrAddr    = 0x02FF6684u;
constexpr std::uintptr_t kClientConnStateAddr  = 0x02910164u;
constexpr int kDefaultWorldEntNum              = 1022;
constexpr int kEntityNumNone                   = 1023;
constexpr int kDefaultTraceContentMask         = 0x02810011; // CONTENTS_SOLID | CLIP | PLAYERCLIP | CORPSE | BODY

static_assert(sizeof(col_context_t) == 0x28u, "col_context_t must be 40 bytes");
static_assert(sizeof(trace_t) == 0x38u, "trace_t must be 56 bytes");

se::PatchGuard g_worldPatchGuard;
G_LaunchRocket_t G_LaunchRocket_o = nullptr;
G_ExplodeMissile_t G_ExplodeMissile_o = nullptr;
bool g_worldHooksInstalled = false;

// =========================================================================
// Projectile Listener Tables & Recursion Guards
// =========================================================================

struct ProjectileListener {
    std::uint32_t id = 0u;
    unsigned int funcHandle = 0u;
};

std::mutex g_projListenerMutex;
std::uint32_t g_nextProjListenerId = 1u;
std::vector<ProjectileListener> g_projSpawnListeners;
std::vector<ProjectileListener> g_projExplodeListeners;
std::atomic<std::uint32_t> g_projSpawnListenerCount{0u};
std::atomic<std::uint32_t> g_projExplodeListenerCount{0u};

constexpr int kMaxProjRecursionDepth = 4;
int g_projSpawnDepth = 0;
int g_projExplodeDepth = 0;

// Local tag atom cache for attached omni lights & SE_GetTagOrigin
std::mutex g_worldTagAtomMutex;
std::unordered_map<std::string, std::uint16_t> g_worldTagAtomCache;

// =========================================================================
// Common Utility Helpers
// =========================================================================

std::uint64_t NowSteadyMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

int SafeFloatToInt(float v, int fallback = 0, int minVal = INT_MIN, int maxVal = INT_MAX) {
    if (!std::isfinite(v)) return fallback;
    const double d = static_cast<double>(v);
    if (d <= static_cast<double>(minVal)) return minVal;
    if (d >= static_cast<double>(maxVal)) return maxVal;
    return static_cast<int>(d);
}

bool IsStringType(int t) {
    return t == se::vm::kVarString || t == se::vm::kVarIString;
}

bool TryGetStringParam(unsigned int idx, scriptInstance_t inst, const char*& outStr) {
    outStr = nullptr;
    if (se::vm::GetNumParam(inst) <= idx) return false;
    if (!IsStringType(se::vm::GetType(idx, inst))) return false;
    outStr = se::vm::GetString(idx, inst);
    return outStr != nullptr;
}

bool TryGetFiniteFloatParam(unsigned int idx, scriptInstance_t inst, float& outVal) {
    if (se::vm::GetNumParam(inst) <= idx) return false;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarFloat) {
        const float f = se::vm::GetFloat(idx, inst);
        if (!std::isfinite(f)) return false;
        outVal = f;
        return true;
    }
    if (t == se::vm::kVarInteger) {
        outVal = static_cast<float>(se::vm::GetInt(idx, inst));
        return true;
    }
    return false;
}

bool IsEntityInUse(int entnum) {
    if (entnum < 0 || entnum >= MAX_GENTITIES) return false;
    return reinterpret_cast<const std::uint8_t*>(&g_entities[entnum])[0xDDu] != 0u;
}

bool TryGetEntityRefParam(unsigned int idx, scriptInstance_t inst, scr_entref_t& outRef) {
    if (se::vm::GetNumParam(inst) <= idx) return false;
    if (se::vm::GetType(idx, inst) != se::vm::kVarPointer) return false;
    const unsigned int objId = se::vm::GetObject(idx, inst);
    if (objId == 0u || se::vm::GetObjectType(inst, objId) != se::vm::kObjTypeEntity) {
        return false;
    }
    outRef = se::vm::GetEntityRef(idx, inst);
    return true;
}

float GetParamNumber(unsigned int idx, scriptInstance_t inst, float fallback = 0.0f) {
    float v = fallback;
    return TryGetFiniteFloatParam(idx, inst, v) ? v : fallback;
}

int GetParamInt(unsigned int idx, scriptInstance_t inst, int fallback = 0) {
    if (se::vm::GetNumParam(inst) <= idx) return fallback;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return SafeFloatToInt(se::vm::GetFloat(idx, inst), fallback);
    return fallback;
}

gentity_s* ResolveEntityRef(scr_entref_t entref) {
    if (entref.classnum != 0u || entref.entnum >= MAX_GENTITIES) return nullptr;
    if (!IsEntityInUse(static_cast<int>(entref.entnum))) return nullptr;
    return &g_entities[entref.entnum];
}

std::uint8_t* GetActorPtr(gentity_s* ent) {
    if (!ent) return nullptr;
    return *reinterpret_cast<std::uint8_t**>(reinterpret_cast<std::uint8_t*>(ent) + 0x140u);
}

gentity_s* ResolveParentFromMissile(gentity_s* missile) {
    if (!missile) return nullptr;
    const auto* mb = reinterpret_cast<const std::uint8_t*>(missile);
    const std::uint16_t raw = *reinterpret_cast<const std::uint16_t*>(mb + 0x17Cu);
    if (raw == 0u || raw > MAX_GENTITIES) return nullptr;
    return &g_entities[raw - 1u];
}

const char* WeaponNameFromIndex(int weaponIndex) {
    if (weaponIndex <= 0) return "";
    const WeaponVariantDef* wvd = BG_GetWeaponVariantDef(static_cast<unsigned int>(weaponIndex));
    if (wvd && wvd->szInternalName) return wvd->szInternalName;
    return "";
}

bool IsFiniteVec3(const float v[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

bool IsSafeWorldVec3(const float v[3]) {
    constexpr float kMaxCoord = 1e6f;
    return IsFiniteVec3(v) &&
           std::fabs(v[0]) <= kMaxCoord &&
           std::fabs(v[1]) <= kMaxCoord &&
           std::fabs(v[2]) <= kMaxCoord;
}

bool NormalizeVec3(const float in[3], float out[3]) {
    const float lenSq = in[0] * in[0] + in[1] * in[1] + in[2] * in[2];
    if (!std::isfinite(lenSq) || lenSq <= 1e-8f) {
        out[0] = 0.0f;
        out[1] = 0.0f;
        out[2] = 1.0f;
        return false;
    }
    const float inv = 1.0f / std::sqrt(lenSq);
    out[0] = in[0] * inv;
    out[1] = in[1] * inv;
    out[2] = in[2] * inv;
    return true;
}

// =========================================================================
// Safe SEH Helpers (Pure POD only - no C++ destructors in __try frames)
// =========================================================================

struct DObjAnimMatRaw {
    float quat[4];
    float trans[3];
    float transWeight;
};

static int FindAnimIndexInAnimsSeh(const void* animsPtr, const char* animName, unsigned int* outIdx) {
    if (!animsPtr || !animName || !animName[0] || !outIdx) return 0;
    __try {
        const auto* anims = reinterpret_cast<const std::uint8_t*>(animsPtr);
        const std::uint32_t animSize = *reinterpret_cast<const std::uint32_t*>(anims + 0x04u);
        if (animSize == 0u || animSize > 16384u) return 0;
        const auto* debugNames = *reinterpret_cast<const char* const* const*>(anims + 0x10u);

        for (std::uint32_t i = 0u; i < animSize; ++i) {
            const auto* entry = anims + 0x18u + static_cast<std::size_t>(i) * 16u;
            const std::uint16_t numAnims = *reinterpret_cast<const std::uint16_t*>(entry + 2u);
            if (numAnims == 0u) {
                const auto* parts = *reinterpret_cast<const char* const* const*>(entry + 12u);
                if (parts && *parts && (*parts)[0] != '\0' && _stricmp(*parts, animName) == 0) {
                    *outIdx = i;
                    return 1;
                }
            }
            if (debugNames && debugNames[i] && debugNames[i][0] != '\0' &&
                _stricmp(debugNames[i], animName) == 0) {
                *outIdx = i;
                return 1;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

static int FindActiveLeafAnimIndexSeh(const void* treePtr, unsigned int* outAnimIdx, float* outWeight) {
    if (!treePtr || !outAnimIdx || !outWeight) return 0;
    __try {
        const auto* tree = reinterpret_cast<const std::uint8_t*>(treePtr);
        const auto* anims = *reinterpret_cast<const std::uint8_t* const*>(tree + 0x00u);
        const std::uint16_t rootChild = *reinterpret_cast<const std::uint16_t*>(tree + 0x04u);
        if (!anims || rootChild == 0u) return 0;
        const std::uint32_t animSize = *reinterpret_cast<const std::uint32_t*>(anims + 0x04u);
        if (animSize == 0u || animSize > 16384u) return 0;

        // Iterative DFS stack (pure POD) over g_xanimInfo pool (0x02770FD8, stride 0x40)
        std::uint16_t stack[128]{};
        int top = 0;
        stack[top++] = rootChild;

        bool found = false;
        unsigned int bestIdx = 0u;
        float bestWeight = -1.0f;
        int visited = 0;

        while (top > 0 && visited++ < 256) {
            const std::uint16_t idx = stack[--top];
            if (idx == 0u || idx >= 4096u) continue;
            const auto* info = reinterpret_cast<const std::uint8_t*>(kXAnimInfoPoolAddr) +
                               static_cast<std::size_t>(idx) * 0x40u;
            const std::uint16_t nextSib = *reinterpret_cast<const std::uint16_t*>(info + 0x0Au);
            const std::uint16_t children = *reinterpret_cast<const std::uint16_t*>(info + 0x0Cu);
            const std::uint16_t animIndex = *reinterpret_cast<const std::uint16_t*>(info + 0x10u);
            const float curWeight = *reinterpret_cast<const float*>(info + 0x2Cu);

            if (nextSib != 0u && top < 127) {
                stack[top++] = nextSib;
            }
            if (children != 0u) {
                if (top < 127) stack[top++] = children;
            } else if (animIndex < animSize && curWeight > bestWeight) {
                bestIdx = animIndex;
                bestWeight = curWeight;
                found = true;
            }
        }
        if (found) {
            *outAnimIdx = bestIdx;
            *outWeight = (bestWeight > 0.0f) ? bestWeight : 1.0f;
            return 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

static int CallXAnimGetLengthSeh(void* anims, int animIndex, float* outLen) {
    if (!anims || animIndex < 0 || !outLen) return 0;
    __try {
        const double len = kXAnimGetLength(anims, animIndex);
        if (std::isfinite(len) && len >= 0.0) {
            *outLen = static_cast<float>(len);
            return 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

static int CallSVSetFogForClientSeh(int clientNum, const char* fogStr) {
    if (!fogStr) return 0;
    __try {
        kSV_SetFogForClient(clientNum, fogStr);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int TryReadClientBoneOriginSeh(int entNum, std::uint16_t tagAtom, float outOrigin[3]) {
    __try {
        const auto* cgEnts = *reinterpret_cast<const std::uint8_t* const*>(kCgEntitiesPtrAddr);
        if (!cgEnts) return 0;
        const std::uint8_t* cent = cgEnts + static_cast<std::size_t>(entNum) * 0x31Cu;
        if ((cent[0x310u] & 2u) == 0u) return 0;
        const auto* entOrg = reinterpret_cast<const float*>(cent + 0x24u);
        if (!IsFiniteVec3(entOrg)) return 0;

        DObj* dobj = kCom_GetClientDObj(entNum, 0);
        if (!dobj || dobj->locked != 0) return 0;
        const int numBones = static_cast<int>(static_cast<unsigned char>(dobj->numBones));
        if (numBones <= 0 || numBones > 160) return 0;

        unsigned char boneIdx = 0xFEu;
        if (kDObjGetBoneIndex(dobj, tagAtom, &boneIdx, -1) == 0) return 0;
        if (static_cast<int>(boneIdx) >= numBones) return 0;

        const auto* mats = reinterpret_cast<const DObjAnimMatRaw*>(dobj->skel.mat);
        if (!mats) return 0;

        const float* t = mats[boneIdx].trans;
        if (!IsFiniteVec3(t)) return 0;

        const float deltaX = t[0] - entOrg[0];
        const float deltaY = t[1] - entOrg[1];
        const float deltaZ = t[2] - entOrg[2];
        const float distSq = deltaX * deltaX + deltaY * deltaY + deltaZ * deltaZ;
        if (distSq <= 180.0f * 180.0f && (t[0] != 0.0f || t[1] != 0.0f || t[2] != 0.0f)) {
            outOrigin[0] = t[0];
            outOrigin[1] = t[1];
            outOrigin[2] = t[2];
            return 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

static int TryReadServerBoneOriginSeh(int entNum, std::uint16_t tagAtom, float outOrigin[3], int* outBoneExists) {
    if (outBoneExists) *outBoneExists = 0;
    __try {
        const auto* gent = reinterpret_cast<const std::uint8_t*>(&g_entities[entNum]);
        if (gent[0xDDu] == 0u) return 0;
        const auto* entOrg = reinterpret_cast<const float*>(gent + 0x11Cu);
        if (!IsFiniteVec3(entOrg)) return 0;

        DObj* dobj = kCom_GetServerDObj(entNum);
        if (!dobj || dobj->locked != 0) return 0;
        const int numBones = static_cast<int>(static_cast<unsigned char>(dobj->numBones));
        if (numBones <= 0 || numBones > 160) return 0;

        unsigned char boneIdx = 0xFEu;
        if (kDObjGetBoneIndex(dobj, tagAtom, &boneIdx, -1) == 0) return 0;
        if (static_cast<int>(boneIdx) >= numBones) return 0;
        if (outBoneExists) *outBoneExists = 1;

        const auto* mats = reinterpret_cast<const DObjAnimMatRaw*>(dobj->skel.mat);
        if (!mats) return 0;

        const float* t = mats[boneIdx].trans;
        if (!IsFiniteVec3(t)) return 0;

        const float deltaX = t[0] - entOrg[0];
        const float deltaY = t[1] - entOrg[1];
        const float deltaZ = t[2] - entOrg[2];
        const float distSq = deltaX * deltaX + deltaY * deltaY + deltaZ * deltaZ;
        if (distSq <= 180.0f * 180.0f && (t[0] != 0.0f || t[1] != 0.0f || t[2] != 0.0f)) {
            outOrigin[0] = t[0];
            outOrigin[1] = t[1];
            outOrigin[2] = t[2];
            return 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

static int TryReadEntityOriginSeh(int entNum, float outOrigin[3]) {
    if (entNum < 0 || entNum >= MAX_GENTITIES || !outOrigin) return 0;
    __try {
        const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(kClientConnStateAddr);
        if (connState == 10) {
            const auto* cgEnts = *reinterpret_cast<const std::uint8_t* const*>(kCgEntitiesPtrAddr);
            if (cgEnts) {
                const std::uint8_t* cent = cgEnts + static_cast<std::size_t>(entNum) * 0x31Cu;
                if ((cent[0x310u] & 2u) != 0u) {
                    const auto* org = reinterpret_cast<const float*>(cent + 0x24u);
                    if (IsFiniteVec3(org)) {
                        outOrigin[0] = org[0];
                        outOrigin[1] = org[1];
                        outOrigin[2] = org[2];
                        return 1;
                    }
                }
            }
        }
        const auto* gent = reinterpret_cast<const std::uint8_t*>(&g_entities[entNum]);
        if (gent[0xDDu] != 0u) {
            const auto* org = reinterpret_cast<const float*>(gent + 0x11Cu);
            if (IsFiniteVec3(org)) {
                outOrigin[0] = org[0];
                outOrigin[1] = org[1];
                outOrigin[2] = org[2];
                return 1;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

std::uint16_t ResolveTagAtomCached(const char* tagName) {
    if (!tagName || !tagName[0]) return 0u;
    {
        std::lock_guard<std::mutex> lock(g_worldTagAtomMutex);
        const auto it = g_worldTagAtomCache.find(tagName);
        if (it != g_worldTagAtomCache.end()) {
            return it->second;
        }
    }
    const unsigned int found = kSL_FindLowercaseString(tagName, 0);
    if (found != 0u && found <= 0xFFFFu) {
        const auto atom = static_cast<std::uint16_t>(found);
        std::lock_guard<std::mutex> lock(g_worldTagAtomMutex);
        if (g_worldTagAtomCache.size() < 512u) {
            g_worldTagAtomCache.emplace(tagName, atom);
        }
        return atom;
    }
    return 0u;
}

// Resolves world position of an entity tag; returns:
// 1 = live bone world pos, 2 = entity origin fallback, 0 = failed/invalid.
int ResolveEntityTagWorldOrigin(int entNum, const char* tagName, bool allowEntityFallback, float outOrigin[3]) {
    if (entNum < 0 || entNum >= MAX_GENTITIES || !outOrigin) return 0;

    const bool wantBaseOrigin = (!tagName || tagName[0] == '\0' || _stricmp(tagName, "tag_origin") == 0);
    if (!wantBaseOrigin) {
        const std::uint16_t tagAtom = ResolveTagAtomCached(tagName);
        if (tagAtom != 0u) {
            const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(kClientConnStateAddr);
            if (connState == 10 && TryReadClientBoneOriginSeh(entNum, tagAtom, outOrigin) == 1) {
                return 1;
            }
            int boneExistsOnServer = 0;
            if (TryReadServerBoneOriginSeh(entNum, tagAtom, outOrigin, &boneExistsOnServer) == 1) {
                return 1;
            }
            if (boneExistsOnServer && TryReadEntityOriginSeh(entNum, outOrigin) == 1) {
                return 2;
            }
        }
        if (!allowEntityFallback) {
            return 0;
        }
    }

    return (TryReadEntityOriginSeh(entNum, outOrigin) == 1) ? 2 : 0;
}

// =========================================================================
// Atmosphere & Timescale DVAR Helpers
// =========================================================================

std::string FormatDvarValue(const dvar_s* d) {
    if (!d) return {};
    char buf[128]{};
    switch (d->type) {
    case DVAR_TYPE_BOOL:
        return d->current.enabled ? "1" : "0";
    case DVAR_TYPE_INT:
        std::snprintf(buf, sizeof(buf), "%d", d->current.integer);
        return buf;
    case DVAR_TYPE_FLOAT:
        std::snprintf(buf, sizeof(buf), "%g", d->current.value);
        return buf;
    case DVAR_TYPE_FLOAT_3:
    case DVAR_TYPE_LINEAR_COLOR_RGB:
    case DVAR_TYPE_COLOR_XYZ:
        std::snprintf(buf, sizeof(buf), "%g %g %g",
                      d->current.vector[0], d->current.vector[1], d->current.vector[2]);
        return buf;
    case DVAR_TYPE_FLOAT_4:
        std::snprintf(buf, sizeof(buf), "%g %g %g %g",
                      d->current.vector[0], d->current.vector[1],
                      d->current.vector[2], d->current.vector[3]);
        return buf;
    case DVAR_TYPE_COLOR: {
        const auto r = static_cast<unsigned char>(d->current.color[0]) / 255.0f;
        const auto g = static_cast<unsigned char>(d->current.color[1]) / 255.0f;
        const auto b = static_cast<unsigned char>(d->current.color[2]) / 255.0f;
        const auto a = static_cast<unsigned char>(d->current.color[3]) / 255.0f;
        std::snprintf(buf, sizeof(buf), "%g %g %g %g", r, g, b, a);
        return buf;
    }
    case DVAR_TYPE_STRING:
        return d->current.string ? d->current.string : "";
    default:
        return {};
    }
}

void EnsureSunBaselineCaptured() {
    if (se::world::GetSunOverride().hasBaseline) return;
    const std::string c = FormatDvarValue(Dvar_FindVar("r_lightTweakSunColor"));
    const std::string l = FormatDvarValue(Dvar_FindVar("r_lightTweakSunLight"));
    const std::string d = FormatDvarValue(Dvar_FindVar("r_lightTweakSunDirection"));
    se::world::CaptureSunBaselineIfNeeded(c, l, d);
}

void ApplyTimescaleDvar(float scale) {
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%.4f", scale);
    Dvar_SetFromStringByNameFromSource("timescale", buf, DVAR_SOURCE_INTERNAL, 0u);
}

void ApplyResetFogInternal() {
    if (com_sv_running != nullptr && com_sv_running->current.enabled) {
        CallSVSetFogForClientSeh(-1, "");
    }
    se::world::ClearFogOverride();
}

void ApplyResetSunInternal() {
    const auto st = se::world::GetSunOverride();
    if (st.hasBaseline) {
        if (!st.origSunColor.empty()) {
            Dvar_SetFromStringByNameFromSource("r_lightTweakSunColor", st.origSunColor.c_str(), DVAR_SOURCE_INTERNAL, 0u);
        }
        if (!st.origSunLight.empty()) {
            Dvar_SetFromStringByNameFromSource("r_lightTweakSunLight", st.origSunLight.c_str(), DVAR_SOURCE_INTERNAL, 0u);
        }
        if (!st.origSunDirection.empty()) {
            Dvar_SetFromStringByNameFromSource("r_lightTweakSunDirection", st.origSunDirection.c_str(), DVAR_SOURCE_INTERNAL, 0u);
        }
    }
    se::world::ClearSunOverride();
}

// =========================================================================
// Projectile Event Dispatchers & Retail Detours
// =========================================================================

void DispatchProjectileSpawn(gentity_s* projEnt, gentity_s* ownerEnt, int weaponIndex,
                             const float origin[3], const float normal[3]) {
    if (!projEnt || g_projSpawnListenerCount.load(std::memory_order_acquire) == 0u ||
        !se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        return;
    }
    if (g_projSpawnDepth >= kMaxProjRecursionDepth) return;
    ++g_projSpawnDepth;

    std::vector<ProjectileListener> snapshot;
    {
        std::lock_guard<std::mutex> lock(g_projListenerMutex);
        snapshot = g_projSpawnListeners;
    }

    const char* weapName = WeaponNameFromIndex(weaponIndex);
    float normVec[3]{0.0f, 0.0f, 1.0f};
    if (normal) NormalizeVec3(normal, normVec);
    float orgVec[3]{0.0f, 0.0f, 0.0f};
    if (origin && IsFiniteVec3(origin)) {
        orgVec[0] = origin[0];
        orgVec[1] = origin[1];
        orgVec[2] = origin[2];
    }

    for (const auto& l : snapshot) {
        std::vector<se::vm::SavedValue> args;
        args.reserve(5);
        args.push_back(se::vm::MakeEntityValue(projEnt, SCRIPTINSTANCE_SERVER));
        args.push_back(se::vm::MakeEntityValue(ownerEnt, SCRIPTINSTANCE_SERVER));
        args.push_back(se::vm::MakeStringValue(weapName));
        args.push_back(se::vm::MakeVectorValue(orgVec));
        args.push_back(se::vm::MakeVectorValue(normVec));

        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.funcHandle, args, ret);
        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
        se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
    }

    --g_projSpawnDepth;
}

void DispatchProjectileExplode(gentity_s* projEnt) {
    if (!projEnt || g_projExplodeListenerCount.load(std::memory_order_acquire) == 0u ||
        !se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        return;
    }
    if (g_projExplodeDepth >= kMaxProjRecursionDepth) return;
    ++g_projExplodeDepth;

    std::vector<ProjectileListener> snapshot;
    {
        std::lock_guard<std::mutex> lock(g_projListenerMutex);
        snapshot = g_projExplodeListeners;
    }

    const auto* eb = reinterpret_cast<const std::uint8_t*>(projEnt);
    gentity_s* ownerEnt = ResolveParentFromMissile(projEnt);
    const int weaponIndex = static_cast<int>(eb[0xD4u]);
    const char* weapName = WeaponNameFromIndex(weaponIndex);
    const auto* rawOrg = reinterpret_cast<const float*>(eb + 0x11Cu);
    const auto* rawVel = reinterpret_cast<const float*>(eb + 0x24u);

    float orgVec[3]{0.0f, 0.0f, 0.0f};
    if (IsFiniteVec3(rawOrg)) {
        orgVec[0] = rawOrg[0];
        orgVec[1] = rawOrg[1];
        orgVec[2] = rawOrg[2];
    }

    float negVel[3]{-rawVel[0], -rawVel[1], -rawVel[2]};
    float normVec[3]{0.0f, 0.0f, 1.0f};
    NormalizeVec3(negVel, normVec);

    for (const auto& l : snapshot) {
        std::vector<se::vm::SavedValue> args;
        args.reserve(5);
        args.push_back(se::vm::MakeEntityValue(projEnt, SCRIPTINSTANCE_SERVER));
        args.push_back(se::vm::MakeEntityValue(ownerEnt, SCRIPTINSTANCE_SERVER));
        args.push_back(se::vm::MakeStringValue(weapName));
        args.push_back(se::vm::MakeVectorValue(orgVec));
        args.push_back(se::vm::MakeVectorValue(normVec));

        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.funcHandle, args, ret);
        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
        se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
    }

    --g_projExplodeDepth;
}

gentity_s* __cdecl hk_G_LaunchRocket(gentity_s* parent, int weaponIndex, const float* start,
                                     float* dir, const float* gunVel, gentity_s* target,
                                     const float* targetOffset) {
    gentity_s* missile = G_LaunchRocket_o(parent, weaponIndex, start, dir, gunVel, target, targetOffset);
    if (missile && g_projSpawnListenerCount.load(std::memory_order_acquire) != 0u) {
        gentity_s* resolvedOwner = parent ? parent : ResolveParentFromMissile(missile);
        const auto* mb = reinterpret_cast<const std::uint8_t*>(missile);
        const float* org = start ? start : reinterpret_cast<const float*>(mb + 0x11Cu);
        DispatchProjectileSpawn(missile, resolvedOwner, weaponIndex, org, dir);
    }
    return missile;
}

void __cdecl hk_G_ExplodeMissile(gentity_s* ent) {
    if (ent && g_projExplodeListenerCount.load(std::memory_order_acquire) != 0u) {
        DispatchProjectileExplode(ent);
    }
    G_ExplodeMissile_o(ent);
}

// =========================================================================
// 1. GSC Builtins: AI & XAnim Blending
// =========================================================================

void __cdecl EntCmd_SE_PlayAnim(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const unsigned int argc = se::vm::GetNumParam(SCRIPTINSTANCE_SERVER);
    const char* animName = nullptr;
    float weight = 1.0f;
    float blendTime = 0.2f;
    if (!ent || argc < 3u ||
        !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, animName) || !animName[0] ||
        !TryGetFiniteFloatParam(1, SCRIPTINSTANCE_SERVER, weight) ||
        !TryGetFiniteFloatParam(2, SCRIPTINSTANCE_SERVER, blendTime)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }

    float rate = 1.0f;
    if (argc >= 4u && se::vm::IsDefined(3, SCRIPTINSTANCE_SERVER)) {
        if (!TryGetFiniteFloatParam(3, SCRIPTINSTANCE_SERVER, rate)) {
            se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
            return;
        }
    }

    DObj* dobj = kCom_GetServerDObj(ent->s.number);
    void* tree = kG_GetEntAnimTreeSafe(ent);
    void* anims = tree ? kXAnimGetAnimsFromTree(tree) : nullptr;
    if (!dobj || !tree || !anims) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }

    unsigned int animIdx = 0u;
    if (FindAnimIndexInAnimsSeh(anims, animName, &animIdx) == 0) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }

    weight = (std::max)(0.0f, (std::min)(1.0f, weight));
    blendTime = (std::max)(0.0f, blendTime);
    rate = (std::max)(0.0f, (std::min)(10.0f, rate));

    kXAnimSetGoalWeight(dobj, animIdx, weight, blendTime, rate, 0u, 0u, 1, -1);
    se::world::SetEntityAnimState(ent->s.number, animName, animIdx, weight, rate);
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl EntCmd_SE_SetAnimRate(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    float rate = 1.0f;
    if (!ent || !TryGetFiniteFloatParam(0, SCRIPTINSTANCE_SERVER, rate) || rate < 0.0f) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    rate = (std::min)(10.0f, rate);

    DObj* dobj = kCom_GetServerDObj(ent->s.number);
    void* tree = kG_GetEntAnimTreeSafe(ent);
    void* anims = tree ? kXAnimGetAnimsFromTree(tree) : nullptr;
    if (!dobj || !tree || !anims) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }

    unsigned int targetIdx = 0u;
    float targetWeight = 1.0f;
    bool resolved = false;

    se::world::EntityAnimOverride st{};
    if (se::world::TryGetEntityAnimState(ent->s.number, st) && !st.animName.empty()) {
        if (FindAnimIndexInAnimsSeh(anims, st.animName.c_str(), &targetIdx) != 0) {
            targetWeight = (st.weight > 0.0f) ? st.weight : 1.0f;
            resolved = true;
        }
    }
    if (!resolved) {
        if (FindActiveLeafAnimIndexSeh(tree, &targetIdx, &targetWeight) != 0) {
            resolved = true;
        }
    }
    if (!resolved) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }

    kXAnimSetGoalWeight(dobj, targetIdx, targetWeight, 0.0f, rate, 0u, 0u, 0, -1);
    se::world::SetEntityAnimRate(ent->s.number, rate);
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl EntCmd_SE_SetAnimTime(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    float frac = 0.0f;
    if (!ent || !TryGetFiniteFloatParam(0, SCRIPTINSTANCE_SERVER, frac)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    frac = (std::max)(0.0f, (std::min)(1.0f, frac));

    void* tree = kG_GetEntAnimTreeSafe(ent);
    void* anims = tree ? kXAnimGetAnimsFromTree(tree) : nullptr;
    if (!tree || !anims) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }

    unsigned int targetIdx = 0u;
    float ignoredWeight = 1.0f;
    bool resolved = false;

    se::world::EntityAnimOverride st{};
    if (se::world::TryGetEntityAnimState(ent->s.number, st) && !st.animName.empty()) {
        if (FindAnimIndexInAnimsSeh(anims, st.animName.c_str(), &targetIdx) != 0) {
            resolved = true;
        }
    }
    if (!resolved) {
        if (FindActiveLeafAnimIndexSeh(tree, &targetIdx, &ignoredWeight) != 0) {
            resolved = true;
        }
    }
    if (!resolved) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }

    kXAnimSetTime(tree, targetIdx, frac, -1);
    se::world::SetEntityAnimTime(ent->s.number, frac);
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

bool TryResolveAnimLengthOnEntity(gentity_s* ent, const char* animName, float& outLen) {
    if (!ent || !animName || !animName[0]) return false;
    void* tree = kG_GetEntAnimTreeSafe(ent);
    if (!tree) return false;
    void* anims = kXAnimGetAnimsFromTree(tree);
    if (!anims) return false;
    unsigned int idx = 0u;
    if (FindAnimIndexInAnimsSeh(anims, animName, &idx) == 0) return false;
    return CallXAnimGetLengthSeh(anims, static_cast<int>(idx), &outLen) != 0;
}

float ResolveAnimLengthGlobal(const char* animName, gentity_s* preferredEnt) {
    if (!animName || !animName[0]) return 0.0f;
    float len = 0.0f;
    if (preferredEnt && TryResolveAnimLengthOnEntity(preferredEnt, animName, len)) {
        return len;
    }
    for (int i = 0; i < MAX_GENTITIES; ++i) {
        const auto* eb = reinterpret_cast<const std::uint8_t*>(&g_entities[i]);
        if (eb[0xDDu] == 0u) continue;
        if (&g_entities[i] == preferredEnt) continue;
        if (TryResolveAnimLengthOnEntity(&g_entities[i], animName, len)) {
            return len;
        }
    }
    return 0.0f;
}

void __cdecl GScr_SE_GetAnimLength() {
    const char* animName = nullptr;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, animName)) {
        se::vm::AddFloat(0.0f, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddFloat(ResolveAnimLengthGlobal(animName, nullptr), SCRIPTINSTANCE_SERVER);
}

void __cdecl EntCmd_SE_GetAnimLength(scr_entref_t entref) {
    const char* animName = nullptr;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, animName)) {
        se::vm::AddFloat(0.0f, SCRIPTINSTANCE_SERVER);
        return;
    }
    gentity_s* ent = ResolveEntityRef(entref);
    se::vm::AddFloat(ResolveAnimLengthGlobal(animName, ent), SCRIPTINSTANCE_SERVER);
}

void __cdecl EntCmd_SE_ClearAnim(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2u) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }

    const char* animName = "";
    if (se::vm::IsDefined(0, SCRIPTINSTANCE_SERVER)) {
        if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, animName)) {
            se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
            return;
        }
    }
    float blendTime = 0.2f;
    if (!TryGetFiniteFloatParam(1, SCRIPTINSTANCE_SERVER, blendTime)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    if (blendTime < 0.0f) blendTime = 0.0f;

    void* tree = kG_GetEntAnimTreeSafe(ent);
    void* anims = tree ? kXAnimGetAnimsFromTree(tree) : nullptr;
    if (!tree || !anims) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }

    unsigned int animIdx = 0u;
    const bool clearRoot = (!animName || !animName[0] ||
                            _stricmp(animName, "root") == 0 ||
                            _stricmp(animName, "all") == 0);
    if (!clearRoot) {
        if (FindAnimIndexInAnimsSeh(anims, animName, &animIdx) == 0) {
            se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
            return;
        }
    }

    kXAnimClearTreeGoalWeights(tree, animIdx, blendTime, -1);
    se::world::ClearEntityAnimState(ent->s.number);
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl ActorCmd_SE_SetAISightRange(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    std::uint8_t* actor = GetActorPtr(ent);
    float dist = -1.0f;
    if (!actor || !TryGetFiniteFloatParam(0, SCRIPTINSTANCE_SERVER, dist) || dist < 0.0f || dist > 1e6f) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    *reinterpret_cast<float*>(actor + 0x1AF0u) = dist * dist;
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl ActorCmd_SE_GetAISightRange(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    std::uint8_t* actor = GetActorPtr(ent);
    if (!actor) {
        se::vm::AddFloat(0.0f, SCRIPTINSTANCE_SERVER);
        return;
    }
    const float distSq = *reinterpret_cast<const float*>(actor + 0x1AF0u);
    const float dist = (std::isfinite(distSq) && distSq > 0.0f) ? std::sqrt(distSq) : 0.0f;
    se::vm::AddFloat(dist, SCRIPTINSTANCE_SERVER);
}

void __cdecl ActorCmd_SE_SetAIGoalRadius(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    std::uint8_t* actor = GetActorPtr(ent);
    float radius = -1.0f;
    if (!actor || !TryGetFiniteFloatParam(0, SCRIPTINSTANCE_SERVER, radius) || radius < 0.0f || radius > 1e6f) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    *reinterpret_cast<float*>(actor + 0x1A40u) = radius;
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// 2. GSC Builtins: Custom Projectiles & Lifecycle Callbacks
// =========================================================================

void __cdecl GScr_SE_SpawnProjectile() {
    const unsigned int argc = se::vm::GetNumParam(SCRIPTINSTANCE_SERVER);
    const char* weaponName = nullptr;
    if (argc < 3u ||
        !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weaponName) || !weaponName[0] ||
        se::vm::GetType(1, SCRIPTINSTANCE_SERVER) != se::vm::kVarVector ||
        se::vm::GetType(2, SCRIPTINSTANCE_SERVER) != se::vm::kVarVector) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }

    int weaponIdx = kG_GetWeaponIndexForName(weaponName);
    if (weaponIdx <= 0) {
        weaponIdx = BG_FindWeaponIndexForName(weaponName);
    }
    if (weaponIdx <= 0) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }

    float origin[3]{};
    float velocity[3]{};
    se::vm::GetVector(1, origin, SCRIPTINSTANCE_SERVER);
    se::vm::GetVector(2, velocity, SCRIPTINSTANCE_SERVER);
    if (!IsSafeWorldVec3(origin) || !IsSafeWorldVec3(velocity)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }

    gentity_s* ownerEnt = &g_entities[kDefaultWorldEntNum];
    gentity_s* targetEnt = nullptr;

    // Support both (weapon, origin, velocityVec[, owner[, target]]) and
    // (weapon, origin, dirVec, speedNum[, owner[, target]]).
    unsigned int ownerIdx = 3u;
    unsigned int targetIdx = 4u;
    if (argc >= 4u) {
        const int t3 = se::vm::GetType(3, SCRIPTINSTANCE_SERVER);
        if (t3 == se::vm::kVarFloat || t3 == se::vm::kVarInteger) {
            float speed = 0.0f;
            if (!TryGetFiniteFloatParam(3, SCRIPTINSTANCE_SERVER, speed) || speed < 0.0f) {
                se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
                return;
            }
            const float vSq = velocity[0] * velocity[0] + velocity[1] * velocity[1] + velocity[2] * velocity[2];
            if (vSq > 1e-6f && speed > 0.0f) {
                const float scale = speed / std::sqrt(vSq);
                velocity[0] *= scale;
                velocity[1] *= scale;
                velocity[2] *= scale;
            }
            ownerIdx = 4u;
            targetIdx = 5u;
        }
    }

    if (argc > ownerIdx && se::vm::IsDefined(ownerIdx, SCRIPTINSTANCE_SERVER)) {
        scr_entref_t ref{};
        if (!TryGetEntityRefParam(ownerIdx, SCRIPTINSTANCE_SERVER, ref) ||
            ref.classnum != 0u || ref.entnum >= MAX_GENTITIES ||
            !IsEntityInUse(static_cast<int>(ref.entnum))) {
            se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
            return;
        }
        ownerEnt = &g_entities[ref.entnum];
    }

    if (argc > targetIdx && se::vm::IsDefined(targetIdx, SCRIPTINSTANCE_SERVER)) {
        scr_entref_t ref{};
        if (!TryGetEntityRefParam(targetIdx, SCRIPTINSTANCE_SERVER, ref) ||
            ref.classnum != 0u || ref.entnum >= MAX_GENTITIES ||
            !IsEntityInUse(static_cast<int>(ref.entnum))) {
            se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
            return;
        }
        targetEnt = &g_entities[ref.entnum];
    }

    float dir[3]{1.0f, 0.0f, 0.0f};
    const float speedSq = velocity[0] * velocity[0] + velocity[1] * velocity[1] + velocity[2] * velocity[2];
    const bool hasCustomVel = (std::isfinite(speedSq) && speedSq > 1e-4f);
    if (hasCustomVel) {
        const float inv = 1.0f / std::sqrt(speedSq);
        dir[0] = velocity[0] * inv;
        dir[1] = velocity[1] * inv;
        dir[2] = velocity[2] * inv;
    }

    const float gunVel[3]{0.0f, 0.0f, 0.0f};
    const float targetOffset[3]{0.0f, 0.0f, 0.0f};

    G_LaunchRocket_t launchFn = G_LaunchRocket_o ? G_LaunchRocket_o : kG_LaunchRocketRaw;
    gentity_s* missile = launchFn(ownerEnt, weaponIdx, origin, dir, gunVel, targetEnt, targetOffset);
    if (!missile) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }

    if (hasCustomVel) {
        auto* trDelta = reinterpret_cast<float*>(reinterpret_cast<std::uint8_t*>(missile) + 0x24u);
        trDelta[0] = velocity[0];
        trDelta[1] = velocity[1];
        trDelta[2] = velocity[2];
    }

    // Fire SE_OnProjectileSpawn listeners once with the finalized velocity & entity.
    DispatchProjectileSpawn(missile, ownerEnt, weaponIdx, origin, dir);
    se::vm::AddEntity(missile, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_OnProjectileSpawn() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1u ||
        se::vm::GetType(0, SCRIPTINSTANCE_SERVER) != se::vm::kVarFunction) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    const unsigned int funcHandle = se::vm::GetFunc(0, SCRIPTINSTANCE_SERVER);
    if (funcHandle == 0u) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    std::uint32_t id = 0u;
    {
        std::lock_guard<std::mutex> lock(g_projListenerMutex);
        id = g_nextProjListenerId++;
        g_projSpawnListeners.push_back(ProjectileListener{id, funcHandle});
        g_projSpawnListenerCount.store(static_cast<std::uint32_t>(g_projSpawnListeners.size()),
                                       std::memory_order_release);
    }
    se::vm::AddInt(static_cast<int>(id), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_OnProjectileExplode() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1u ||
        se::vm::GetType(0, SCRIPTINSTANCE_SERVER) != se::vm::kVarFunction) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    const unsigned int funcHandle = se::vm::GetFunc(0, SCRIPTINSTANCE_SERVER);
    if (funcHandle == 0u) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    std::uint32_t id = 0u;
    {
        std::lock_guard<std::mutex> lock(g_projListenerMutex);
        id = g_nextProjListenerId++;
        g_projExplodeListeners.push_back(ProjectileListener{id, funcHandle});
        g_projExplodeListenerCount.store(static_cast<std::uint32_t>(g_projExplodeListeners.size()),
                                         std::memory_order_release);
    }
    se::vm::AddInt(static_cast<int>(id), SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// 3. GSC Methods: Per-Hitloc Damage Multipliers
// =========================================================================

void __cdecl EntCmd_SE_SetHitlocDamageScale(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const char* hitloc = nullptr;
    float scale = -1.0f;
    if (!ent || !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, hitloc) ||
        !TryGetFiniteFloatParam(1, SCRIPTINSTANCE_SERVER, scale)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(se::world::SetHitlocScale(entref.entnum, hitloc, scale),
                    SCRIPTINSTANCE_SERVER);
}

void __cdecl EntCmd_SE_GetHitlocDamageScale(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const char* hitloc = nullptr;
    if (!ent || !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, hitloc)) {
        se::vm::AddFloat(1.0f, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddFloat(se::world::GetHitlocScale(entref.entnum, hitloc),
                     SCRIPTINSTANCE_SERVER);
}

void __cdecl EntCmd_SE_ClearHitlocDamageScales(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::world::ClearHitlocScales(entref.entnum);
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// 4. GSC Builtins: Swept Geometry Traces
// =========================================================================

void PushTraceResultToVm(const trace_t& tr, const float hitPos[3], float reportFraction) {
    const auto inst = SCRIPTINSTANCE_SERVER;
    se::vm::MakeArray(inst);

    auto addFloatKey = [inst](const char* key, float v) {
        se::vm::AddFloat(v, inst);
        const unsigned int sl = se::vm::SL_GetString(key, 0u, inst);
        se::vm::AddArrayStringIndexed(sl, inst);
        se::vm::SL_RemoveRefToString(inst, sl);
    };
    auto addVecKey = [inst](const char* key, const float v[3]) {
        se::vm::AddVector(v, inst);
        const unsigned int sl = se::vm::SL_GetString(key, 0u, inst);
        se::vm::AddArrayStringIndexed(sl, inst);
        se::vm::SL_RemoveRefToString(inst, sl);
    };

    addFloatKey("fraction", reportFraction);
    addVecKey("position", hitPos);
    addVecKey("normal", tr.normal.vec.v);

    if (tr.hitType == TRACE_HITTYPE_ENTITY && tr.hitId < kDefaultWorldEntNum &&
        IsEntityInUse(static_cast<int>(tr.hitId))) {
        se::vm::AddEntity(&g_entities[tr.hitId], inst);
        const unsigned int sl = se::vm::SL_GetString("entity", 0u, inst);
        se::vm::AddArrayStringIndexed(sl, inst);
        se::vm::SL_RemoveRefToString(inst, sl);
    }

    se::vm::AddArrayKeyInt("surfaceflags", tr.sflags, inst);
    se::vm::AddArrayKeyInt("startsolid", tr.startsolid ? 1 : 0, inst);
    se::vm::AddArrayKeyInt("allsolid", tr.allsolid ? 1 : 0, inst);
}

int ParseOptionalIgnoreEntParam(unsigned int paramIdx) {
    const auto inst = SCRIPTINSTANCE_SERVER;
    if (se::vm::GetNumParam(inst) <= paramIdx) return kEntityNumNone;
    const int t = se::vm::GetType(paramIdx, inst);
    if (t == se::vm::kVarPointer) {
        scr_entref_t ref{};
        if (TryGetEntityRefParam(paramIdx, inst, ref) &&
            ref.classnum == 0u && ref.entnum < MAX_GENTITIES &&
            IsEntityInUse(static_cast<int>(ref.entnum))) {
            return static_cast<int>(ref.entnum);
        }
    } else if (t == se::vm::kVarInteger) {
        const int n = se::vm::GetInt(paramIdx, inst);
        if (n >= 0 && n < MAX_GENTITIES && IsEntityInUse(n)) return n;
    }
    return kEntityNumNone;
}

void RunSingleCapsuleTrace(const float start[3], const float end[3],
                           const float mins[3], const float maxs[3],
                           int passEntNum, int contentMask,
                           trace_t& outTrace, float outHitPos[3]) {
    alignas(8) std::uint8_t colCtxBuf[40]{};
    kColContextInit(colCtxBuf);

    std::memset(&outTrace, 0, sizeof(outTrace));
    outTrace.fraction = 1.0f;

    kG_TraceCapsule(&outTrace, start, mins, maxs, end, passEntNum, contentMask, colCtxBuf);

    outHitPos[0] = start[0] + (end[0] - start[0]) * outTrace.fraction;
    outHitPos[1] = start[1] + (end[1] - start[1]) * outTrace.fraction;
    outHitPos[2] = start[2] + (end[2] - start[2]) * outTrace.fraction;
}

void __cdecl GScr_SE_TraceBox() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    const unsigned int argc = se::vm::GetNumParam(inst);
    if (argc < 4u ||
        se::vm::GetType(0, inst) != se::vm::kVarVector ||
        se::vm::GetType(1, inst) != se::vm::kVarVector ||
        se::vm::GetType(2, inst) != se::vm::kVarVector ||
        se::vm::GetType(3, inst) != se::vm::kVarVector) {
        se::vm::AddUndefined(inst);
        return;
    }

    float start[3]{}, end[3]{}, mins[3]{}, maxs[3]{};
    se::vm::GetVector(0, start, inst);
    se::vm::GetVector(1, end, inst);
    se::vm::GetVector(2, mins, inst);
    se::vm::GetVector(3, maxs, inst);
    if (!IsSafeWorldVec3(start) || !IsSafeWorldVec3(end) ||
        !IsSafeWorldVec3(mins) || !IsSafeWorldVec3(maxs)) {
        se::vm::AddUndefined(inst);
        return;
    }
    for (int i = 0; i < 3; ++i) {
        if (mins[i] > maxs[i]) {
            std::swap(mins[i], maxs[i]);
        }
    }

    const int passEntNum = ParseOptionalIgnoreEntParam(4u);
    const int contentMask = (argc >= 6u && se::vm::IsDefined(5u, inst))
        ? GetParamInt(5u, inst, kDefaultTraceContentMask)
        : kDefaultTraceContentMask;

    trace_t tr{};
    float hitPos[3]{};
    RunSingleCapsuleTrace(start, end, mins, maxs, passEntNum, contentMask, tr, hitPos);
    PushTraceResultToVm(tr, hitPos, tr.fraction);
}

void __cdecl GScr_SE_TraceSphere() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    const unsigned int argc = se::vm::GetNumParam(inst);
    float radius = -1.0f;
    if (argc < 3u ||
        se::vm::GetType(0, inst) != se::vm::kVarVector ||
        se::vm::GetType(1, inst) != se::vm::kVarVector ||
        !TryGetFiniteFloatParam(2u, inst, radius) ||
        radius < 0.0f || radius > 1e6f) {
        se::vm::AddUndefined(inst);
        return;
    }

    float start[3]{}, end[3]{};
    se::vm::GetVector(0, start, inst);
    se::vm::GetVector(1, end, inst);
    if (!IsSafeWorldVec3(start) || !IsSafeWorldVec3(end)) {
        se::vm::AddUndefined(inst);
        return;
    }
    const float mins[3]{-radius, -radius, -radius};
    const float maxs[3]{radius, radius, radius};

    const int passEntNum = ParseOptionalIgnoreEntParam(3u);
    const int contentMask = (argc >= 5u && se::vm::IsDefined(4u, inst))
        ? GetParamInt(4u, inst, kDefaultTraceContentMask)
        : kDefaultTraceContentMask;

    trace_t tr{};
    float hitPos[3]{};
    RunSingleCapsuleTrace(start, end, mins, maxs, passEntNum, contentMask, tr, hitPos);
    PushTraceResultToVm(tr, hitPos, tr.fraction);
}

void __cdecl GScr_SE_TraceAllEntities() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    const unsigned int argc = se::vm::GetNumParam(inst);

    if (argc < 4u ||
        se::vm::GetType(0, inst) != se::vm::kVarVector ||
        se::vm::GetType(1, inst) != se::vm::kVarVector ||
        se::vm::GetType(2, inst) != se::vm::kVarVector ||
        se::vm::GetType(3, inst) != se::vm::kVarVector) {
        se::vm::MakeArray(inst);
        return;
    }

    float start[3]{}, end[3]{}, mins[3]{}, maxs[3]{};
    se::vm::GetVector(0, start, inst);
    se::vm::GetVector(1, end, inst);
    se::vm::GetVector(2, mins, inst);
    se::vm::GetVector(3, maxs, inst);
    if (!IsSafeWorldVec3(start) || !IsSafeWorldVec3(end) ||
        !IsSafeWorldVec3(mins) || !IsSafeWorldVec3(maxs)) {
        se::vm::MakeArray(inst);
        return;
    }
    for (int i = 0; i < 3; ++i) {
        if (mins[i] > maxs[i]) {
            std::swap(mins[i], maxs[i]);
        }
    }

    const int contentMask = (argc >= 5u && se::vm::IsDefined(4u, inst))
        ? GetParamInt(4u, inst, kDefaultTraceContentMask)
        : kDefaultTraceContentMask;

    // MakeArray MUST be called after all input parameters are consumed so inparamcount is intact.
    se::vm::MakeArray(inst);

    const float delta[3]{end[0] - start[0], end[1] - start[1], end[2] - start[2]};
    const float totalDist = std::sqrt(delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2]);
    float dir[3]{1.0f, 0.0f, 0.0f};
    if (totalDist > 1e-4f) {
        dir[0] = delta[0] / totalDist;
        dir[1] = delta[1] / totalDist;
        dir[2] = delta[2] / totalDist;
    }

    float curStart[3]{start[0], start[1], start[2]};
    int passEntNum = kEntityNumNone;
    std::unordered_set<int> seenEnts;
    constexpr int kMaxTraceHits = 16;

    for (int step = 0; step < kMaxTraceHits; ++step) {
        trace_t tr{};
        float hitPos[3]{};
        RunSingleCapsuleTrace(curStart, end, mins, maxs, passEntNum, contentMask, tr, hitPos);

        if (tr.fraction >= 1.0f && !tr.startsolid && !tr.allsolid) {
            break;
        }

        float globalFrac = tr.fraction;
        if (totalDist > 1e-4f) {
            const float proj = (hitPos[0] - start[0]) * dir[0] +
                               (hitPos[1] - start[1]) * dir[1] +
                               (hitPos[2] - start[2]) * dir[2];
            globalFrac = (std::max)(0.0f, (std::min)(1.0f, proj / totalDist));
        }

        const bool hitDynamicEnt = (tr.hitType == TRACE_HITTYPE_ENTITY && tr.hitId < kDefaultWorldEntNum);
        if (!hitDynamicEnt) {
            PushTraceResultToVm(tr, hitPos, globalFrac);
            se::vm::AddArray(inst);
            break;
        }

        const int hitEntId = static_cast<int>(tr.hitId);
        if (seenEnts.insert(hitEntId).second) {
            PushTraceResultToVm(tr, hitPos, globalFrac);
            se::vm::AddArray(inst);
        }

        if (totalDist <= 1e-4f) {
            break;
        }

        passEntNum = hitEntId;
        const float advance = (tr.startsolid || tr.fraction < 0.001f) ? 2.0f : 1.0f;
        curStart[0] = hitPos[0] + dir[0] * advance;
        curStart[1] = hitPos[1] + dir[1] * advance;
        curStart[2] = hitPos[2] + dir[2] * advance;

        const float remain = (end[0] - curStart[0]) * dir[0] +
                             (end[1] - curStart[1]) * dir[1] +
                             (end[2] - curStart[2]) * dir[2];
        if (remain <= 0.5f) {
            break;
        }
    }
}

// =========================================================================
// 5. GSC & CSC Builtins: Dynamic Omni Lights & Tag Queries
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AddDynamicLight() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    float radius = 128.0f;
    if (argc < 3u ||
        se::vm::GetType(0, Inst) != se::vm::kVarVector ||
        se::vm::GetType(1, Inst) != se::vm::kVarVector ||
        !TryGetFiniteFloatParam(2u, Inst, radius)) {
        se::vm::AddBool(false, Inst);
        return;
    }

    float origin[3]{}, rgb[3]{};
    se::vm::GetVector(0, origin, Inst);
    se::vm::GetVector(1, rgb, Inst);
    if (!IsSafeWorldVec3(origin) || !IsFiniteVec3(rgb)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const float intensity = (argc >= 4u) ? GetParamNumber(3u, Inst, 1.0f) : 1.0f;
    const int rawDur = (argc >= 5u) ? GetParamInt(4u, Inst, 0) : 0;
    const auto durMs = static_cast<std::uint32_t>((std::max)(0, rawDur));

    const bool ok = se::world::AddTimedDynamicLight(origin, rgb, radius, intensity, NowSteadyMs(), durMs);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearDynamicLights() {
    se::world::ClearTimedLights();
    se::world::ClearAttachedLights();
    se::overlay::ClearDynamicLights();
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Method_SE_AttachDynamicLight(scr_entref_t entref) {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    const char* tagName = nullptr;
    float radius = 128.0f;
    if (entref.classnum != 0u || entref.entnum >= MAX_GENTITIES || argc < 3u ||
        !TryGetStringParam(0, Inst, tagName) ||
        se::vm::GetType(1, Inst) != se::vm::kVarVector ||
        !TryGetFiniteFloatParam(2u, Inst, radius)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    if constexpr (Inst == SCRIPTINSTANCE_SERVER) {
        if (!IsEntityInUse(static_cast<int>(entref.entnum))) {
            se::vm::AddBool(false, Inst);
            return;
        }
    }

    float rgb[3]{};
    se::vm::GetVector(1, rgb, Inst);
    if (!IsFiniteVec3(rgb)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const float intensity = (argc >= 4u) ? GetParamNumber(3u, Inst, 1.0f) : 1.0f;

    const bool ok = se::world::AttachDynamicLight(
        static_cast<int>(entref.entnum), tagName,
        rgb[0], rgb[1], rgb[2], radius, intensity);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Method_SE_DetachDynamicLight(scr_entref_t entref) {
    if (entref.classnum != 0u || entref.entnum >= MAX_GENTITIES) {
        se::vm::AddBool(false, Inst);
        return;
    }
    if constexpr (Inst == SCRIPTINSTANCE_SERVER) {
        if (!IsEntityInUse(static_cast<int>(entref.entnum))) {
            se::vm::AddBool(false, Inst);
            return;
        }
    }
    se::world::DetachDynamicLight(static_cast<int>(entref.entnum));
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Method_SE_GetTagOrigin(scr_entref_t entref) {
    const char* tagName = nullptr;
    if (entref.classnum != 0u || entref.entnum >= MAX_GENTITIES ||
        !TryGetStringParam(0, Inst, tagName)) {
        se::vm::AddUndefined(Inst);
        return;
    }
    if constexpr (Inst == SCRIPTINSTANCE_SERVER) {
        if (!IsEntityInUse(static_cast<int>(entref.entnum))) {
            se::vm::AddUndefined(Inst);
            return;
        }
    }

    float outOrg[3]{0.0f, 0.0f, 0.0f};
    if (ResolveEntityTagWorldOrigin(static_cast<int>(entref.entnum), tagName, false, outOrg) == 0) {
        se::vm::AddUndefined(Inst);
        return;
    }
    se::vm::AddVector(outOrg, Inst);
}

// =========================================================================
// 6. GSC Builtins: Auto-Reverting Atmosphere & Smooth Timescale
// =========================================================================

void __cdecl GScr_SE_SetFog() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    const unsigned int argc = se::vm::GetNumParam(inst);
    float startDist = 0.0f;
    float halfDist = 1000.0f;
    if (argc < 3u ||
        !TryGetFiniteFloatParam(0u, inst, startDist) ||
        !TryGetFiniteFloatParam(1u, inst, halfDist) ||
        se::vm::GetType(2, inst) != se::vm::kVarVector) {
        se::vm::AddBool(false, inst);
        return;
    }

    startDist = (std::max)(0.0f, startDist);
    halfDist = (std::max)(0.0f, halfDist);
    float rgb[3]{};
    se::vm::GetVector(2u, rgb, inst);
    float maxOpacity = 1.0f;
    if (argc >= 4u && se::vm::IsDefined(3u, inst)) {
        if (!TryGetFiniteFloatParam(3u, inst, maxOpacity)) {
            se::vm::AddBool(false, inst);
            return;
        }
        maxOpacity = (std::max)(0.0f, (std::min)(1.0f, maxOpacity));
    }
    const int transitionMs = (argc >= 5u)
        ? (std::max)(0, GetParamInt(4u, inst, 0))
        : 0;

    if (!IsFiniteVec3(rgb)) {
        se::vm::AddBool(false, inst);
        return;
    }

    const float density = (halfDist > 0.001f) ? (0.69314718f / halfDist) : 0.0f;
    char fogBuf[192]{};
    std::snprintf(fogBuf, sizeof(fogBuf), "%g %g %g %g %g %g %i",
                  startDist, density,
                  (std::max)(0.0f, (std::min)(1.0f, rgb[0])),
                  (std::max)(0.0f, (std::min)(1.0f, rgb[1])),
                  (std::max)(0.0f, (std::min)(1.0f, rgb[2])),
                  maxOpacity, transitionMs);

    se::world::SetFogOverride(startDist, halfDist, rgb, maxOpacity, transitionMs);
    if (com_sv_running != nullptr && com_sv_running->current.enabled) {
        CallSVSetFogForClientSeh(-1, fogBuf);
    }
    se::vm::AddBool(true, inst);
}

void __cdecl GScr_SE_ResetFog() {
    ApplyResetFogInternal();
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_SetSunColor() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    const unsigned int argc = se::vm::GetNumParam(inst);
    if (argc < 1u || se::vm::GetType(0, inst) != se::vm::kVarVector) {
        se::vm::AddBool(false, inst);
        return;
    }

    float rgb[3]{};
    se::vm::GetVector(0u, rgb, inst);
    float intensity = 1.0f;
    if (argc >= 2u && se::vm::IsDefined(1u, inst)) {
        if (!TryGetFiniteFloatParam(1u, inst, intensity)) {
            se::vm::AddBool(false, inst);
            return;
        }
    }
    if (!IsFiniteVec3(rgb) || intensity < 0.0f) {
        se::vm::AddBool(false, inst);
        return;
    }

    EnsureSunBaselineCaptured();
    se::world::SetSunColorOverride(rgb, intensity);

    char colBuf[96]{};
    std::snprintf(colBuf, sizeof(colBuf), "%g %g %g 1",
                  (std::max)(0.0f, (std::min)(4.0f, rgb[0])),
                  (std::max)(0.0f, (std::min)(4.0f, rgb[1])),
                  (std::max)(0.0f, (std::min)(4.0f, rgb[2])));
    Dvar_SetFromStringByNameFromSource("r_lightTweakSunColor", colBuf, DVAR_SOURCE_INTERNAL, 0u);

    char lightBuf[64]{};
    std::snprintf(lightBuf, sizeof(lightBuf), "%g", (std::max)(0.0f, (std::min)(16.0f, intensity)));
    Dvar_SetFromStringByNameFromSource("r_lightTweakSunLight", lightBuf, DVAR_SOURCE_INTERNAL, 0u);

    se::vm::AddBool(true, inst);
}

void __cdecl GScr_SE_SetSunDirection() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    if (se::vm::GetNumParam(inst) < 1u || se::vm::GetType(0, inst) != se::vm::kVarVector) {
        se::vm::AddBool(false, inst);
        return;
    }

    float angles[3]{};
    se::vm::GetVector(0u, angles, inst);
    if (!IsFiniteVec3(angles)) {
        se::vm::AddBool(false, inst);
        return;
    }

    EnsureSunBaselineCaptured();
    se::world::SetSunDirectionOverride(angles);

    char dirBuf[96]{};
    std::snprintf(dirBuf, sizeof(dirBuf), "%g %g %g", angles[0], angles[1], angles[2]);
    Dvar_SetFromStringByNameFromSource("r_lightTweakSunDirection", dirBuf, DVAR_SOURCE_INTERNAL, 0u);

    se::vm::AddBool(true, inst);
}

void __cdecl GScr_SE_ResetSun() {
    ApplyResetSunInternal();
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_SetTimescaleSmooth() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    const unsigned int argc = se::vm::GetNumParam(inst);
    float targetScale = -1.0f;
    if (argc < 1u || !TryGetFiniteFloatParam(0u, inst, targetScale) || targetScale <= 0.0f) {
        se::vm::AddBool(false, inst);
        return;
    }
    const int rawDur = (argc >= 2u) ? GetParamInt(1u, inst, 0) : 0;
    const auto durationMs = static_cast<std::uint32_t>((std::max)(0, rawDur));

    float currentScale = 1.0f;
    if (dvar_s* ts = Dvar_FindVar("timescale")) {
        if (std::isfinite(ts->current.value) && ts->current.value > 0.0f) {
            currentScale = ts->current.value;
        }
    }

    const bool ok = se::world::StartTimescaleRamp(currentScale, targetScale, durationMs, NowSteadyMs());
    if (ok && durationMs == 0u) {
        ApplyTimescaleDvar(se::world::GetCurrentTimescale());
    }
    se::vm::AddBool(ok, inst);
}

} // namespace

// =========================================================================
// Public Coordinator Integration Entry Points
// =========================================================================

void SE_RegisterWorldBuiltins() {
    using namespace se::script_reg;

    RegisterFeature("world_ai_xanim");
    RegisterFeature("custom_projectiles");
    RegisterFeature("hitloc_damage");
    RegisterFeature("swept_traces");
    RegisterFeature("dynamic_lights");
    RegisterFeature("atmosphere_time");

    // 1. AI & XAnim Blending
    Register(Domain::ServerMethod, "se_playanim",         (void*)&EntCmd_SE_PlayAnim);
    Register(Domain::ServerMethod, "se_setanimrate",      (void*)&EntCmd_SE_SetAnimRate);
    Register(Domain::ServerMethod, "se_setanimtime",      (void*)&EntCmd_SE_SetAnimTime);
    Register(Domain::ServerFunc,   "se_getanimlength",    (void*)&GScr_SE_GetAnimLength);
    Register(Domain::ServerMethod, "se_getanimlength",    (void*)&EntCmd_SE_GetAnimLength);
    Register(Domain::ServerMethod, "se_clearanim",        (void*)&EntCmd_SE_ClearAnim);
    Register(Domain::ServerMethod, "se_setaisightrange",  (void*)&ActorCmd_SE_SetAISightRange);
    Register(Domain::ServerMethod, "se_getaisightrange",  (void*)&ActorCmd_SE_GetAISightRange);
    Register(Domain::ServerMethod, "se_setaigoalradius",  (void*)&ActorCmd_SE_SetAIGoalRadius);

    // 2. Projectiles
    Register(Domain::ServerFunc,   "se_spawnprojectile",    (void*)&GScr_SE_SpawnProjectile);
    Register(Domain::ServerFunc,   "se_onprojectilespawn",  (void*)&GScr_SE_OnProjectileSpawn);
    Register(Domain::ServerFunc,   "se_onprojectileexplode",(void*)&GScr_SE_OnProjectileExplode);

    // 3. Per-Hitloc Damage Multipliers
    Register(Domain::ServerMethod, "se_sethitlocdamagescale",    (void*)&EntCmd_SE_SetHitlocDamageScale);
    Register(Domain::ServerMethod, "se_gethitlocdamagescale",    (void*)&EntCmd_SE_GetHitlocDamageScale);
    Register(Domain::ServerMethod, "se_clearhitlocdamagescales", (void*)&EntCmd_SE_ClearHitlocDamageScales);

    // 4. Swept Geometry Traces
    Register(Domain::ServerFunc,   "se_tracebox",         (void*)&GScr_SE_TraceBox);
    Register(Domain::ServerFunc,   "se_tracesphere",      (void*)&GScr_SE_TraceSphere);
    Register(Domain::ServerFunc,   "se_traceallentities", (void*)&GScr_SE_TraceAllEntities);

    // 5. Dynamic Omni Lights & Tag Queries (GSC + CSC)
    RegisterOrUpdate(Domain::ServerFunc,   "se_adddynamiclight",    (void*)&Builtin_SE_AddDynamicLight<SCRIPTINSTANCE_SERVER>);
    RegisterOrUpdate(Domain::ClientFunc,   "se_adddynamiclight",    (void*)&Builtin_SE_AddDynamicLight<SCRIPTINSTANCE_CLIENT>);
    RegisterOrUpdate(Domain::ServerFunc,   "se_cleardynamiclights", (void*)&Builtin_SE_ClearDynamicLights<SCRIPTINSTANCE_SERVER>);
    RegisterOrUpdate(Domain::ClientFunc,   "se_cleardynamiclights", (void*)&Builtin_SE_ClearDynamicLights<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerMethod, "se_attachdynamiclight", (void*)&Method_SE_AttachDynamicLight<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientMethod, "se_attachdynamiclight", (void*)&Method_SE_AttachDynamicLight<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerMethod, "se_detachdynamiclight", (void*)&Method_SE_DetachDynamicLight<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientMethod, "se_detachdynamiclight", (void*)&Method_SE_DetachDynamicLight<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerMethod, "se_gettagorigin",       (void*)&Method_SE_GetTagOrigin<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientMethod, "se_gettagorigin",       (void*)&Method_SE_GetTagOrigin<SCRIPTINSTANCE_CLIENT>);

    // 6. Atmosphere & Time
    Register(Domain::ServerFunc,   "se_setfog",             (void*)&GScr_SE_SetFog);
    Register(Domain::ServerFunc,   "se_resetfog",           (void*)&GScr_SE_ResetFog);
    Register(Domain::ServerFunc,   "se_setsuncolor",        (void*)&GScr_SE_SetSunColor);
    Register(Domain::ServerFunc,   "se_setsundirection",    (void*)&GScr_SE_SetSunDirection);
    Register(Domain::ServerFunc,   "se_resetsun",           (void*)&GScr_SE_ResetSun);
    Register(Domain::ServerFunc,   "se_settimescalesmooth", (void*)&GScr_SE_SetTimescaleSmooth);
}

void SE_InstallWorldHooks() {
    if (g_worldHooksInstalled) return;
    g_worldHooksInstalled = true;

    // Exact 16-byte verified retail BlackOps.exe (0x00400000) prologues
    static constexpr std::uint8_t kExpLaunchRocket[16] = {
        0x8B, 0x44, 0x24, 0x08, 0x83, 0xEC, 0x20, 0x53,
        0x55, 0x56, 0x57, 0x50, 0xE8, 0x3F, 0x58, 0xE2
    };
    static constexpr std::uint8_t kExpExplodeMissile[16] = {
        0x81, 0xEC, 0xB4, 0x00, 0x00, 0x00, 0x0F, 0x57,
        0xC0, 0x55, 0x56, 0x8B, 0xB4, 0x24, 0xC0, 0x00
    };

    // Verify retail callable entry prologues (read-only audit check)
    static constexpr std::uint8_t kExpGetEntAnimTree[16] = {
        0x56, 0x8B, 0x74, 0x24, 0x08, 0x57, 0x56, 0xE8,
        0x74, 0xDB, 0xFF, 0xFF, 0x8B, 0xF8, 0x83, 0xC4
    };
    static constexpr std::uint8_t kExpClearWeights[16] = {
        0x56, 0x8B, 0x74, 0x24, 0x08, 0x0F, 0xB7, 0x46,
        0x04, 0x66, 0x85, 0xC0, 0x74, 0x2E, 0x8B, 0x4C
    };
    static constexpr std::uint8_t kExpXAnimGetLen[16] = {
        0x8B, 0x44, 0x24, 0x08, 0x8B, 0x4C, 0x24, 0x04,
        0xC1, 0xE0, 0x04, 0x8B, 0x44, 0x08, 0x24, 0x0F
    };
    static constexpr std::uint8_t kExpTraceCapsule[16] = {
        0x8B, 0x44, 0x24, 0x18, 0x83, 0xEC, 0x0C, 0x50,
        0x8D, 0x4C, 0x24, 0x04, 0x51, 0xE8, 0x5E, 0x48
    };
    static constexpr std::uint8_t kExpColContextInit[16] = {
        0x8B, 0xC1, 0x33, 0xC9, 0xBA, 0xFF, 0x03, 0x00,
        0x00, 0x89, 0x08, 0x89, 0x48, 0x04, 0x89, 0x48
    };
    static constexpr std::uint8_t kExpSetFog[16] = {
        0x0F, 0x57, 0xC0, 0x0F, 0x2F, 0x44, 0x24, 0x04,
        0x56, 0x57, 0x8B, 0xF0, 0x8B, 0xF9, 0x76, 0x19
    };

    const bool okLaunch = g_worldPatchGuard.VerifyAndDetour(
        "G_LaunchRocket", 0x005FFF20u,
        kExpLaunchRocket, sizeof(kExpLaunchRocket),
        reinterpret_cast<void*>(&hk_G_LaunchRocket),
        reinterpret_cast<void**>(&G_LaunchRocket_o));

    const bool okExplode = g_worldPatchGuard.VerifyAndDetour(
        "G_ExplodeMissile", 0x004EB8B0u,
        kExpExplodeMissile, sizeof(kExpExplodeMissile),
        reinterpret_cast<void*>(&hk_G_ExplodeMissile),
        reinterpret_cast<void**>(&G_ExplodeMissile_o));

    const bool vAnimTree = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x006055A0u), kExpGetEntAnimTree, sizeof(kExpGetEntAnimTree));
    const bool vClearW   = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x0041F500u), kExpClearWeights, sizeof(kExpClearWeights));
    const bool vAnimLen  = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x0058DF80u), kExpXAnimGetLen, sizeof(kExpXAnimGetLen));
    const bool vTrace    = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x004EE360u), kExpTraceCapsule, sizeof(kExpTraceCapsule));
    const bool vColCtx   = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x004B3E90u), kExpColContextInit, sizeof(kExpColContextInit));
    const bool vFog      = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x007FE4D0u), kExpSetFog, sizeof(kExpSetFog));

    se::log::Info("world",
        "hooks installed launch=%d explode=%d | verified anim_tree=%d clear_w=%d anim_len=%d trace=%d col_ctx=%d fog=%d",
        okLaunch ? 1 : 0, okExplode ? 1 : 0,
        vAnimTree ? 1 : 0, vClearW ? 1 : 0, vAnimLen ? 1 : 0,
        vTrace ? 1 : 0, vColCtx ? 1 : 0, vFog ? 1 : 0);
}

void SE_UninstallWorldHooks() {
    if (!g_worldHooksInstalled) return;
    g_worldPatchGuard.RevertAll();
    G_LaunchRocket_o = nullptr;
    G_ExplodeMissile_o = nullptr;
    g_worldHooksInstalled = false;
    se::log::Info("world", "hooks uninstalled");
}

void SE_ShutdownWorld(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER) return;

    if (se::world::HasFogOverride()) {
        ApplyResetFogInternal();
    }
    if (se::world::HasSunOverride()) {
        ApplyResetSunInternal();
    }
    if (se::world::HasTimescaleOverride()) {
        const float baseline = se::world::ResetTimescale();
        ApplyTimescaleDvar(baseline);
    }

    {
        std::lock_guard<std::mutex> lock(g_projListenerMutex);
        g_projSpawnListeners.clear();
        g_projExplodeListeners.clear();
        g_projSpawnListenerCount.store(0u, std::memory_order_release);
        g_projExplodeListenerCount.store(0u, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(g_worldTagAtomMutex);
        g_worldTagAtomCache.clear();
    }

    se::world::ResetAll();
    se::overlay::ClearDynamicLights();
}

void SE_TickWorldFrame() {
    const bool rampActive = se::world::IsTimescaleRampActive();
    const bool hasTimed = se::world::HasTimedLights();
    if (!rampActive && !hasTimed) {
        return;
    }

    const std::uint64_t nowMs = NowSteadyMs();
    if (rampActive) {
        float newScale = 1.0f;
        if (se::world::TickTimescale(nowMs, newScale)) {
            ApplyTimescaleDvar(newScale);
        }
    }
    if (hasTimed) {
        se::world::PruneExpiredTimedLights(nowMs);
    }
}

int SE_WorldApplyHitlocDamageScale(int entNum, int hitLoc, int damage) {
    return se::world::ApplyHitlocDamageScale(entNum, hitLoc, damage);
}

void SE_WorldSubmitAttachedLights() {
    const bool hasTimed = se::world::HasTimedLights();
    const bool hasAttached = se::world::HasAttachedLights();
    if (!hasTimed && !hasAttached) {
        return;
    }

    if (hasTimed) {
        const auto timed = se::world::SnapshotTimedLights(NowSteadyMs());
        for (const auto& l : timed) {
            float org[3]{l.origin[0], l.origin[1], l.origin[2]};
            kR_AddOmniLightToScene(org, 0, l.radius,
                                   l.rgb[0] * l.intensity,
                                   l.rgb[1] * l.intensity,
                                   l.rgb[2] * l.intensity);
            se::overlay::RecordDynamicLightSubmit();
        }
    }

    if (hasAttached) {
        const auto attached = se::world::SnapshotAttachedLights();
        for (const auto& l : attached) {
            float org[3]{0.0f, 0.0f, 0.0f};
            if (ResolveEntityTagWorldOrigin(l.entNum, l.tagName.c_str(), true, org) == 0) {
                continue;
            }
            kR_AddOmniLightToScene(org, 0, l.radius,
                                   l.rgb[0] * l.intensity,
                                   l.rgb[1] * l.intensity,
                                   l.rgb[2] * l.intensity);
            se::overlay::RecordDynamicLightSubmit();
        }
    }
}
