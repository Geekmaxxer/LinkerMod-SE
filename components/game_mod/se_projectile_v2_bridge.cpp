#include "stdafx.h"
#include "se_projectile_v2_bridge.hpp"
#include "se_script_vm.hpp"

#include "../se_core/se_log.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_projectile_v2.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../se_core/se_world_ai_state.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

// =========================================================================
// Verified Retail BlackOps.exe Addresses (0x00400000)
// See docs/binary_proofs/wave16_physics_ai.json
// =========================================================================

using G_GetEntAnimTreeSafe_t = void*(__cdecl*)(gentity_s* ent);
using GScr_SetAnimRateCompleteRecursive_t = int(__cdecl*)(gentity_s* ent, void* xanimTree,
                                                          float rate, int animInfoIndex);
using G_TempEntity_t = gentity_s*(__cdecl*)(const float* origin, int event);
using G_ExplodeMissile_t = void(__cdecl*)(gentity_s* ent);
using G_TraceCapsule_t = void(__cdecl*)(trace_t* results, const float* start, const float* mins,
                                        const float* maxs, const float* end, int passEntityNum,
                                        int contentMask, void* colContext);
using ColContextInit_t = void(__thiscall*)(void* ctx);
using Com_GetServerDObj_t = DObj*(__cdecl*)(int entnum);
using DObjGetBoneIndex_t = int(__cdecl*)(DObj* obj, unsigned short name, unsigned char* index, int modelIndex);
using SL_FindLowercaseString_t = unsigned int(__cdecl*)(const char* str, int inst);

using FireWeapon_t = int(__cdecl*)(gentity_s* ent, int gametime, int eventParm);
using PM_BeginWeaponReload_t = int(__cdecl*)(void* pm);
using PM_Weapon_FinishReload_t = int(__cdecl*)(void* pm, int delayedAction);
using PM_UpdateAimDownSightFlag_t = char(__cdecl*)(void* pm, void* pml);
using Weapon_Melee_t = gentity_s*(__cdecl*)(gentity_s* ent, int gameTime);
using PM_FinishWeaponChange_t = int(__cdecl*)(void* pm, int delayedAction);

const auto kG_GetEntAnimTreeSafe               = reinterpret_cast<G_GetEntAnimTreeSafe_t>(0x00603120u);
const auto kGScr_SetAnimRateCompleteRecursive  = reinterpret_cast<GScr_SetAnimRateCompleteRecursive_t>(0x00802950u);
const auto kG_TempEntity                       = reinterpret_cast<G_TempEntity_t>(0x00456E70u);
const auto kG_ExplodeMissile                   = reinterpret_cast<G_ExplodeMissile_t>(0x004EB8B0u);
const auto kG_TraceCapsule                     = reinterpret_cast<G_TraceCapsule_t>(0x004EE360u);
const auto kColContextInit                     = reinterpret_cast<ColContextInit_t>(0x004B3E90u);
const auto kCom_GetServerDObj                  = reinterpret_cast<Com_GetServerDObj_t>(0x0047E340u);
const auto kDObjGetBoneIndex                   = reinterpret_cast<DObjGetBoneIndex_t>(0x005F8A90u);
const auto kSL_FindLowercaseString             = reinterpret_cast<SL_FindLowercaseString_t>(0x0055ABF0u);

constexpr int kEvPhysLaunch            = 76;
constexpr int kTrLinear                = 3; // TR_LINEAR (0x3 in T5; 0x2 is TR_INTERPOLATE_MOVER)
constexpr int kTrGravity               = 6;
constexpr int kTrInterpolate           = 1;
constexpr int kTrRagdollMin            = 0x0C; // TR_RAGDOLL (12)
constexpr int kTrRagdollGravity        = 0x0D; // TR_RAGDOLL_GRAVITY (13)
constexpr int kTrRagdollInterpolate    = 0x0E; // TR_RAGDOLL_INTERPOLATE (14)
constexpr int kEntFlagAnimRateComplete = 0x40000;
constexpr int kPmfSightAiming          = 0x10;
constexpr int kDefaultTraceContentMask = 0x02810011;
constexpr int kDefaultWorldEntNum      = 1022;

se::PatchGuard g_projV2PatchGuard;
bool g_projV2HooksInstalled = false;

FireWeapon_t FireWeapon_o = nullptr;
void* Bullet_Process_o = nullptr;
PM_BeginWeaponReload_t PM_BeginWeaponReload_o = nullptr;
PM_Weapon_FinishReload_t PM_Weapon_FinishReload_o = nullptr;
PM_UpdateAimDownSightFlag_t PM_UpdateAimDownSightFlag_o = nullptr;
Weapon_Melee_t Weapon_Melee_o = nullptr;
PM_FinishWeaponChange_t PM_FinishWeaponChange_o = nullptr;

constexpr std::size_t kWeaponEventCount = static_cast<std::size_t>(se::proj_v2::WeaponEventKind::Count);
constexpr int kMaxRecursionDepth = 4;
std::array<int, kWeaponEventCount> g_weaponRecursionDepth{};
int g_clusterCallbackDepth = 0;

struct ScopedWeaponDepth {
    std::size_t idx = 0u;
    bool entered = false;

    explicit ScopedWeaponDepth(se::proj_v2::WeaponEventKind kind)
        : idx(static_cast<std::size_t>(kind)) {
        if (idx < kWeaponEventCount && g_weaponRecursionDepth[idx] < kMaxRecursionDepth) {
            ++g_weaponRecursionDepth[idx];
            entered = true;
        }
    }

    ~ScopedWeaponDepth() {
        if (entered && idx < kWeaponEventCount) {
            --g_weaponRecursionDepth[idx];
        }
    }
};

// =========================================================================
// Utility Helpers
// =========================================================================

std::string ToLowerAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool IsFiniteVec3(const float v[3]) {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

bool IsCancelReturn(const se::vm::SavedValue& ret) {
    return ret.valid && ret.type == se::vm::kVarInteger && ret.u.intValue == 0;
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

float GetParamNumber(unsigned int idx, scriptInstance_t inst, float fallback = 0.0f) {
    if (se::vm::GetNumParam(inst) <= idx) return fallback;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(idx, inst);
        return std::isfinite(v) ? v : fallback;
    }
    if (t == se::vm::kVarInteger) return static_cast<float>(se::vm::GetInt(idx, inst));
    return fallback;
}

gentity_s* ResolveEntityRef(scr_entref_t entref) {
    if (entref.classnum != 0u || entref.entnum >= MAX_GENTITIES) return nullptr;
    gentity_s* ent = &g_entities[entref.entnum];
    if (reinterpret_cast<const std::uint8_t*>(ent)[0xDDu] == 0u) return nullptr;
    return ent;
}

gentity_s* ResolveEntityParam(unsigned int paramIdx, scriptInstance_t inst) {
    if (se::vm::GetNumParam(inst) <= paramIdx) return nullptr;
    const int t = se::vm::GetType(paramIdx, inst);
    if (t == se::vm::kVarPointer) {
        const unsigned int objId = se::vm::GetObject(paramIdx, inst);
        if (se::vm::GetObjectType(inst, objId) != se::vm::kObjTypeEntity) {
            return nullptr;
        }
        const auto ref = se::vm::GetEntityRef(paramIdx, inst);
        return ResolveEntityRef(ref);
    }
    if (t == se::vm::kVarInteger) {
        const int n = se::vm::GetInt(paramIdx, inst);
        if (n >= 0 && n < MAX_GENTITIES) {
            gentity_s* ent = &g_entities[n];
            if (reinterpret_cast<const std::uint8_t*>(ent)[0xDDu] != 0u) {
                return ent;
            }
        }
    }
    return nullptr;
}

int ResolveEntityNumFromObjId(unsigned int objId) {
    if (objId == 0u || !se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) return -1;
    if (se::vm::GetObjectType(SCRIPTINSTANCE_SERVER, objId) != se::vm::kObjTypeEntity) {
        return -1;
    }
    for (int i = 0; i < MAX_GENTITIES; ++i) {
        const auto* eb = reinterpret_cast<const std::uint8_t*>(&g_entities[i]);
        if (eb[0xDDu] == 0u) continue;
        if (se::vm::GetEntityId(SCRIPTINSTANCE_SERVER, i, 0u, 0u) == objId) {
            return i;
        }
    }
    return -1;
}

const char* WeaponNameFromIndex(int weaponIndex) {
    if (weaponIndex <= 0) return "";
    const WeaponVariantDef* wvd = BG_GetWeaponVariantDef(static_cast<unsigned int>(weaponIndex));
    if (wvd && wvd->szInternalName) return wvd->szInternalName;
    return "";
}

const char* WeaponNameFromEntity(gentity_s* ent) {
    if (!ent) return "";
    const auto* eb = reinterpret_cast<const std::uint8_t*>(ent);
    const auto* client = *reinterpret_cast<const std::uint8_t* const*>(eb + 0x13Cu);
    if (!client) return "";
    const int weapIdx = static_cast<int>(client[0x144u]);
    return WeaponNameFromIndex(weapIdx);
}

gentity_s* PlayerFromPs(const std::uint8_t* ps) {
    if (!ps) return nullptr;
    const int clientNum = static_cast<int>(ps[0x130u]);
    if (clientNum < 0 || clientNum >= MAX_GENTITIES) return nullptr;
    return &g_entities[clientNum];
}

// =========================================================================
// Pure-POD SEH Helpers (No C++ destructors inside __try frames)
// =========================================================================

struct DObjAnimMatRaw {
    float quat[4];
    float trans[3];
    float transWeight;
};

struct BulletImpactPod {
    float normal[3];
    float hitPos[3];
    int surfaceFlags;
    gentity_s* hitEnt;
};

static int ReadBulletTraceResultsSeh(const void* brPtr, BulletImpactPod* outPod) {
    if (!brPtr || !outPod) return 0;
    __try {
        const auto* br = reinterpret_cast<const std::uint8_t*>(brPtr);
        const auto* normal = reinterpret_cast<const float*>(br + 0x00u);
        const int surfaceFlags = *reinterpret_cast<const int*>(br + 0x14u);
        gentity_s* hitEnt = *reinterpret_cast<gentity_s* const*>(br + 0x38u);
        const auto* hitPos = reinterpret_cast<const float*>(br + 0x3Cu);

        outPod->normal[0] = std::isfinite(normal[0]) ? normal[0] : 0.0f;
        outPod->normal[1] = std::isfinite(normal[1]) ? normal[1] : 0.0f;
        outPod->normal[2] = std::isfinite(normal[2]) ? normal[2] : 1.0f;
        outPod->hitPos[0] = std::isfinite(hitPos[0]) ? hitPos[0] : 0.0f;
        outPod->hitPos[1] = std::isfinite(hitPos[1]) ? hitPos[1] : 0.0f;
        outPod->hitPos[2] = std::isfinite(hitPos[2]) ? hitPos[2] : 0.0f;
        outPod->surfaceFlags = surfaceFlags;
        outPod->hitEnt = hitEnt;
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int ApplyAiSpeedScaleSeh(gentity_s* ent, float rateScale, int hasCustomStride, float strideScale) {
    if (!ent) return 0;
    __try {
        auto* eb = reinterpret_cast<std::uint8_t*>(ent);
        if (eb[0xDDu] == 0u) return 0; // not in use

        auto* actor = *reinterpret_cast<std::uint8_t**>(eb + 0x140u);
        void* tree = kG_GetEntAnimTreeSafe(ent);
        int appliedAny = 0;

        if (tree != nullptr) {
            const auto* treeBytes = reinterpret_cast<const std::uint8_t*>(tree);
            const std::uint16_t rootChild = *reinterpret_cast<const std::uint16_t*>(treeBytes + 0x04u);
            if (rootChild != 0u) {
                kGScr_SetAnimRateCompleteRecursive(ent, tree, rateScale, static_cast<int>(rootChild));
                *reinterpret_cast<int*>(eb + 0x170u) |= kEntFlagAnimRateComplete;
                appliedAny = 1;
            }
        }

        if (actor != nullptr) {
            if (hasCustomStride != 0) {
                *reinterpret_cast<float*>(actor + 0xDE8u) = strideScale;
            } else if (appliedAny == 0) {
                // Fallback when entity has no active XAnimTree yet
                *reinterpret_cast<float*>(actor + 0xDE8u) =
                    (std::fabs(rateScale - 1.0f) < 1e-4f) ? 0.0f : rateScale;
            } else if (std::fabs(rateScale - 1.0f) < 1e-4f) {
                *reinterpret_cast<float*>(actor + 0xDE8u) = 0.0f;
            }
            appliedAny = 1;
        }

        return appliedAny;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int EnsureRagdollTrajectorySeh(gentity_s* ent) {
    if (!ent) return 0;
    __try {
        auto* eb = reinterpret_cast<std::uint8_t*>(ent);
        if (eb[0xDDu] == 0u) return 0;

        int* posTr = reinterpret_cast<int*>(eb + 0x0Cu);
        int* aposTr = reinterpret_cast<int*>(eb + 0x30u);

        if (*posTr < kTrRagdollMin || *posTr > kTrRagdollInterpolate) {
            if (*posTr == kTrGravity) {
                *posTr = kTrRagdollGravity;
            } else if (*posTr == kTrInterpolate) {
                *posTr = kTrRagdollInterpolate;
            } else {
                *posTr = kTrRagdollMin;
            }
        }

        if (*aposTr < kTrRagdollMin || *aposTr > kTrRagdollInterpolate) {
            if (*aposTr == kTrGravity) {
                *aposTr = kTrRagdollGravity;
            } else if (*aposTr == kTrInterpolate) {
                *aposTr = kTrRagdollInterpolate;
            } else {
                *aposTr = kTrRagdollMin;
            }
        }

        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int FindBoneIndexByNameSeh(int entNum, const char* boneName) {
    if (entNum < 0 || entNum >= MAX_GENTITIES || !boneName || !boneName[0]) return 0;
    __try {
        const unsigned int atom = kSL_FindLowercaseString(boneName, 0);
        if (atom == 0u || atom > 0xFFFFu) return 0;
        DObj* dobj = kCom_GetServerDObj(entNum);
        if (!dobj || dobj->locked != 0) return 0;
        const int numBones = static_cast<int>(static_cast<unsigned char>(dobj->numBones));
        if (numBones <= 0 || numBones > 160) return 0;
        unsigned char boneIdx = 0xFEu;
        if (kDObjGetBoneIndex(dobj, static_cast<unsigned short>(atom), &boneIdx, -1) != 0 &&
            static_cast<int>(boneIdx) < numBones) {
            return static_cast<int>(boneIdx);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

static int FindNearestBoneIndexSeh(int entNum, const float hitOrigin[3]) {
    if (entNum < 0 || entNum >= MAX_GENTITIES || !hitOrigin) return 0;
    __try {
        DObj* dobj = kCom_GetServerDObj(entNum);
        if (!dobj || dobj->locked != 0) return 0;
        const int numBones = static_cast<int>(static_cast<unsigned char>(dobj->numBones));
        if (numBones <= 0 || numBones > 160) return 0;
        const auto* mats = reinterpret_cast<const DObjAnimMatRaw*>(dobj->skel.mat);
        if (!mats) return 0;

        int bestIdx = 0;
        float bestDistSq = 1e30f;
        for (int i = 0; i < numBones; ++i) {
            const float* t = mats[i].trans;
            if (!std::isfinite(t[0]) || !std::isfinite(t[1]) || !std::isfinite(t[2])) continue;
            const float deltaX = t[0] - hitOrigin[0];
            const float deltaY = t[1] - hitOrigin[1];
            const float deltaZ = t[2] - hitOrigin[2];
            const float d2 = deltaX * deltaX + deltaY * deltaY + deltaZ * deltaZ;
            if (d2 < bestDistSq) {
                bestDistSq = d2;
                bestIdx = i;
            }
        }
        return bestIdx;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int LaunchRagdollImpulseSeh(gentity_s* ent, const float impulseVel[3], int boneIndex) {
    if (!ent || !impulseVel) return 0;
    __try {
        gentity_s* tempEnt = kG_TempEntity(impulseVel, kEvPhysLaunch);
        if (!tempEnt) return 0;
        auto* tb = reinterpret_cast<std::uint8_t*>(tempEnt);
        *reinterpret_cast<int*>(tb + 0xC4u) = ent->s.number; // s.otherEntityNum
        *reinterpret_cast<int*>(tb + 0xBCu) = boneIndex;     // s.eventParm
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int ExplodeMissileSeh(gentity_s* ent) {
    if (!ent) return 0;
    __try {
        kG_ExplodeMissile(ent);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int RunProjectileTraceSeh(const float start[3], const float end[3], int passEntNum,
                                 se::proj_v2::ProjectileTraceHit* outHit) {
    if (!start || !end || !outHit) return 0;
    __try {
        alignas(8) std::uint8_t colCtxBuf[40]{};
        kColContextInit(colCtxBuf);

        trace_t tr{};
        std::memset(&tr, 0, sizeof(tr));
        tr.fraction = 1.0f;

        static constexpr float kProjMins[3]{-2.0f, -2.0f, -2.0f};
        static constexpr float kProjMaxs[3]{ 2.0f,  2.0f,  2.0f};
        kG_TraceCapsule(&tr, start, kProjMins, kProjMaxs, end, passEntNum, kDefaultTraceContentMask, colCtxBuf);

        outHit->fraction = tr.fraction;
        outHit->hit = (tr.fraction < 1.0f || tr.startsolid != 0 || tr.allsolid != 0);
        outHit->hitPos[0] = start[0] + (end[0] - start[0]) * tr.fraction;
        outHit->hitPos[1] = start[1] + (end[1] - start[1]) * tr.fraction;
        outHit->hitPos[2] = start[2] + (end[2] - start[2]) * tr.fraction;
        outHit->normal[0] = tr.normal.vec.v[0];
        outHit->normal[1] = tr.normal.vec.v[1];
        outHit->normal[2] = tr.normal.vec.v[2];
        outHit->hitEntity = (tr.hitType == TRACE_HITTYPE_ENTITY && tr.hitId < kDefaultWorldEntNum);
        outHit->hitEntNum = outHit->hitEntity ? static_cast<int>(tr.hitId) : -1;
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// =========================================================================
// Weapon Lifecycle Event Dispatchers & Retail Detours
// =========================================================================

int __cdecl hk_FireWeapon(gentity_s* ent, int gametime, int eventParm) {
    if (ent &&
        se::proj_v2::HasWeaponLifecycleListeners(se::proj_v2::WeaponEventKind::WeaponFirePre) &&
        se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        ScopedWeaponDepth guard(se::proj_v2::WeaponEventKind::WeaponFirePre);
        if (guard.entered) {
            const auto listeners = se::proj_v2::SnapshotListeners(se::proj_v2::WeaponEventKind::WeaponFirePre);
            const char* weapName = WeaponNameFromEntity(ent);
            bool cancelled = false;

            for (const auto& l : listeners) {
                if (l.scriptInstance != static_cast<int>(SCRIPTINSTANCE_SERVER)) continue;
                std::vector<se::vm::SavedValue> args;
                args.reserve(3);
                args.push_back(se::vm::MakeEntityValue(ent, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeStringValue(weapName));
                args.push_back(se::vm::MakeIntValue(eventParm));

                se::vm::SavedValue ret{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.funcHandle, args, ret);
                if (IsCancelReturn(ret)) {
                    cancelled = true;
                }
                se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
                se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
            }

            if (cancelled) {
                return 0; // Cleanly cancels the shot before ammo/notify/fire
            }
        }
    }

    return FireWeapon_o(ent, gametime, eventParm);
}

#if defined(_M_IX86)
static int __cdecl CallBulletProcessOriginal(gentity_s* attacker,
                                             BulletFireParams* fireParams,
                                             void* traceRes,
                                             WeaponVariantDef* weapVariantDef,
                                             int dFlags,
                                             int gameTime,
                                             int* outImpactFlags,
                                             int processFx) {
    int retVal = 0;
    void* origFn = Bullet_Process_o;
    __asm {
        push processFx
        push outImpactFlags
        push gameTime
        push dFlags
        push weapVariantDef
        push traceRes
        push fireParams
        mov eax, attacker
        call origFn
        add esp, 0x1C
        mov retVal, eax
    }
    return retVal;
}

static int __cdecl Bullet_Process_Impl(gentity_s* attacker,
                                       BulletFireParams* fireParams,
                                       void* traceRes,
                                       WeaponVariantDef* weapVariantDef,
                                       int dFlags,
                                       int gameTime,
                                       int* outImpactFlags,
                                       int processFx) {
    const int ret = CallBulletProcessOriginal(
        attacker, fireParams, traceRes, weapVariantDef, dFlags, gameTime, outImpactFlags, processFx);

    if (traceRes != nullptr &&
        se::proj_v2::HasWeaponLifecycleListeners(se::proj_v2::WeaponEventKind::BulletImpact) &&
        se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        ScopedWeaponDepth guard(se::proj_v2::WeaponEventKind::BulletImpact);
        if (guard.entered) {
            BulletImpactPod pod{};
            if (ReadBulletTraceResultsSeh(traceRes, &pod) != 0) {
                const auto listeners = se::proj_v2::SnapshotListeners(se::proj_v2::WeaponEventKind::BulletImpact);
                const char* weapName = (weapVariantDef && weapVariantDef->szInternalName)
                    ? weapVariantDef->szInternalName : "";

                for (const auto& l : listeners) {
                    if (l.scriptInstance != static_cast<int>(SCRIPTINSTANCE_SERVER)) continue;
                    std::vector<se::vm::SavedValue> args;
                    args.reserve(6);
                    args.push_back(se::vm::MakeEntityValue(attacker, SCRIPTINSTANCE_SERVER));
                    args.push_back(se::vm::MakeEntityValue(pod.hitEnt, SCRIPTINSTANCE_SERVER));
                    args.push_back(se::vm::MakeVectorValue(pod.hitPos));
                    args.push_back(se::vm::MakeVectorValue(pod.normal));
                    args.push_back(se::vm::MakeIntValue(pod.surfaceFlags));
                    args.push_back(se::vm::MakeStringValue(weapName));

                    se::vm::SavedValue cbRet{};
                    se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.funcHandle, args, cbRet);
                    se::vm::ReleaseSavedValue(cbRet, SCRIPTINSTANCE_SERVER);
                    se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
                }
            }
        }
    }

    return ret;
}

__declspec(naked) void hk_Bullet_Process_Naked() {
    __asm {
        // Bullet_Process __usercall: eax = attacker, [esp+0x04..0x1C] = 7 stack args, caller cleans 0x1C
        push dword ptr [esp + 0x1C] // processFx
        push dword ptr [esp + 0x1C] // outImpactFlags
        push dword ptr [esp + 0x1C] // gameTime
        push dword ptr [esp + 0x1C] // dFlags
        push dword ptr [esp + 0x1C] // weapVariantDef
        push dword ptr [esp + 0x1C] // traceRes
        push dword ptr [esp + 0x1C] // fireParams
        push eax                    // attacker
        call Bullet_Process_Impl
        add esp, 0x20
        ret
    }
}
#endif // _M_IX86

int __cdecl hk_PM_BeginWeaponReload(void* pm) {
    if (!se::proj_v2::HasWeaponLifecycleListeners(se::proj_v2::WeaponEventKind::ReloadStart)) {
        return PM_BeginWeaponReload_o(pm);
    }

    const auto* pmBytes = reinterpret_cast<const std::uint8_t*>(pm);
    const bool isServer = (pmBytes != nullptr && pmBytes[0x24Cu] == 1u);
    const auto* ps = isServer ? *reinterpret_cast<const std::uint8_t* const*>(pmBytes + 0x00u) : nullptr;
    const int weapIdx = ps ? static_cast<int>(ps[0x144u]) : 0;

    const int ret = PM_BeginWeaponReload_o(pm);

    if (isServer && ps != nullptr && se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        ScopedWeaponDepth guard(se::proj_v2::WeaponEventKind::ReloadStart);
        if (guard.entered) {
            gentity_s* playerEnt = PlayerFromPs(ps);
            const char* weapName = WeaponNameFromIndex(weapIdx);
            const auto listeners = se::proj_v2::SnapshotListeners(se::proj_v2::WeaponEventKind::ReloadStart);

            for (const auto& l : listeners) {
                if (l.scriptInstance != static_cast<int>(SCRIPTINSTANCE_SERVER)) continue;
                std::vector<se::vm::SavedValue> args;
                args.reserve(2);
                args.push_back(se::vm::MakeEntityValue(playerEnt, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeStringValue(weapName));

                se::vm::SavedValue cbRet{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.funcHandle, args, cbRet);
                se::vm::ReleaseSavedValue(cbRet, SCRIPTINSTANCE_SERVER);
                se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
            }
        }
    }

    return ret;
}

int __cdecl hk_PM_Weapon_FinishReload(void* pm, int delayedAction) {
    if (!se::proj_v2::HasWeaponLifecycleListeners(se::proj_v2::WeaponEventKind::ReloadEnd)) {
        return PM_Weapon_FinishReload_o(pm, delayedAction);
    }

    const auto* pmBytes = reinterpret_cast<const std::uint8_t*>(pm);
    const bool isServer = (pmBytes != nullptr && pmBytes[0x24Cu] == 1u);
    const auto* ps = isServer ? *reinterpret_cast<const std::uint8_t* const*>(pmBytes + 0x00u) : nullptr;
    const std::size_t stateOff = (ps && ps[0x61u] != 0u) ? 0x15Cu : 0x158u;
    const int stateBefore = ps ? *reinterpret_cast<const int*>(ps + stateOff) : 0;
    const int weapIdx = ps ? static_cast<int>(ps[0x144u]) : 0;

    const int ret = PM_Weapon_FinishReload_o(pm, delayedAction);

    const int stateAfter = ps ? *reinterpret_cast<const int*>(ps + stateOff) : 0;
    if (isServer && ps != nullptr && stateBefore != 0 && stateAfter == 0 &&
        se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        ScopedWeaponDepth guard(se::proj_v2::WeaponEventKind::ReloadEnd);
        if (guard.entered) {
            gentity_s* playerEnt = PlayerFromPs(ps);
            const char* weapName = WeaponNameFromIndex(weapIdx);
            const auto listeners = se::proj_v2::SnapshotListeners(se::proj_v2::WeaponEventKind::ReloadEnd);

            for (const auto& l : listeners) {
                if (l.scriptInstance != static_cast<int>(SCRIPTINSTANCE_SERVER)) continue;
                std::vector<se::vm::SavedValue> args;
                args.reserve(2);
                args.push_back(se::vm::MakeEntityValue(playerEnt, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeStringValue(weapName));

                se::vm::SavedValue cbRet{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.funcHandle, args, cbRet);
                se::vm::ReleaseSavedValue(cbRet, SCRIPTINSTANCE_SERVER);
                se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
            }
        }
    }

    return ret;
}

char __cdecl hk_PM_UpdateAimDownSightFlag(void* pm, void* pml) {
    if (!se::proj_v2::HasWeaponLifecycleListeners(se::proj_v2::WeaponEventKind::AdsChanged)) {
        return PM_UpdateAimDownSightFlag_o(pm, pml);
    }

    const auto* pmBytes = reinterpret_cast<const std::uint8_t*>(pm);
    const bool isServer = (pmBytes != nullptr && pmBytes[0x24Cu] == 1u);
    const auto* ps = isServer ? *reinterpret_cast<const std::uint8_t* const*>(pmBytes + 0x00u) : nullptr;
    const bool adsBefore = (ps != nullptr) && ((*reinterpret_cast<const int*>(ps + 0x0Cu) & kPmfSightAiming) != 0);

    const char ret = PM_UpdateAimDownSightFlag_o(pm, pml);

    const bool adsAfter = (ps != nullptr) && ((*reinterpret_cast<const int*>(ps + 0x0Cu) & kPmfSightAiming) != 0);
    if (isServer && ps != nullptr && adsBefore != adsAfter &&
        se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        ScopedWeaponDepth guard(se::proj_v2::WeaponEventKind::AdsChanged);
        if (guard.entered) {
            gentity_s* playerEnt = PlayerFromPs(ps);
            const char* weapName = WeaponNameFromIndex(static_cast<int>(ps[0x144u]));
            const auto listeners = se::proj_v2::SnapshotListeners(se::proj_v2::WeaponEventKind::AdsChanged);

            for (const auto& l : listeners) {
                if (l.scriptInstance != static_cast<int>(SCRIPTINSTANCE_SERVER)) continue;
                std::vector<se::vm::SavedValue> args;
                args.reserve(3);
                args.push_back(se::vm::MakeEntityValue(playerEnt, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeIntValue(adsAfter ? 1 : 0));
                args.push_back(se::vm::MakeStringValue(weapName));

                se::vm::SavedValue cbRet{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.funcHandle, args, cbRet);
                se::vm::ReleaseSavedValue(cbRet, SCRIPTINSTANCE_SERVER);
                se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
            }
        }
    }

    return ret;
}

gentity_s* __cdecl hk_Weapon_Melee(gentity_s* ent, int gameTime) {
    if (!se::proj_v2::HasWeaponLifecycleListeners(se::proj_v2::WeaponEventKind::MeleeHit)) {
        return Weapon_Melee_o(ent, gameTime);
    }

    gentity_s* hitEnt = Weapon_Melee_o(ent, gameTime);

    if (hitEnt != nullptr && ent != nullptr && se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        ScopedWeaponDepth guard(se::proj_v2::WeaponEventKind::MeleeHit);
        if (guard.entered) {
            const char* weapName = WeaponNameFromEntity(ent);
            const auto listeners = se::proj_v2::SnapshotListeners(se::proj_v2::WeaponEventKind::MeleeHit);

            for (const auto& l : listeners) {
                if (l.scriptInstance != static_cast<int>(SCRIPTINSTANCE_SERVER)) continue;
                std::vector<se::vm::SavedValue> args;
                args.reserve(3);
                args.push_back(se::vm::MakeEntityValue(ent, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeEntityValue(hitEnt, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeStringValue(weapName));

                se::vm::SavedValue cbRet{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.funcHandle, args, cbRet);
                se::vm::ReleaseSavedValue(cbRet, SCRIPTINSTANCE_SERVER);
                se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
            }
        }
    }

    return hitEnt;
}

int __cdecl hk_PM_FinishWeaponChange(void* pm, int delayedAction) {
    if (!se::proj_v2::HasWeaponLifecycleListeners(se::proj_v2::WeaponEventKind::WeaponSwitch)) {
        return PM_FinishWeaponChange_o(pm, delayedAction);
    }

    const auto* pmBytes = reinterpret_cast<const std::uint8_t*>(pm);
    const bool isServer = (pmBytes != nullptr && pmBytes[0x24Cu] == 1u);
    const auto* ps = isServer ? *reinterpret_cast<const std::uint8_t* const*>(pmBytes + 0x00u) : nullptr;
    const int oldWeap = ps ? static_cast<int>(ps[0x144u]) : 0;

    const int ret = PM_FinishWeaponChange_o(pm, delayedAction);

    const int newWeap = ps ? static_cast<int>(ps[0x144u]) : 0;
    if (isServer && ps != nullptr && oldWeap != newWeap &&
        se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        ScopedWeaponDepth guard(se::proj_v2::WeaponEventKind::WeaponSwitch);
        if (guard.entered) {
            gentity_s* playerEnt = PlayerFromPs(ps);
            const char* oldName = WeaponNameFromIndex(oldWeap);
            const char* newName = WeaponNameFromIndex(newWeap);
            const auto listeners = se::proj_v2::SnapshotListeners(se::proj_v2::WeaponEventKind::WeaponSwitch);

            for (const auto& l : listeners) {
                if (l.scriptInstance != static_cast<int>(SCRIPTINSTANCE_SERVER)) continue;
                std::vector<se::vm::SavedValue> args;
                args.reserve(3);
                args.push_back(se::vm::MakeEntityValue(playerEnt, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeStringValue(oldName));
                args.push_back(se::vm::MakeStringValue(newName));

                se::vm::SavedValue cbRet{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.funcHandle, args, cbRet);
                se::vm::ReleaseSavedValue(cbRet, SCRIPTINSTANCE_SERVER);
                se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
            }
        }
    }

    return ret;
}

// =========================================================================
// 1. GSC Builtins: Custom Projectile Physics v2
// =========================================================================

bool ParseProjectilePropsStruct(unsigned int objId, se::proj_v2::ProjectileBehaviorSpec& outSpec) {
    if (objId == 0u) return false;
    std::vector<se::vm::ChildVarEntry> children;
    if (!se::vm::ReadArrayOrStructChildren(SCRIPTINSTANCE_SERVER, objId, children)) {
        return false;
    }

    auto asFloat = [](const se::vm::ChildVarEntry& ch, float& dst) -> bool {
        if (ch.valueType == se::vm::kVarFloat) {
            if (!std::isfinite(ch.u.floatValue)) return false;
            dst = ch.u.floatValue;
            return true;
        }
        if (ch.valueType == se::vm::kVarInteger) {
            dst = static_cast<float>(ch.u.intValue);
            return true;
        }
        return false;
    };

    auto asInt = [](const se::vm::ChildVarEntry& ch, int& dst) -> bool {
        if (ch.valueType == se::vm::kVarInteger) {
            dst = ch.u.intValue;
            return true;
        }
        if (ch.valueType == se::vm::kVarFloat) {
            if (!std::isfinite(ch.u.floatValue)) return false;
            dst = SafeFloatToInt(ch.u.floatValue, dst);
            return true;
        }
        return false;
    };

    for (const auto& ch : children) {
        if (!ch.isStringKey || ch.stringKey.empty()) continue;
        const std::string key = ToLowerAscii(ch.stringKey);

        if (key == "gravityscale" || key == "gravity_scale") {
            asFloat(ch, outSpec.gravityScale);
        } else if (key == "bouncecount" || key == "bounce_count" || key == "bounces") {
            asInt(ch, outSpec.bounceCount);
        } else if (key == "restitution" || key == "bounciness") {
            asFloat(ch, outSpec.restitution);
        } else if (key == "homingtargetent" || key == "homing_target_ent" ||
                   key == "homingtarget" || key == "homing_target" || key == "target") {
            if (ch.valueType == se::vm::kVarPointer) {
                outSpec.homingTargetEnt = ResolveEntityNumFromObjId(ch.u.pointerValue);
            } else {
                asInt(ch, outSpec.homingTargetEnt);
            }
        } else if (key == "homingturnratedeg" || key == "homing_turn_rate_deg" ||
                   key == "homingturnrate" || key == "homing_turn_rate" || key == "turnrate") {
            asFloat(ch, outSpec.homingTurnRateDeg);
        } else if (key == "piercecount" || key == "pierce_count" || key == "pierces") {
            asInt(ch, outSpec.pierceCount);
        } else if (key == "proxradius" || key == "prox_radius" || key == "proximityradius") {
            asFloat(ch, outSpec.proxRadius);
        } else if (key == "clustercallback" || key == "cluster_callback" || key == "oncluster") {
            if (ch.valueType == se::vm::kVarFunction && ch.u.codePosValue != nullptr) {
                const unsigned int handle = se::vm::HandleFromCodePos(SCRIPTINSTANCE_SERVER, ch.u.codePosValue);
                outSpec.clusterCallbackHandle = handle;
                outSpec.hasClusterCallback = (handle != 0u);
            }
        } else if (key == "clustercount" || key == "cluster_count") {
            asInt(ch, outSpec.clusterCount);
        } else if (key == "trailfx" || key == "trail_fx") {
            if (ch.valueType == se::vm::kVarString || ch.valueType == se::vm::kVarIString) {
                const char* s = se::vm::SL_ConvertToString(ch.u.stringValue, SCRIPTINSTANCE_SERVER);
                if (s) outSpec.trailFx = s;
            }
        } else if (key == "lightrgb" || key == "light_rgb") {
            if (ch.valueType == se::vm::kVarVector && IsFiniteVec3(ch.u.vectorValue)) {
                outSpec.lightRgb[0] = ch.u.vectorValue[0];
                outSpec.lightRgb[1] = ch.u.vectorValue[1];
                outSpec.lightRgb[2] = ch.u.vectorValue[2];
            }
        } else if (key == "lightradius" || key == "light_radius") {
            asFloat(ch, outSpec.lightRadius);
        } else if (key == "basegravity" || key == "base_gravity") {
            asFloat(ch, outSpec.baseGravity);
        }
    }

    return true;
}

bool ApplySetProjectileBehavior(gentity_s* projEnt, unsigned int propsParamIdx) {
    const auto inst = SCRIPTINSTANCE_SERVER;
    if (!projEnt || se::vm::GetNumParam(inst) <= propsParamIdx ||
        se::vm::GetType(propsParamIdx, inst) != se::vm::kVarPointer) {
        return false;
    }

    const unsigned int objId = se::vm::GetObject(propsParamIdx, inst);
    const unsigned int objType = se::vm::GetObjectType(inst, objId);
    if (objType != se::vm::kObjTypeArray && objType != se::vm::kObjTypeStruct &&
        objType != se::vm::kObjTypeObject) {
        return false;
    }

    se::proj_v2::ProjectileBehaviorSpec spec{};
    if (!ParseProjectilePropsStruct(objId, spec)) {
        return false;
    }

    const int entNum = projEnt->s.number;
    if (!se::proj_v2::SetProjectileBehavior(entNum, spec)) {
        return false;
    }

    const auto clean = se::proj_v2::SanitizeBehaviorSpec(spec);
    if (clean.lightRadius > 0.0f &&
        (clean.lightRgb[0] > 0.0f || clean.lightRgb[1] > 0.0f || clean.lightRgb[2] > 0.0f)) {
        se::world::AttachDynamicLight(entNum, "tag_origin",
                                      clean.lightRgb[0], clean.lightRgb[1], clean.lightRgb[2],
                                      clean.lightRadius, 1.0f);
    }

    return true;
}

void __cdecl EntCmd_SE_SetProjectileBehavior(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    se::vm::AddBool(ApplySetProjectileBehavior(ent, 0u), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_SetProjectileBehavior() {
    gentity_s* ent = ResolveEntityParam(0u, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(ApplySetProjectileBehavior(ent, 1u), SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// 2. GSC Builtins: Cryo / Sprint AI Speed Scale
// =========================================================================

bool ApplySetAiSpeedScale(gentity_s* ent, unsigned int scaleParamIdx) {
    const auto inst = SCRIPTINSTANCE_SERVER;
    const unsigned int argc = se::vm::GetNumParam(inst);
    if (!ent || argc <= scaleParamIdx) {
        return false;
    }

    const float rawScale = GetParamNumber(scaleParamIdx, inst, -1.0f);
    if (!std::isfinite(rawScale)) {
        return false;
    }

    float clampedScale = 1.0f;
    if (!se::proj_v2::SetAiSpeedScale(ent->s.number, rawScale, &clampedScale)) {
        return false;
    }

    int hasCustomStride = 0;
    float strideScale = 0.0f;
    if (argc > scaleParamIdx + 1u && se::vm::IsDefined(scaleParamIdx + 1u, inst)) {
        const float rawStride = GetParamNumber(scaleParamIdx + 1u, inst, 0.0f);
        if (std::isfinite(rawStride) && rawStride >= 0.0f) {
            hasCustomStride = 1;
            strideScale = (std::min)(se::proj_v2::kMaxAiSpeedScale, rawStride);
        }
    }

    ApplyAiSpeedScaleSeh(ent, clampedScale, hasCustomStride, strideScale);
    return true;
}

void __cdecl ActorCmd_SE_SetAISpeedScale(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    se::vm::AddBool(ApplySetAiSpeedScale(ent, 0u), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_SetAISpeedScale() {
    gentity_s* ent = ResolveEntityParam(0u, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(ApplySetAiSpeedScale(ent, 1u), SCRIPTINSTANCE_SERVER);
}

void __cdecl ActorCmd_SE_GetAISpeedScale(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent) {
        se::vm::AddFloat(1.0f, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddFloat(se::proj_v2::GetAiSpeedScale(ent->s.number), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_GetAISpeedScale() {
    gentity_s* ent = ResolveEntityParam(0u, SCRIPTINSTANCE_SERVER);
    if (!ent) {
        se::vm::AddFloat(1.0f, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddFloat(se::proj_v2::GetAiSpeedScale(ent->s.number), SCRIPTINSTANCE_SERVER);
}

void __cdecl ActorCmd_SE_ClearAISpeedScale(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const bool existed = se::proj_v2::ClearAiSpeedScale(ent->s.number);
    ApplyAiSpeedScaleSeh(ent, 1.0f, 1, 0.0f);
    se::vm::AddBool(existed, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_ClearAISpeedScale() {
    gentity_s* ent = ResolveEntityParam(0u, SCRIPTINSTANCE_SERVER);
    if (!ent) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const bool existed = se::proj_v2::ClearAiSpeedScale(ent->s.number);
    ApplyAiSpeedScaleSeh(ent, 1.0f, 1, 0.0f);
    se::vm::AddBool(existed, SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// 3. GSC Builtins: Ragdoll Impulses (SE_StartRagdollEx / SE_ApplyRagdollImpulse)
// =========================================================================

bool ExecuteStartRagdollEx(gentity_s* ent, unsigned int impulseIdx) {
    const auto inst = SCRIPTINSTANCE_SERVER;
    const unsigned int argc = se::vm::GetNumParam(inst);
    if (!ent || argc <= impulseIdx || se::vm::GetType(impulseIdx, inst) != se::vm::kVarVector) {
        return false;
    }

    float impulseVec[3]{0.0f, 0.0f, 0.0f};
    se::vm::GetVector(impulseIdx, impulseVec, inst);
    if (!IsFiniteVec3(impulseVec)) {
        return false;
    }

    int boneIndex = 0;
    if (argc > impulseIdx + 1u) {
        const int optType = se::vm::GetType(impulseIdx + 1u, inst);
        if (optType == se::vm::kVarString || optType == se::vm::kVarIString) {
            const char* boneName = se::vm::GetString(impulseIdx + 1u, inst);
            boneIndex = FindBoneIndexByNameSeh(ent->s.number, boneName);
        }
    }

    if (EnsureRagdollTrajectorySeh(ent) == 0) {
        return false;
    }
    return LaunchRagdollImpulseSeh(ent, impulseVec, boneIndex) != 0;
}

bool ExecuteApplyRagdollImpulse(gentity_s* ent, unsigned int impulseIdx) {
    const auto inst = SCRIPTINSTANCE_SERVER;
    const unsigned int argc = se::vm::GetNumParam(inst);
    if (!ent || argc <= impulseIdx || se::vm::GetType(impulseIdx, inst) != se::vm::kVarVector) {
        return false;
    }

    float impulseVec[3]{0.0f, 0.0f, 0.0f};
    se::vm::GetVector(impulseIdx, impulseVec, inst);
    if (!IsFiniteVec3(impulseVec)) {
        return false;
    }

    int boneIndex = 0;
    if (argc > impulseIdx + 1u) {
        const int optType = se::vm::GetType(impulseIdx + 1u, inst);
        if (optType == se::vm::kVarVector) {
            float hitOrigin[3]{0.0f, 0.0f, 0.0f};
            se::vm::GetVector(impulseIdx + 1u, hitOrigin, inst);
            if (IsFiniteVec3(hitOrigin)) {
                boneIndex = FindNearestBoneIndexSeh(ent->s.number, hitOrigin);
            }
        } else if (optType == se::vm::kVarString || optType == se::vm::kVarIString) {
            const char* boneName = se::vm::GetString(impulseIdx + 1u, inst);
            boneIndex = FindBoneIndexByNameSeh(ent->s.number, boneName);
        }
    }

    if (EnsureRagdollTrajectorySeh(ent) == 0) {
        return false;
    }
    return LaunchRagdollImpulseSeh(ent, impulseVec, boneIndex) != 0;
}

void __cdecl EntCmd_SE_StartRagdollEx(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    se::vm::AddBool(ExecuteStartRagdollEx(ent, 0u), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_StartRagdollEx() {
    gentity_s* ent = ResolveEntityParam(0u, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(ExecuteStartRagdollEx(ent, 1u), SCRIPTINSTANCE_SERVER);
}

void __cdecl EntCmd_SE_ApplyRagdollImpulse(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    se::vm::AddBool(ExecuteApplyRagdollImpulse(ent, 0u), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_ApplyRagdollImpulse() {
    gentity_s* ent = ResolveEntityParam(0u, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(ExecuteApplyRagdollImpulse(ent, 1u), SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// 4. GSC Builtins: Complete Weapon Lifecycle Event Bus
// =========================================================================

template <se::proj_v2::WeaponEventKind Kind>
void __cdecl GScr_SE_OnWeaponEvent() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    if (se::vm::GetNumParam(inst) < 1u ||
        se::vm::GetType(0u, inst) != se::vm::kVarFunction) {
        se::vm::AddInt(0, inst);
        return;
    }

    const unsigned int funcHandle = se::vm::GetFunc(0u, inst);
    if (funcHandle == 0u) {
        se::vm::AddInt(0, inst);
        return;
    }

    const std::uint32_t handle = se::proj_v2::AddListener(Kind, funcHandle, static_cast<int>(inst));
    se::vm::AddInt(static_cast<int>(handle), inst);
}

void __cdecl GScr_SE_RemoveWeaponEventListener() {
    const auto inst = SCRIPTINSTANCE_SERVER;
    if (se::vm::GetNumParam(inst) < 1u ||
        se::vm::GetType(0u, inst) != se::vm::kVarInteger) {
        se::vm::AddBool(false, inst);
        return;
    }
    const int rawHandle = se::vm::GetInt(0u, inst);
    if (rawHandle <= 0) {
        se::vm::AddBool(false, inst);
        return;
    }
    se::vm::AddBool(se::proj_v2::RemoveListener(static_cast<std::uint32_t>(rawHandle)), inst);
}

} // namespace

// =========================================================================
// Public Coordinator Integration Entry Points
// =========================================================================

void SE_RegisterProjectileV2Builtins() {
    using namespace se::script_reg;

    RegisterFeature("projectile_v2");
    RegisterFeature("ai_speed_scale");
    RegisterFeature("ragdoll_impulses");
    RegisterFeature("weapon_lifecycle_bus");

    // 1. Custom Projectile Physics v2
    Register(Domain::ServerMethod, "se_setprojectilebehavior", (void*)&EntCmd_SE_SetProjectileBehavior);
    Register(Domain::ServerFunc,   "se_setprojectilebehavior", (void*)&GScr_SE_SetProjectileBehavior);

    // 2. Cryo / Sprint AI Speed Scale
    Register(Domain::ServerMethod, "se_setaispeedscale",   (void*)&ActorCmd_SE_SetAISpeedScale);
    Register(Domain::ServerFunc,   "se_setaispeedscale",   (void*)&GScr_SE_SetAISpeedScale);
    Register(Domain::ServerMethod, "se_getaispeedscale",   (void*)&ActorCmd_SE_GetAISpeedScale);
    Register(Domain::ServerFunc,   "se_getaispeedscale",   (void*)&GScr_SE_GetAISpeedScale);
    Register(Domain::ServerMethod, "se_clearaispeedscale", (void*)&ActorCmd_SE_ClearAISpeedScale);
    Register(Domain::ServerFunc,   "se_clearaispeedscale", (void*)&GScr_SE_ClearAISpeedScale);

    // 3. Ragdoll Impulses
    Register(Domain::ServerMethod, "se_startragdollex",      (void*)&EntCmd_SE_StartRagdollEx);
    Register(Domain::ServerFunc,   "se_startragdollex",      (void*)&GScr_SE_StartRagdollEx);
    Register(Domain::ServerMethod, "se_applyragdollimpulse", (void*)&EntCmd_SE_ApplyRagdollImpulse);
    Register(Domain::ServerFunc,   "se_applyragdollimpulse", (void*)&GScr_SE_ApplyRagdollImpulse);

    // 4. Complete Weapon Lifecycle Event Bus
    Register(Domain::ServerFunc, "se_onweaponfirepre",          (void*)&GScr_SE_OnWeaponEvent<se::proj_v2::WeaponEventKind::WeaponFirePre>);
    Register(Domain::ServerFunc, "se_onbulletimpact",           (void*)&GScr_SE_OnWeaponEvent<se::proj_v2::WeaponEventKind::BulletImpact>);
    Register(Domain::ServerFunc, "se_onreloadstart",            (void*)&GScr_SE_OnWeaponEvent<se::proj_v2::WeaponEventKind::ReloadStart>);
    Register(Domain::ServerFunc, "se_onreloadend",              (void*)&GScr_SE_OnWeaponEvent<se::proj_v2::WeaponEventKind::ReloadEnd>);
    Register(Domain::ServerFunc, "se_onadschanged",             (void*)&GScr_SE_OnWeaponEvent<se::proj_v2::WeaponEventKind::AdsChanged>);
    Register(Domain::ServerFunc, "se_onmeleehit",               (void*)&GScr_SE_OnWeaponEvent<se::proj_v2::WeaponEventKind::MeleeHit>);
    Register(Domain::ServerFunc, "se_onweaponswitch",           (void*)&GScr_SE_OnWeaponEvent<se::proj_v2::WeaponEventKind::WeaponSwitch>);
    Register(Domain::ServerFunc, "se_removeweaponeventlistener",(void*)&GScr_SE_RemoveWeaponEventListener);
}

void SE_InstallProjectileV2Hooks() {
    if (g_projV2HooksInstalled) return;
    g_projV2HooksInstalled = true;

    // Exact 16-byte verified retail BlackOps.exe (0x00400000) prologues
    // from docs/binary_proofs/wave16_physics_ai.json
    static constexpr std::uint8_t kExpFireWeapon[16] = {
        0x83, 0xEC, 0x58, 0x56, 0x8B, 0x74, 0x24, 0x60,
        0x8B, 0x86, 0x3C, 0x01, 0x00, 0x00, 0xF7, 0x80
    };
    static constexpr std::uint8_t kExpBulletProcess[16] = {
        0x83, 0xEC, 0x1C, 0x8B, 0x54, 0x24, 0x34, 0x53,
        0x8B, 0x5C, 0x24, 0x24, 0x55, 0x8B, 0x6C, 0x24
    };
    static constexpr std::uint8_t kExpBeginReload[16] = {
        0x8B, 0x44, 0x24, 0x04, 0x83, 0xEC, 0x08, 0x53,
        0x55, 0x56, 0x8B, 0x30, 0x8A, 0x46, 0x61, 0x57
    };
    static constexpr std::uint8_t kExpFinishReload[16] = {
        0x8B, 0x44, 0x24, 0x04, 0x53, 0x55, 0x56, 0x8B,
        0x30, 0x8A, 0x46, 0x61, 0x57, 0x8D, 0x9E, 0x5C
    };
    static constexpr std::uint8_t kExpUpdateAdsFlag[16] = {
        0x8B, 0x44, 0x24, 0x08, 0x53, 0x55, 0x56, 0x57,
        0x8B, 0x7C, 0x24, 0x14, 0x8B, 0x37, 0x83, 0x66
    };
    static constexpr std::uint8_t kExpWeaponMelee[16] = {
        0x83, 0xEC, 0x44, 0x57, 0x8B, 0x7C, 0x24, 0x4C,
        0x8B, 0x87, 0x3C, 0x01, 0x00, 0x00, 0xF7, 0x80
    };
    static constexpr std::uint8_t kExpFinishWeapChange[16] = {
        0x83, 0xEC, 0x10, 0x53, 0x55, 0x56, 0x57, 0x8B,
        0x7C, 0x24, 0x24, 0x8B, 0x2F, 0x0F, 0xB6, 0x85
    };

    // Read-only signature audits for direct retail callables
    static constexpr std::uint8_t kExpStartRagdoll[16] = {
        0x8B, 0x44, 0x24, 0x04, 0x8B, 0xC8, 0xC1, 0xE9,
        0x10, 0x56, 0x85, 0xC9, 0x75, 0x11, 0x0F, 0xB7
    };
    static constexpr std::uint8_t kExpTempEntity[16] = {
        0xA1, 0x20, 0x17, 0x48, 0x02, 0x8B, 0x48, 0x18,
        0x53, 0x8B, 0x5C, 0x24, 0x0C, 0x56, 0x57, 0x33
    };
    static constexpr std::uint8_t kExpSetAnimRateRec[16] = {
        0x53, 0x55, 0x56, 0x57, 0x8B, 0x7C, 0x24, 0x18,
        0x57, 0xE8, 0xA2, 0x1C, 0xDF, 0xFF, 0x8B, 0xE8
    };

    const bool okFire = g_projV2PatchGuard.VerifyAndDetour(
        "FireWeapon", 0x004CFC90u, kExpFireWeapon, sizeof(kExpFireWeapon),
        reinterpret_cast<void*>(&hk_FireWeapon), reinterpret_cast<void**>(&FireWeapon_o));

#if defined(_M_IX86)
    const bool okBullet = g_projV2PatchGuard.VerifyAndDetour(
        "Bullet_Process", 0x007D38B0u, kExpBulletProcess, sizeof(kExpBulletProcess),
        reinterpret_cast<void*>(&hk_Bullet_Process_Naked), &Bullet_Process_o);
#else
    const bool okBullet = false;
#endif

    const bool okReloadStart = g_projV2PatchGuard.VerifyAndDetour(
        "PM_BeginWeaponReload", 0x00766220u, kExpBeginReload, sizeof(kExpBeginReload),
        reinterpret_cast<void*>(&hk_PM_BeginWeaponReload), reinterpret_cast<void**>(&PM_BeginWeaponReload_o));

    const bool okReloadEnd = g_projV2PatchGuard.VerifyAndDetour(
        "PM_Weapon_FinishReload", 0x00768EA0u, kExpFinishReload, sizeof(kExpFinishReload),
        reinterpret_cast<void*>(&hk_PM_Weapon_FinishReload), reinterpret_cast<void**>(&PM_Weapon_FinishReload_o));

    const bool okAds = g_projV2PatchGuard.VerifyAndDetour(
        "PM_UpdateAimDownSightFlag", 0x0067B2F0u, kExpUpdateAdsFlag, sizeof(kExpUpdateAdsFlag),
        reinterpret_cast<void*>(&hk_PM_UpdateAimDownSightFlag), reinterpret_cast<void**>(&PM_UpdateAimDownSightFlag_o));

    const bool okMelee = g_projV2PatchGuard.VerifyAndDetour(
        "Weapon_Melee", 0x00642DA0u, kExpWeaponMelee, sizeof(kExpWeaponMelee),
        reinterpret_cast<void*>(&hk_Weapon_Melee), reinterpret_cast<void**>(&Weapon_Melee_o));

    const bool okSwitch = g_projV2PatchGuard.VerifyAndDetour(
        "PM_FinishWeaponChange", 0x00768820u, kExpFinishWeapChange, sizeof(kExpFinishWeapChange),
        reinterpret_cast<void*>(&hk_PM_FinishWeaponChange), reinterpret_cast<void**>(&PM_FinishWeaponChange_o));

    const bool vRagdoll = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x005FDDA0u), kExpStartRagdoll, sizeof(kExpStartRagdoll));
    const bool vTempEnt = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00456E70u), kExpTempEntity, sizeof(kExpTempEntity));
    const bool vAnimRec = se::VerifyMemoryBytes(reinterpret_cast<const void*>(0x00802950u), kExpSetAnimRateRec, sizeof(kExpSetAnimRateRec));

    se::log::Info("proj_v2",
        "hooks installed fire=%d bullet=%d reload_s=%d reload_e=%d ads=%d melee=%d switch=%d | verified ragdoll=%d temp_ent=%d anim_rec=%d",
        okFire ? 1 : 0, okBullet ? 1 : 0, okReloadStart ? 1 : 0, okReloadEnd ? 1 : 0,
        okAds ? 1 : 0, okMelee ? 1 : 0, okSwitch ? 1 : 0,
        vRagdoll ? 1 : 0, vTempEnt ? 1 : 0, vAnimRec ? 1 : 0);
}

void SE_UninstallProjectileV2Hooks() {
    if (!g_projV2HooksInstalled) return;
    g_projV2PatchGuard.RevertAll();
    FireWeapon_o = nullptr;
    Bullet_Process_o = nullptr;
    PM_BeginWeaponReload_o = nullptr;
    PM_Weapon_FinishReload_o = nullptr;
    PM_UpdateAimDownSightFlag_o = nullptr;
    Weapon_Melee_o = nullptr;
    PM_FinishWeaponChange_o = nullptr;
    g_projV2HooksInstalled = false;
    se::log::Info("proj_v2", "hooks uninstalled");
}

void SE_ProjectileV2TickServer(float dtSec) {
    // O(1) lock-free fast-path skip when neither projectiles v2 nor AI speed scales are active
    const bool hasProj = se::proj_v2::HasActiveProjectiles();
    const bool hasAi = se::proj_v2::HasActiveAiSpeedScales();
    if (!hasProj && !hasAi) {
        return;
    }

    if (!std::isfinite(dtSec) || dtSec <= 0.0f) {
        dtSec = 0.05f;
    }
    dtSec = (std::max)(0.001f, (std::min)(0.1f, dtSec));

    if (hasProj) {
        const auto entNums = se::proj_v2::SnapshotActiveProjectileEntNums();
        for (int entNum : entNums) {
            if (entNum < 0 || entNum >= MAX_GENTITIES) {
                se::proj_v2::RemoveProjectile(entNum);
                continue;
            }
            gentity_s* ent = &g_entities[entNum];
            auto* eb = reinterpret_cast<std::uint8_t*>(ent);
            if (eb[0xDDu] == 0u) {
                se::proj_v2::RemoveProjectile(entNum);
                se::world::DetachDynamicLight(entNum);
                continue;
            }

            se::proj_v2::ProjectileRecord rec{};
            if (!se::proj_v2::TryGetProjectileBehavior(entNum, rec)) {
                continue;
            }

            const auto* curOrg = reinterpret_cast<const float*>(eb + 0x11Cu);
            const auto* curVel = reinterpret_cast<const float*>(eb + 0x24u);
            if (!IsFiniteVec3(curOrg) || !IsFiniteVec3(curVel)) {
                continue;
            }

            bool targetValid = false;
            float targetPos[3]{0.0f, 0.0f, 0.0f};
            if (rec.spec.homingTargetEnt >= 0 && rec.spec.homingTargetEnt < MAX_GENTITIES) {
                const auto* tb = reinterpret_cast<const std::uint8_t*>(&g_entities[rec.spec.homingTargetEnt]);
                if (tb[0xDDu] != 0u) {
                    const auto* tOrg = reinterpret_cast<const float*>(tb + 0x11Cu);
                    if (IsFiniteVec3(tOrg)) {
                        targetPos[0] = tOrg[0];
                        targetPos[1] = tOrg[1];
                        const bool hasBody = (*reinterpret_cast<void* const*>(tb + 0x13Cu) != nullptr) ||
                                             (*reinterpret_cast<void* const*>(tb + 0x140u) != nullptr);
                        targetPos[2] = tOrg[2] + (hasBody ? 36.0f : 0.0f);
                        targetValid = true;
                    }
                }
            }

            auto traceFn = [](const float start[3], const float end[3], int passEnt) {
                se::proj_v2::ProjectileTraceHit hit{};
                RunProjectileTraceSeh(start, end, passEnt, &hit);
                return hit;
            };

            se::proj_v2::StepResult step{};
            if (!se::proj_v2::StepProjectile(entNum, curOrg, curVel, targetValid, targetPos, dtSec, traceFn, step) ||
                !step.valid) {
                continue;
            }

            auto* orgDst = reinterpret_cast<float*>(eb + 0x11Cu);
            auto* trBaseDst = reinterpret_cast<float*>(eb + 0x18u);
            auto* trDeltaDst = reinterpret_cast<float*>(eb + 0x24u);
            for (int i = 0; i < 3; ++i) {
                orgDst[i] = step.newPos[i];
                trBaseDst[i] = step.newPos[i];
                trDeltaDst[i] = step.newVel[i];
            }
            *reinterpret_cast<int*>(eb + 0x0Cu) = kTrLinear;
            *reinterpret_cast<int*>(eb + 0x10u) = *reinterpret_cast<const int*>(0x01C04890u);

            if (step.triggerCluster && rec.spec.clusterCallbackHandle != 0u &&
                se::vm::IsVmActive(SCRIPTINSTANCE_SERVER) && g_clusterCallbackDepth < kMaxRecursionDepth) {
                ++g_clusterCallbackDepth;
                std::vector<se::vm::SavedValue> args;
                args.reserve(3);
                args.push_back(se::vm::MakeEntityValue(ent, SCRIPTINSTANCE_SERVER));
                args.push_back(se::vm::MakeVectorValue(step.hitPos));
                args.push_back(se::vm::MakeVectorValue(step.hitNormal));
                se::vm::SavedValue cbRet{};
                se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, rec.spec.clusterCallbackHandle, args, cbRet);
                se::vm::ReleaseSavedValue(cbRet, SCRIPTINSTANCE_SERVER);
                se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
                --g_clusterCallbackDepth;
            }

            if (step.shouldExplode) {
                se::world::DetachDynamicLight(entNum);
                ExplodeMissileSeh(ent);
            }
        }
    }

    if (hasAi) {
        const auto scales = se::proj_v2::SnapshotAiSpeedScales();
        for (const auto& kv : scales) {
            const int entNum = kv.first;
            const float scale = kv.second;
            if (entNum < 0 || entNum >= MAX_GENTITIES) {
                se::proj_v2::ClearAiSpeedScale(entNum);
                continue;
            }
            gentity_s* ent = &g_entities[entNum];
            const auto* eb = reinterpret_cast<const std::uint8_t*>(ent);
            if (eb[0xDDu] == 0u) {
                se::proj_v2::ClearAiSpeedScale(entNum);
                continue;
            }
            ApplyAiSpeedScaleSeh(ent, scale, 0, 0.0f);
        }
    }
}

void SE_ShutdownProjectileV2(scriptInstance_t inst) {
    if (inst == SCRIPTINSTANCE_CLIENT) {
        se::proj_v2::ClearListenersForInstance(static_cast<int>(inst));
        return;
    }
    if (inst != SCRIPTINSTANCE_SERVER) {
        return;
    }

    const auto projCount = se::proj_v2::ActiveProjectileCount();
    const auto aiCount = se::proj_v2::ActiveAiSpeedScaleCount();
    const auto listenerCount = se::proj_v2::TotalListenerCount();

    if (se::proj_v2::HasActiveProjectiles()) {
        const auto entNums = se::proj_v2::SnapshotActiveProjectileEntNums();
        for (int entNum : entNums) {
            se::world::DetachDynamicLight(entNum);
        }
    }

    if (se::proj_v2::HasActiveAiSpeedScales()) {
        const auto scales = se::proj_v2::SnapshotAiSpeedScales();
        for (const auto& kv : scales) {
            if (kv.first >= 0 && kv.first < MAX_GENTITIES) {
                ApplyAiSpeedScaleSeh(&g_entities[kv.first], 1.0f, 1, 0.0f);
            }
        }
    }

    se::proj_v2::ResetAll();
    g_weaponRecursionDepth.fill(0);
    g_clusterCallbackDepth = 0;

    se::log::Info("proj_v2",
        "shutdown_cleanup cleared_proj=%u cleared_ai_scales=%u cleared_weapon_listeners=%u",
        static_cast<unsigned int>(projCount),
        static_cast<unsigned int>(aiCount),
        static_cast<unsigned int>(listenerCount));
}
