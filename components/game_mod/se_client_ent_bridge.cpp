#include "stdafx.h"
#include "se_client_ent_bridge.hpp"
#include "se_render_bridge.hpp"
#include "se_script_vm.hpp"

#include "../se_core/se_client_ents.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_script_registry.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// =========================================================================
// Verified Retail BlackOps.exe Addresses (0x00400000, wave14_ents_vm.json)
// =========================================================================

struct DObjModelRaw {
    XModel* model;
    std::uint16_t boneName;
    std::uint8_t ignoreCollision;
    std::uint8_t pad;
};

static_assert(sizeof(DObjModelRaw) == 0x08u, "DObjModel_s must be 8 bytes");
static_assert(sizeof(DObj) == 0x7Cu, "DObj must be 124 bytes");
static_assert(sizeof(GfxScaledPlacement) == 0x20u, "GfxScaledPlacement must be 32 bytes");

using R_AddXModelToScene_t = void(__cdecl*)(XModel* model, const GfxScaledPlacement* placement,
                                            unsigned short renderFxFlags,
                                            unsigned short* cachedLightingHandle,
                                            float lodBiasOrZero);

using R_AddDObjToScene_t = char(__cdecl*)(DObj* obj, void* pose, unsigned int entnum,
                                          unsigned int renderFxFlags, const float* lightingOrigin,
                                          float materialTime, float materialTime2,
                                          float burnFraction, float wetFraction,
                                          char altXModel, int textureOverrideIndex,
                                          const void* shaderConst120, const void* shaderConst120Alt,
                                          float lodBiasOrZero, float scale);

using DObjCreate_t = int(__cdecl*)(DObjModelRaw* dobjModels, unsigned int numModels,
                                   XAnimTree_s* tree, DObj* outDObj,
                                   unsigned short entnumPlusOne, char isServer,
                                   char isLocalPlayer, char localClientNum);
using DObjFree_t = void(__cdecl*)(DObj* obj);

using XAnimAllocFn_t = void*(__cdecl*)(int size);
using XAnimFreeFn_t = void(__cdecl*)(void* ptr, int size, int inst);
using XAnimCreateTree_t = XAnimTree_s*(__cdecl*)(void* anims, XAnimAllocFn_t allocFn);
using XAnimFreeTree_t = void(__cdecl*)(XAnimTree_s* tree, XAnimFreeFn_t freeFn, int inst);
using XAnimSetGoalWeight_t = int(__cdecl*)(DObj* obj, unsigned int animIndex, float goalWeight,
                                           float goalTime, float rate, unsigned int notifyName,
                                           unsigned int notifyType, int bRestart, int cmdIndex);
using DObjUpdateClientInfo_t = void(__cdecl*)(DObj* obj, float dtime, int notify);

using CG_DObjGetWorldTagPos_t = int(__cdecl*)(const void* pose, DObj* obj,
                                              unsigned int tagName, float outPos[3]);
using CG_DObjGetWorldTagMatrix_t = int(__cdecl*)(const void* pose, DObj* obj,
                                                 unsigned int tagName,
                                                 float outAxis[3][3], float outOrigin[3]);
using CG_GetPose_t = void*(__cdecl*)(int localClientNum, int entnum);
using Com_GetClientDObj_t = DObj*(__cdecl*)(int handle, int localClientNum);
using AnglesToQuat_t = void(__cdecl*)(const float angles[3], float outQuat[4]);
using DB_FindXAssetHeader_t = XAssetHeader(__cdecl*)(XAssetType type, const char* name,
                                                     bool errorIfMissing, int waitTime);
using SL_FindLowercaseString_t = unsigned int(__cdecl*)(const char* str, int inst);
using G_GetEntAnimTreeSafe_t = void*(__cdecl*)(gentity_s* ent);
using XAnimGetAnimsFromTree_t = void*(__cdecl*)(void* tree);

const auto kR_AddXModelToScene      = reinterpret_cast<R_AddXModelToScene_t>(0x006B2A70u);
const auto kR_AddDObjToScene        = reinterpret_cast<R_AddDObjToScene_t>(0x006BFDF0u);
const auto kDObjCreate              = reinterpret_cast<DObjCreate_t>(0x00433870u);
const auto kDObjFree                = reinterpret_cast<DObjFree_t>(0x004F39B0u);
const auto kXAnimCreateTree         = reinterpret_cast<XAnimCreateTree_t>(0x006895A0u);
const auto kXAnimFreeTree           = reinterpret_cast<XAnimFreeTree_t>(0x004F1720u);
const auto kXAnimSetGoalWeight      = reinterpret_cast<XAnimSetGoalWeight_t>(0x004076C0u);
const auto kDObjUpdateClientInfo    = reinterpret_cast<DObjUpdateClientInfo_t>(0x005DE700u);
const auto kXAnimAlloc_Client       = reinterpret_cast<XAnimAllocFn_t>(0x0082CC40u);
const auto kMT_Free                 = reinterpret_cast<XAnimFreeFn_t>(0x004CB9C0u);
const auto kCG_DObjGetWorldTagPos   = reinterpret_cast<CG_DObjGetWorldTagPos_t>(0x0044A0A0u);
const auto kCG_DObjGetWorldTagMat   = reinterpret_cast<CG_DObjGetWorldTagMatrix_t>(0x004BB2E0u);
const auto kCG_GetPose              = reinterpret_cast<CG_GetPose_t>(0x00448F30u);
const auto kCom_GetClientDObj       = reinterpret_cast<Com_GetClientDObj_t>(0x00501850u);
const auto kAnglesToQuat            = reinterpret_cast<AnglesToQuat_t>(0x0069F3C0u);
const auto kDB_FindXAssetHeader     = reinterpret_cast<DB_FindXAssetHeader_t>(0x00699370u);
const auto kSL_FindLowercaseString  = reinterpret_cast<SL_FindLowercaseString_t>(0x0055ABF0u);
const auto kG_GetEntAnimTreeSafe    = reinterpret_cast<G_GetEntAnimTreeSafe_t>(0x00603120u);
const auto kXAnimGetAnimsFromTree   = reinterpret_cast<XAnimGetAnimsFromTree_t>(0x005F4600u);

constexpr std::uintptr_t kSceneDObjCountAddr  = 0x03AD1F2Cu;
constexpr std::uintptr_t kRDobjLimitDvarAddr  = 0x03B1FF00u;
constexpr std::uintptr_t kSceneModelCountAddr = 0x03AF4B30u;
constexpr std::uintptr_t kRModelLimitDvarAddr = 0x03B1FB74u;
constexpr std::uintptr_t kSceneDObjIndexPtr   = 0x03B1F7B8u;
constexpr std::uintptr_t kSceneModelIndexPtr  = 0x03B1F7B4u;
constexpr std::uintptr_t kGEntitiesBaseAddr   = 0x01A796F8u;
constexpr std::size_t    kGEntityStride       = 0x34Cu;
constexpr std::uintptr_t kCgEntitiesPtrAddr   = 0x02FF6684u;
constexpr std::size_t    kCEntityStride       = 0x31Cu;
constexpr std::uintptr_t kClientConnStateAddr = 0x02910164u;

constexpr std::uint32_t  kSceneEntNumMin      = 1024u;
constexpr std::uint32_t  kSceneEntNumMaxExcl  = 1536u;
constexpr std::uint16_t  kSceneIndexEmpty     = 0xFFFFu;
constexpr std::size_t    kSceneModelHardCap   = 1024u;
constexpr std::size_t    kSceneDObjHardCap    = 1024u;
constexpr std::size_t    kSceneSafetyHeadroom = 16u;
constexpr std::size_t    kMaxPerFrameSubmit   = se::client_ents::kDefaultMaxSceneSubmit; // 512

// =========================================================================
// Main/Client-Thread Render Resource Cache (SE-Heap DObjs + XModel Cache)
// =========================================================================

struct ClientEntRenderEntry {
    alignas(16) DObj dobj{};
    alignas(16) std::uint8_t pose[0xEC]{};
    XAnimTree_s* tree = nullptr;
    XModel* boundModel = nullptr;
    std::uint32_t modelRevision = 0u;
    std::uint32_t animRevision = 0u;
    bool dobjCreated = false;
    int lastOutlineEntNum = -1;
};

std::mutex g_renderCacheMutex;
std::unordered_map<std::uint32_t, ClientEntRenderEntry> g_renderCache;
std::unordered_map<std::string, XModel*> g_xmodelCache;
std::unordered_map<std::string, std::uint16_t> g_tagAtomCache;
std::atomic<bool> g_hasRenderCacheEntries{false};

// Persistent non-stack lighting handles for R_AddXModelToScene (0x006B2A70),
// which stores arg4 as a raw pointer in sceneModel->cachedLightingHandle (+0x34)
// and dereferences it asynchronously on lighting worker threads during R_RenderScene.
alignas(64) std::uint16_t g_rigidLightingHandles[se::client_ents::kMaxClientEnts]{};
std::uint32_t g_rigidLightingEntityIds[se::client_ents::kMaxClientEnts]{};

std::mutex g_triggerEventMutex;
std::vector<se::client_ents::RadiusTriggerEvent> g_pendingTriggerEvents;
std::atomic<std::uint32_t> g_pendingTriggerCount{0u};
std::atomic<std::uint64_t> g_lastRenderTickMs{0u};

std::mutex g_navHooksMutex;
SeClientEntNavHooks g_navHooks{};
volatile long g_dobjAnimFaultCount = 0;

// =========================================================================
// Pure Utility & Safe SEH Helpers (POD-Only in __try Frames)
// =========================================================================

std::uint64_t NowSteadyMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool IsFiniteVec3(const float v[3]) {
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

bool TryReadFiniteNumArg(scriptInstance_t inst, unsigned int idx, float& outVal) {
    if (se::vm::GetNumParam(inst) <= idx) return false;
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

bool ReadOptionalFiniteNumArg(scriptInstance_t inst, unsigned int idx, float fallback, float& outVal) {
    if (se::vm::GetNumParam(inst) <= idx || se::vm::GetType(idx, inst) == se::vm::kVarUndefined) {
        outVal = fallback;
        return true;
    }
    return TryReadFiniteNumArg(inst, idx, outVal);
}

int ReadIntArg(scriptInstance_t inst, unsigned int idx, int fallback) {
    if (se::vm::GetNumParam(inst) <= idx) return fallback;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return SafeFloatToInt(se::vm::GetFloat(idx, inst), fallback);
    return fallback;
}

static int IsEntityInUseForAttachSeh(unsigned int entnum, int isClientInst) {
    if (entnum >= MAX_GENTITIES) return 0;
    __try {
        const bool svRunning = (com_sv_running != nullptr && com_sv_running->current.enabled);
        if (!isClientInst || svRunning) {
            const auto* gent = reinterpret_cast<const std::uint8_t*>(
                kGEntitiesBaseAddr + static_cast<std::size_t>(entnum) * kGEntityStride);
            return (gent[0xDDu] != 0u) ? 1 : 0;
        }
        const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(kClientConnStateAddr);
        if (connState == 10) {
            const auto* cgEnts = *reinterpret_cast<const std::uint8_t* const*>(kCgEntitiesPtrAddr);
            if (cgEnts) {
                const std::uint8_t* cent = cgEnts + static_cast<std::size_t>(entnum) * kCEntityStride;
                return ((cent[0x310u] & 2u) != 0u) ? 1 : 0;
            }
        }
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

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

static int FindLoadedXAnimsContainingSeh(const char* animName, void** outAnims, unsigned int* outIdx) {
    if (!animName || !animName[0] || !outAnims || !outIdx) return 0;
    __try {
        // First scan active client entities (cg_entities) for an engine-constructed XAnim_s tree
        const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(kClientConnStateAddr);
        if (connState == 10) {
            const auto* cgEnts = *reinterpret_cast<const std::uint8_t* const*>(kCgEntitiesPtrAddr);
            if (cgEnts) {
                for (int i = 0; i < MAX_GENTITIES; ++i) {
                    const std::uint8_t* cent = cgEnts + static_cast<std::size_t>(i) * kCEntityStride;
                    if ((cent[0x310u] & 2u) == 0u) continue;
                    void* tree = *reinterpret_cast<void* const*>(cent + 0x2BCu);
                    if (!tree) continue;
                    void* anims = kXAnimGetAnimsFromTree(tree);
                    if (!anims) continue;
                    if (FindAnimIndexInAnimsSeh(anims, animName, outIdx) != 0) {
                        *outAnims = anims;
                        return 1;
                    }
                }
            }
        }
        // Fallback: scan active server entities (g_entities)
        for (int i = 0; i < MAX_GENTITIES; ++i) {
            const auto* gent = reinterpret_cast<const std::uint8_t*>(
                kGEntitiesBaseAddr + static_cast<std::size_t>(i) * kGEntityStride);
            if (gent[0xDDu] == 0u) continue;
            void* tree = kG_GetEntAnimTreeSafe(reinterpret_cast<gentity_s*>(const_cast<std::uint8_t*>(gent)));
            if (!tree) continue;
            void* anims = kXAnimGetAnimsFromTree(tree);
            if (!anims) continue;
            if (FindAnimIndexInAnimsSeh(anims, animName, outIdx) != 0) {
                *outAnims = anims;
                return 1;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

static XModel* ResolveXModelSeh(const char* modelName) {
    if (!modelName || !modelName[0]) return nullptr;
    __try {
        XAssetHeader hdr = kDB_FindXAssetHeader(ASSET_TYPE_XMODEL, modelName, false, 0);
        return static_cast<XModel*>(hdr.data);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

static void DestroyRenderEntryResourcesSeh(ClientEntRenderEntry* entry) {
    if (!entry) return;
    __try {
        if (entry->dobjCreated) {
            kDObjFree(&entry->dobj);
            entry->dobjCreated = false;
        }
        if (entry->tree != nullptr) {
            kXAnimFreeTree(entry->tree, kMT_Free, 0);
            entry->tree = nullptr;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        entry->dobjCreated = false;
        entry->tree = nullptr;
    }
}

static int CreateAndSetupDObjSeh(ClientEntRenderEntry* entry,
                                 XModel* xmodel,
                                 unsigned int entnum,
                                 bool wantAnim,
                                 const char* animName,
                                 float animRate) {
    if (!entry || !xmodel || entnum >= kSceneEntNumMaxExcl) return 0;
    __try {
        XAnimTree_s* tree = nullptr;
        unsigned int animIdx = 0u;
        bool hasValidAnim = false;

        if (wantAnim && animName && animName[0] != '\0') {
            void* foundAnims = nullptr;
            if (FindLoadedXAnimsContainingSeh(animName, &foundAnims, &animIdx) != 0 && foundAnims != nullptr) {
                tree = kXAnimCreateTree(foundAnims, kXAnimAlloc_Client);
                if (tree != nullptr) {
                    hasValidAnim = true;
                }
            }
        }

        DObjModelRaw modelDesc{};
        modelDesc.model = xmodel;
        modelDesc.boneName = 0u;
        modelDesc.ignoreCollision = 0u;
        modelDesc.pad = 0u;

        std::memset(&entry->dobj, 0, sizeof(entry->dobj));
        std::memset(entry->pose, 0, sizeof(entry->pose));

        kDObjCreate(&modelDesc, 1u, tree, &entry->dobj,
                    static_cast<unsigned short>(entnum + 1u), 0, 0, 0);
        entry->tree = tree;
        entry->dobjCreated = true;

        if (hasValidAnim) {
            kXAnimSetGoalWeight(&entry->dobj, animIdx, 1.0f, 0.1f, animRate, 0u, 0u, 1, -1);
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        DestroyRenderEntryResourcesSeh(entry);
        return 0;
    }
}

static int UpdateDObjAnimSeh(DObj* dobj, float dtSec) {
    if (!dobj || !std::isfinite(dtSec) || dtSec <= 0.0f) return 1;
    __try {
        if (dobj->tree != nullptr) {
            kDObjUpdateClientInfo(dobj, dtSec, 0);
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        InterlockedIncrement(&g_dobjAnimFaultCount);
        return 0;
    }
}

static int TrySubmitXModelSeh(XModel* xmodel,
                              const float origin[3],
                              const float angles[3],
                              float scale,
                              std::uint16_t* ioLightingHandle) {
    if (!xmodel || !origin || !angles || !ioLightingHandle) return 0;
    __try {
        GfxScaledPlacement placement{};
        kAnglesToQuat(angles, placement.base.quat);
        placement.base.origin[0] = origin[0];
        placement.base.origin[1] = origin[1];
        placement.base.origin[2] = origin[2];
        placement.scale = scale;

        // renderFxFlags = 0 -> zero 256-slot GfxEntity allocation (gfxEntIndex = 0)
        kR_AddXModelToScene(xmodel, &placement, 0u, ioLightingHandle, 0.0f);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int TrySubmitDObjSeh(DObj* dobj,
                            std::uint8_t pose[0xEC],
                            unsigned int entnum,
                            const float origin[3],
                            const float angles[3],
                            float scale,
                            std::uint16_t lightingHandle) {
    if (!dobj || !pose || entnum < kSceneEntNumMin || entnum >= kSceneEntNumMaxExcl) return 0;
    __try {
        // cpose_t standalone init rule (wave14_ents_vm.json):
        // lightingHandle at +0x00, origin at +0x24, angles at +0x30, eType/eTypeUnion/skelWorkerMode = 0.
        std::memcpy(pose + 0x00u, &lightingHandle, sizeof(lightingHandle));
        pose[0x02u] = 0u;
        pose[0x03u] = 0u;
        std::memset(pose + 0x20u, 0, 4u);
        std::memcpy(pose + 0x24u, origin, sizeof(float) * 3u);
        std::memcpy(pose + 0x30u, angles, sizeof(float) * 3u);

        // renderFxFlags=0, materialTime=0, burnFraction=0, wetFraction=0, textureOverrideIndex=-1
        // guarantees gfxEntIndex = 0 (zero 256-slot GfxEntity consumption).
        const char res = kR_AddDObjToScene(
            dobj, pose, entnum, 0u, origin,
            0.0f, 0.0f, 0.0f, 0.0f,
            -1, -1, nullptr, nullptr,
            0.0f, scale);
        return (res != -1) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int TryReadSceneCapsAndCountsSeh(std::uint32_t* outModelCount,
                                        std::uint32_t* outModelLimit,
                                        std::uint32_t* outDObjCount,
                                        std::uint32_t* outDObjLimit,
                                        const std::uint16_t** outDObjIndex,
                                        const std::uint16_t** outModelIndex) {
    __try {
        const std::uint32_t modelCount = *reinterpret_cast<const volatile std::uint32_t*>(kSceneModelCountAddr);
        const std::uint32_t dobjCount  = *reinterpret_cast<const volatile std::uint32_t*>(kSceneDObjCountAddr);

        std::uint32_t modelLimit = static_cast<std::uint32_t>(kSceneModelHardCap);
        if (const dvar_s* dModel = *reinterpret_cast<const dvar_s* const*>(kRModelLimitDvarAddr)) {
            if (dModel->current.integer > 0) {
                modelLimit = (std::min)(modelLimit, static_cast<std::uint32_t>(dModel->current.integer));
            }
        }

        std::uint32_t dobjLimit = static_cast<std::uint32_t>(kSceneDObjHardCap);
        if (const dvar_s* dDObj = *reinterpret_cast<const dvar_s* const*>(kRDobjLimitDvarAddr)) {
            if (dDObj->current.integer > 0) {
                dobjLimit = (std::min)(dobjLimit, static_cast<std::uint32_t>(dDObj->current.integer));
            }
        }

        *outModelCount = modelCount;
        *outModelLimit = modelLimit;
        *outDObjCount = dobjCount;
        *outDObjLimit = dobjLimit;
        *outDObjIndex = *reinterpret_cast<const std::uint16_t* const*>(kSceneDObjIndexPtr);
        *outModelIndex = *reinterpret_cast<const std::uint16_t* const*>(kSceneModelIndexPtr);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int TryFindFreeSceneEntNumSeh(const std::uint16_t* sceneDObjIndex,
                                     const std::uint16_t* sceneModelIndex,
                                     std::uint32_t* ioCursor,
                                     std::uint32_t* outEntNum) {
    if (!sceneDObjIndex || !sceneModelIndex || !ioCursor || !outEntNum) return 0;
    __try {
        constexpr std::uint32_t kRange = kSceneEntNumMaxExcl - kSceneEntNumMin; // 512 (1024..1535)
        std::uint32_t start = (*ioCursor >= kSceneEntNumMin && *ioCursor < kSceneEntNumMaxExcl)
            ? (*ioCursor - kSceneEntNumMin)
            : 0u;
        for (std::uint32_t step = 0u; step < kRange; ++step) {
            const std::uint32_t candidate = kSceneEntNumMin + ((start + step) % kRange);
            if (sceneDObjIndex[candidate] == kSceneIndexEmpty &&
                sceneModelIndex[candidate] == kSceneIndexEmpty) {
                *outEntNum = candidate;
                *ioCursor = kSceneEntNumMin + ((start + step + 1u) % kRange);
                return 1;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

static int TryResolveServerEntTagTransformSeh(std::uint32_t entNum,
                                              std::uint16_t tagAtom,
                                              int hasTag,
                                              float outOrigin[3],
                                              float outAxis[3][3]) {
    if (entNum >= MAX_GENTITIES || !outOrigin || !outAxis) return 0;
    __try {
        const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(kClientConnStateAddr);
        if (connState == 10) {
            void* pose = kCG_GetPose(0, static_cast<int>(entNum));
            if (hasTag && tagAtom != 0u && pose != nullptr) {
                DObj* dobj = kCom_GetClientDObj(static_cast<int>(entNum), 0);
                if (dobj != nullptr) {
                    if (kCG_DObjGetWorldTagMat(pose, dobj, static_cast<unsigned int>(tagAtom), outAxis, outOrigin) != 0 &&
                        IsFiniteVec3(outOrigin)) {
                        return 1;
                    }
                    float tagPos[3]{0.0f, 0.0f, 0.0f};
                    if (kCG_DObjGetWorldTagPos(pose, dobj, static_cast<unsigned int>(tagAtom), tagPos) != 0 &&
                        IsFiniteVec3(tagPos)) {
                        outOrigin[0] = tagPos[0];
                        outOrigin[1] = tagPos[1];
                        outOrigin[2] = tagPos[2];
                        const auto* poseBytes = reinterpret_cast<const std::uint8_t*>(pose);
                        const auto* poseAng = reinterpret_cast<const float*>(poseBytes + 0x30u);
                        if (IsFiniteVec3(poseAng)) {
                            se::client_ents::AnglesToAxis(poseAng, outAxis);
                        } else {
                            const float zeroAng[3]{0.0f, 0.0f, 0.0f};
                            se::client_ents::AnglesToAxis(zeroAng, outAxis);
                        }
                        return 1;
                    }
                }
            }
            const auto* cgEnts = *reinterpret_cast<const std::uint8_t* const*>(kCgEntitiesPtrAddr);
            if (cgEnts) {
                const std::uint8_t* cent = cgEnts + static_cast<std::size_t>(entNum) * kCEntityStride;
                if ((cent[0x310u] & 2u) != 0u) {
                    const auto* org = reinterpret_cast<const float*>(cent + 0x24u);
                    const auto* ang = reinterpret_cast<const float*>(cent + 0x30u);
                    if (IsFiniteVec3(org) && IsFiniteVec3(ang)) {
                        outOrigin[0] = org[0];
                        outOrigin[1] = org[1];
                        outOrigin[2] = org[2];
                        se::client_ents::AnglesToAxis(ang, outAxis);
                        return 1;
                    }
                }
            }
        }

        // Server g_entities fallback (0x01A796F8, stride 0x34C, r_currentOrigin +0x11C, r_currentAngles +0x128)
        const auto* gent = reinterpret_cast<const std::uint8_t*>(
            kGEntitiesBaseAddr + static_cast<std::size_t>(entNum) * kGEntityStride);
        if (gent[0xDDu] != 0u) {
            const auto* org = reinterpret_cast<const float*>(gent + 0x11Cu);
            const auto* ang = reinterpret_cast<const float*>(gent + 0x128u);
            if (IsFiniteVec3(org) && IsFiniteVec3(ang)) {
                outOrigin[0] = org[0];
                outOrigin[1] = org[1];
                outOrigin[2] = org[2];
                se::client_ents::AnglesToAxis(ang, outAxis);
                return 1;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

static int TryReadPlayerOriginSeh(float outOrigin[3]) {
    if (!outOrigin) return 0;
    __try {
        const auto* gent0 = reinterpret_cast<const std::uint8_t*>(kGEntitiesBaseAddr);
        if (gent0[0xDDu] != 0u) {
            const auto* org = reinterpret_cast<const float*>(gent0 + 0x11Cu);
            if (IsFiniteVec3(org)) {
                outOrigin[0] = org[0];
                outOrigin[1] = org[1];
                outOrigin[2] = org[2];
                return 1;
            }
        }
        const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(kClientConnStateAddr);
        if (connState == 10) {
            const auto* cgEnts = *reinterpret_cast<const std::uint8_t* const*>(kCgEntitiesPtrAddr);
            if (cgEnts && (cgEnts[0x310u] & 2u) != 0u) {
                const auto* org = reinterpret_cast<const float*>(cgEnts + 0x24u);
                if (IsFiniteVec3(org)) {
                    outOrigin[0] = org[0];
                    outOrigin[1] = org[1];
                    outOrigin[2] = org[2];
                    return 1;
                }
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
        std::lock_guard<std::mutex> lock(g_renderCacheMutex);
        const auto it = g_tagAtomCache.find(tagName);
        if (it != g_tagAtomCache.end()) {
            return it->second;
        }
    }
    const unsigned int raw = kSL_FindLowercaseString(tagName, 0);
    if (raw != 0u && raw <= 0xFFFFu) {
        const auto atom = static_cast<std::uint16_t>(raw);
        std::lock_guard<std::mutex> lock(g_renderCacheMutex);
        if (g_tagAtomCache.size() < 512u) {
            g_tagAtomCache.emplace(tagName, atom);
        }
        return atom;
    }
    return 0u;
}

bool ResolveServerParentCallback(std::uint32_t serverEntNum,
                                 const char* tagName,
                                 float outOrigin[3],
                                 float outAxis[3][3],
                                 void* /*userData*/) {
    const bool hasTag = (tagName != nullptr && tagName[0] != '\0' && _stricmp(tagName, "tag_origin") != 0);
    const std::uint16_t tagAtom = hasTag ? ResolveTagAtomCached(tagName) : 0u;
    return TryResolveServerEntTagTransformSeh(serverEntNum, tagAtom, hasTag ? 1 : 0, outOrigin, outAxis) != 0;
}

XModel* GetCachedXModel(const std::string& modelName) {
    if (modelName.empty()) return nullptr;
    {
        std::lock_guard<std::mutex> lock(g_renderCacheMutex);
        const auto it = g_xmodelCache.find(modelName);
        if (it != g_xmodelCache.end()) {
            return it->second;
        }
    }
    XModel* resolved = ResolveXModelSeh(modelName.c_str());
    if (resolved != nullptr) {
        std::lock_guard<std::mutex> lock(g_renderCacheMutex);
        if (g_xmodelCache.size() < 1024u) {
            g_xmodelCache.emplace(modelName, resolved);
        }
    }
    return resolved;
}

void QueueTriggerEvents(const std::vector<se::client_ents::RadiusTriggerEvent>& events) {
    if (events.empty()) return;
    std::lock_guard<std::mutex> lock(g_triggerEventMutex);
    for (const auto& ev : events) {
        if (g_pendingTriggerEvents.size() < 512u) {
            g_pendingTriggerEvents.push_back(ev);
        }
    }
    g_pendingTriggerCount.store(static_cast<std::uint32_t>(g_pendingTriggerEvents.size()),
                                std::memory_order_release);
}

void FreeAllRenderCacheResources() {
    std::lock_guard<std::mutex> lock(g_renderCacheMutex);
    for (auto& kv : g_renderCache) {
        if (kv.second.lastOutlineEntNum >= 0) {
            SE_RenderClearEntityOutline(kv.second.lastOutlineEntNum);
            kv.second.lastOutlineEntNum = -1;
        }
        DestroyRenderEntryResourcesSeh(&kv.second);
    }
    g_renderCache.clear();
    g_xmodelCache.clear();
    g_tagAtomCache.clear();
    std::memset(g_rigidLightingHandles, 0, sizeof(g_rigidLightingHandles));
    std::memset(g_rigidLightingEntityIds, 0, sizeof(g_rigidLightingEntityIds));
    g_hasRenderCacheEntries.store(false, std::memory_order_release);
}

void PruneStaleRenderCacheEntries() {
    if (!g_hasRenderCacheEntries.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(g_renderCacheMutex);
    for (auto it = g_renderCache.begin(); it != g_renderCache.end(); ) {
        if (!se::client_ents::IsValidId(it->first)) {
            if (it->second.lastOutlineEntNum >= 0) {
                SE_RenderClearEntityOutline(it->second.lastOutlineEntNum);
                it->second.lastOutlineEntNum = -1;
            }
            DestroyRenderEntryResourcesSeh(&it->second);
            it = g_renderCache.erase(it);
        } else {
            ++it;
        }
    }
    g_hasRenderCacheEntries.store(!g_renderCache.empty(), std::memory_order_release);
}

// =========================================================================
// GSC & CSC Builtins (14 Functions, Server + Client Domains)
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntSpawn() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    const int nameType = (argc >= 1u) ? se::vm::GetType(0, Inst) : se::vm::kVarUndefined;
    if (argc < 2u ||
        (nameType != se::vm::kVarString && nameType != se::vm::kVarIString) ||
        se::vm::GetType(1, Inst) != se::vm::kVarVector) {
        se::vm::AddInt(0, Inst);
        return;
    }

    const char* modelName = se::vm::GetString(0, Inst);
    float origin[3]{0.0f, 0.0f, 0.0f};
    se::vm::GetVector(1, origin, Inst);
    if (!IsFiniteVec3(origin)) {
        se::vm::AddInt(0, Inst);
        return;
    }

    float angles[3]{0.0f, 0.0f, 0.0f};
    const float* anglesPtr = nullptr;
    if (argc >= 3u && se::vm::GetType(2, Inst) == se::vm::kVarVector) {
        se::vm::GetVector(2, angles, Inst);
        if (!IsFiniteVec3(angles)) {
            se::vm::AddInt(0, Inst);
            return;
        }
        anglesPtr = angles;
    }

    const std::uint32_t id = se::client_ents::Spawn(modelName ? modelName : "", origin, anglesPtr);
    se::vm::AddInt(static_cast<int>(id), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntDelete() {
    if (se::vm::GetNumParam(Inst) < 1u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int rawId = ReadIntArg(Inst, 0, 0);
    const bool ok = (rawId > 0) && se::client_ents::Delete(static_cast<std::uint32_t>(rawId));
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntDeleteAll() {
    se::client_ents::DeleteAll();
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntSetModel() {
    if (se::vm::GetNumParam(Inst) < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int nameType = se::vm::GetType(1, Inst);
    if (nameType != se::vm::kVarString && nameType != se::vm::kVarIString) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int rawId = ReadIntArg(Inst, 0, 0);
    const char* modelName = se::vm::GetString(1, Inst);
    const bool ok = (rawId > 0 && modelName != nullptr) &&
                    se::client_ents::SetModel(static_cast<std::uint32_t>(rawId), modelName);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntSetOrigin() {
    if (se::vm::GetNumParam(Inst) < 2u || se::vm::GetType(1, Inst) != se::vm::kVarVector) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int rawId = ReadIntArg(Inst, 0, 0);
    float origin[3]{0.0f, 0.0f, 0.0f};
    se::vm::GetVector(1, origin, Inst);
    const bool ok = (rawId > 0 && IsFiniteVec3(origin)) &&
                    se::client_ents::SetOrigin(static_cast<std::uint32_t>(rawId), origin);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntSetAngles() {
    if (se::vm::GetNumParam(Inst) < 2u || se::vm::GetType(1, Inst) != se::vm::kVarVector) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int rawId = ReadIntArg(Inst, 0, 0);
    float angles[3]{0.0f, 0.0f, 0.0f};
    se::vm::GetVector(1, angles, Inst);
    const bool ok = (rawId > 0 && IsFiniteVec3(angles)) &&
                    se::client_ents::SetAngles(static_cast<std::uint32_t>(rawId), angles);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntSetScale() {
    if (se::vm::GetNumParam(Inst) < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int rawId = ReadIntArg(Inst, 0, 0);
    float scale = 1.0f;
    if (rawId <= 0 || !TryReadFiniteNumArg(Inst, 1, scale)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const bool ok = se::client_ents::SetScale(static_cast<std::uint32_t>(rawId), scale);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntMoveTo() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 3u || se::vm::GetType(1, Inst) != se::vm::kVarVector) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int rawId = ReadIntArg(Inst, 0, 0);
    float dest[3]{0.0f, 0.0f, 0.0f};
    se::vm::GetVector(1, dest, Inst);
    float timeSec = 0.0f;
    float accelSec = 0.0f;
    float decelSec = 0.0f;
    if (rawId <= 0 || !IsFiniteVec3(dest) ||
        !TryReadFiniteNumArg(Inst, 2, timeSec) ||
        !ReadOptionalFiniteNumArg(Inst, 3, 0.0f, accelSec) ||
        !ReadOptionalFiniteNumArg(Inst, 4, 0.0f, decelSec)) {
        se::vm::AddBool(false, Inst);
        return;
    }

    const bool ok = se::client_ents::MoveTo(static_cast<std::uint32_t>(rawId), dest, timeSec, accelSec, decelSec);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntRotateTo() {
    if (se::vm::GetNumParam(Inst) < 3u || se::vm::GetType(1, Inst) != se::vm::kVarVector) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int rawId = ReadIntArg(Inst, 0, 0);
    float angles[3]{0.0f, 0.0f, 0.0f};
    se::vm::GetVector(1, angles, Inst);
    float timeSec = 0.0f;
    if (rawId <= 0 || !IsFiniteVec3(angles) || !TryReadFiniteNumArg(Inst, 2, timeSec)) {
        se::vm::AddBool(false, Inst);
        return;
    }

    const bool ok = se::client_ents::RotateTo(static_cast<std::uint32_t>(rawId), angles, timeSec);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntAttach() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int rawId = ReadIntArg(Inst, 0, 0);
    if (rawId <= 0) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const auto id = static_cast<std::uint32_t>(rawId);

    const int parentTypeVar = se::vm::GetType(1, Inst);
    if (parentTypeVar == se::vm::kVarUndefined) {
        se::vm::AddBool(se::client_ents::Detach(id), Inst);
        return;
    }

    se::client_ents::AttachParentType pType = se::client_ents::AttachParentType::None;
    std::uint32_t pId = 0u;

    if (parentTypeVar == se::vm::kVarPointer) {
        const unsigned int objId = se::vm::GetObject(1, Inst);
        if (se::vm::GetObjectType(Inst, objId) != se::vm::kObjTypeEntity) {
            se::vm::AddBool(false, Inst);
            return;
        }
        const scr_entref_t entref = se::vm::GetEntityRef(1, Inst);
        if (entref.classnum == 0u && entref.entnum < MAX_GENTITIES &&
            IsEntityInUseForAttachSeh(entref.entnum, (Inst == SCRIPTINSTANCE_CLIENT) ? 1 : 0) != 0) {
            pType = se::client_ents::AttachParentType::ServerEnt;
            pId = static_cast<std::uint32_t>(entref.entnum);
        } else {
            se::vm::AddBool(false, Inst);
            return;
        }
    } else if (parentTypeVar == se::vm::kVarInteger || parentTypeVar == se::vm::kVarFloat) {
        const int rawParent = ReadIntArg(Inst, 1, 0);
        if (rawParent == 0) {
            se::vm::AddBool(se::client_ents::Detach(id), Inst);
            return;
        }
        if (rawParent > 0 && se::client_ents::IsValidId(static_cast<std::uint32_t>(rawParent))) {
            pType = se::client_ents::AttachParentType::ClientEnt;
            pId = static_cast<std::uint32_t>(rawParent);
        } else if (rawParent >= 0 && rawParent < MAX_GENTITIES) {
            pType = se::client_ents::AttachParentType::ServerEnt;
            pId = static_cast<std::uint32_t>(rawParent);
        } else {
            se::vm::AddBool(false, Inst);
            return;
        }
    } else {
        se::vm::AddBool(false, Inst);
        return;
    }

    const char* tagName = "";
    if (argc >= 3u) {
        const int tagType = se::vm::GetType(2, Inst);
        if (tagType == se::vm::kVarString || tagType == se::vm::kVarIString) {
            const char* s = se::vm::GetString(2, Inst);
            if (s) tagName = s;
        }
    }

    float offset[3]{0.0f, 0.0f, 0.0f};
    const float* offsetPtr = nullptr;
    if (argc >= 4u && se::vm::GetType(3, Inst) == se::vm::kVarVector) {
        se::vm::GetVector(3, offset, Inst);
        if (!IsFiniteVec3(offset)) {
            se::vm::AddBool(false, Inst);
            return;
        }
        offsetPtr = offset;
    }

    float angleOffset[3]{0.0f, 0.0f, 0.0f};
    const float* angleOffsetPtr = nullptr;
    if (argc >= 5u && se::vm::GetType(4, Inst) == se::vm::kVarVector) {
        se::vm::GetVector(4, angleOffset, Inst);
        if (!IsFiniteVec3(angleOffset)) {
            se::vm::AddBool(false, Inst);
            return;
        }
        angleOffsetPtr = angleOffset;
    }

    const bool ok = se::client_ents::Attach(id, pType, pId, tagName, offsetPtr, angleOffsetPtr);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntPlayAnim() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int rawId = ReadIntArg(Inst, 0, 0);
    if (rawId <= 0) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const auto id = static_cast<std::uint32_t>(rawId);

    const int animType = se::vm::GetType(1, Inst);
    if (animType == se::vm::kVarUndefined) {
        se::vm::AddBool(se::client_ents::StopAnim(id), Inst);
        return;
    }
    if (animType != se::vm::kVarString && animType != se::vm::kVarIString) {
        se::vm::AddBool(false, Inst);
        return;
    }

    const char* animName = se::vm::GetString(1, Inst);
    float rate = 1.0f;
    if (!ReadOptionalFiniteNumArg(Inst, 2, 1.0f, rate)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const bool loop = (argc >= 4u) ? (ReadIntArg(Inst, 3, 1) != 0) : true;

    const bool ok = se::client_ents::PlayAnim(id, animName ? animName : "", rate, loop);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntSetOutline() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int rawId = ReadIntArg(Inst, 0, 0);
    if (rawId <= 0) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const auto id = static_cast<std::uint32_t>(rawId);

    const int colType = se::vm::GetType(1, Inst);
    if (colType == se::vm::kVarUndefined ||
        (colType == se::vm::kVarInteger && se::vm::GetInt(1, Inst) == 0)) {
        se::vm::AddBool(se::client_ents::ClearOutline(id), Inst);
        return;
    }
    if (colType != se::vm::kVarVector) {
        se::vm::AddBool(false, Inst);
        return;
    }

    float rgb[3]{1.0f, 1.0f, 1.0f};
    se::vm::GetVector(1, rgb, Inst);
    float alpha = 1.0f;
    float width = 1.0f;
    if (!IsFiniteVec3(rgb) ||
        !ReadOptionalFiniteNumArg(Inst, 2, 1.0f, alpha) ||
        !ReadOptionalFiniteNumArg(Inst, 3, 1.0f, width)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const bool throughWalls = (argc >= 5u) ? (ReadIntArg(Inst, 4, 1) != 0) : true;

    const bool ok = se::client_ents::SetOutline(id, rgb, alpha, width, throughWalls);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntSetRadiusTrigger() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 2u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int rawId = ReadIntArg(Inst, 0, 0);
    if (rawId <= 0) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const auto id = static_cast<std::uint32_t>(rawId);

    float radius = 0.0f;
    if (!TryReadFiniteNumArg(Inst, 1, radius)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    if (radius <= 0.0f || argc < 3u || se::vm::GetType(2, Inst) == se::vm::kVarUndefined) {
        se::vm::AddBool(se::client_ents::ClearRadiusTrigger(id), Inst);
        return;
    }
    if (se::vm::GetType(2, Inst) != se::vm::kVarFunction) {
        se::vm::AddBool(false, Inst);
        return;
    }

    const unsigned int funcHandle = se::vm::GetFunc(2, Inst);
    const bool ok = se::client_ents::SetRadiusTrigger(
        id, radius, static_cast<std::uint32_t>(funcHandle), static_cast<std::uint8_t>(Inst));
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClientEntGetCount() {
    se::vm::AddInt(static_cast<int>(se::client_ents::GetActiveCount()), Inst);
}

// =========================================================================
// C11 Plugin SDK Implementation (LmseClientEntsApi)
// =========================================================================

uint32_t LMSE_CALL Api_Spawn(const char* modelName, const float origin[3], const float angles[3]) {
    if (!modelName || !origin) return 0u;
    return se::client_ents::Spawn(modelName, origin, angles);
}

int LMSE_CALL Api_Delete(uint32_t id) {
    return se::client_ents::Delete(id) ? 1 : 0;
}

int LMSE_CALL Api_DeleteAll(void) {
    se::client_ents::DeleteAll();
    return 1;
}

int LMSE_CALL Api_SetModel(uint32_t id, const char* modelName) {
    if (!modelName) return 0;
    return se::client_ents::SetModel(id, modelName) ? 1 : 0;
}

int LMSE_CALL Api_SetOrigin(uint32_t id, const float origin[3]) {
    return se::client_ents::SetOrigin(id, origin) ? 1 : 0;
}

int LMSE_CALL Api_SetAngles(uint32_t id, const float angles[3]) {
    return se::client_ents::SetAngles(id, angles) ? 1 : 0;
}

int LMSE_CALL Api_SetScale(uint32_t id, float scale) {
    return se::client_ents::SetScale(id, scale) ? 1 : 0;
}

int LMSE_CALL Api_MoveTo(uint32_t id, const float dest[3], float timeSec, float accelSec, float decelSec) {
    return se::client_ents::MoveTo(id, dest, timeSec, accelSec, decelSec) ? 1 : 0;
}

int LMSE_CALL Api_RotateTo(uint32_t id, const float angles[3], float timeSec) {
    return se::client_ents::RotateTo(id, angles, timeSec) ? 1 : 0;
}

int LMSE_CALL Api_PlayAnim(uint32_t id, const char* animName, float rate, int loop) {
    if (!animName) {
        return se::client_ents::StopAnim(id) ? 1 : 0;
    }
    return se::client_ents::PlayAnim(id, animName, rate, loop != 0) ? 1 : 0;
}

int LMSE_CALL Api_SetOutline(uint32_t id, const float rgb[3], float alpha, float width, int throughWalls) {
    if (!rgb || alpha <= 0.0f) {
        return se::client_ents::ClearOutline(id) ? 1 : 0;
    }
    return se::client_ents::SetOutline(id, rgb, alpha, width, throughWalls != 0) ? 1 : 0;
}

uint32_t LMSE_CALL Api_GetCount(void) {
    return se::client_ents::GetActiveCount();
}

int LMSE_CALL Api_NavBuildBoxGrid(const float mins[3], const float maxs[3], float cellSize) {
    SeClientEntNavHooks hooks{};
    {
        std::lock_guard<std::mutex> lock(g_navHooksMutex);
        hooks = g_navHooks;
    }
    return hooks.navBuildBoxGrid ? hooks.navBuildBoxGrid(mins, maxs, cellSize) : 0;
}

uint32_t LMSE_CALL Api_NavAddObstacle(const float center[3], const float halfExtents[3]) {
    SeClientEntNavHooks hooks{};
    {
        std::lock_guard<std::mutex> lock(g_navHooksMutex);
        hooks = g_navHooks;
    }
    return hooks.navAddObstacle ? hooks.navAddObstacle(center, halfExtents) : 0u;
}

int LMSE_CALL Api_NavRemoveObstacle(uint32_t obstacleId) {
    SeClientEntNavHooks hooks{};
    {
        std::lock_guard<std::mutex> lock(g_navHooksMutex);
        hooks = g_navHooks;
    }
    return hooks.navRemoveObstacle ? hooks.navRemoveObstacle(obstacleId) : 0;
}

int LMSE_CALL Api_NavFindPath(const float start[3], const float goal[3],
                              float* outWaypointsXYZ, uint32_t maxWaypoints, uint32_t* outCount) {
    SeClientEntNavHooks hooks{};
    {
        std::lock_guard<std::mutex> lock(g_navHooksMutex);
        hooks = g_navHooks;
    }
    if (hooks.navFindPath) {
        return hooks.navFindPath(start, goal, outWaypointsXYZ, maxWaypoints, outCount);
    }
    if (outCount) *outCount = 0u;
    return 0;
}

uint32_t LMSE_CALL Api_SpatialQueryRadius(const float center[3], float radius,
                                          uint32_t* outEntityIds, uint32_t maxResults) {
    return se::client_ents::QueryRadius(center, radius, outEntityIds, maxResults);
}

const LmseClientEntsApi g_clientEntsApi = {
    static_cast<uint32_t>(sizeof(LmseClientEntsApi)),
    &Api_Spawn,
    &Api_Delete,
    &Api_DeleteAll,
    &Api_SetModel,
    &Api_SetOrigin,
    &Api_SetAngles,
    &Api_SetScale,
    &Api_MoveTo,
    &Api_RotateTo,
    &Api_PlayAnim,
    &Api_SetOutline,
    &Api_GetCount,
    &Api_NavBuildBoxGrid,
    &Api_NavAddObstacle,
    &Api_NavRemoveObstacle,
    &Api_NavFindPath,
    &Api_SpatialQueryRadius,
};

} // namespace

// =========================================================================
// Public Bridge Entry Points
// =========================================================================

void SE_RegisterClientEntBuiltins() {
    using namespace se::script_reg;

    RegisterFeature("client_ents");

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        RegisterOrUpdate(Domain::ServerFunc, name, srvFn);
        RegisterOrUpdate(Domain::ClientFunc, name, cliFn);
    };

    regBoth("se_cliententspawn",
            (void*)&Builtin_SE_ClientEntSpawn<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntSpawn<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententdelete",
            (void*)&Builtin_SE_ClientEntDelete<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntDelete<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententdeleteall",
            (void*)&Builtin_SE_ClientEntDeleteAll<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntDeleteAll<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententsetmodel",
            (void*)&Builtin_SE_ClientEntSetModel<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntSetModel<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententsetorigin",
            (void*)&Builtin_SE_ClientEntSetOrigin<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntSetOrigin<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententsetangles",
            (void*)&Builtin_SE_ClientEntSetAngles<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntSetAngles<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententsetscale",
            (void*)&Builtin_SE_ClientEntSetScale<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntSetScale<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententmoveto",
            (void*)&Builtin_SE_ClientEntMoveTo<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntMoveTo<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententrotateto",
            (void*)&Builtin_SE_ClientEntRotateTo<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntRotateTo<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententattach",
            (void*)&Builtin_SE_ClientEntAttach<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntAttach<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententplayanim",
            (void*)&Builtin_SE_ClientEntPlayAnim<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntPlayAnim<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententsetoutline",
            (void*)&Builtin_SE_ClientEntSetOutline<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntSetOutline<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententsetradiustrigger",
            (void*)&Builtin_SE_ClientEntSetRadiusTrigger<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntSetRadiusTrigger<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cliententgetcount",
            (void*)&Builtin_SE_ClientEntGetCount<SCRIPTINSTANCE_SERVER>,
            (void*)&Builtin_SE_ClientEntGetCount<SCRIPTINSTANCE_CLIENT>);

    se::log::Info("client_ents", "registered 14 GSC/CSC client entity builtins (capacity=%u)",
                  static_cast<unsigned int>(se::client_ents::kMaxClientEnts));
}

void SE_ClientEntsSubmitToScene(const float viewOrigin[3], float dtSec) {
    // Lock-free atomic fast-path: zero overhead on vanilla/legacy mods
    if (!se::client_ents::HasActiveEntities()) {
        if (g_hasRenderCacheEntries.load(std::memory_order_acquire)) {
            FreeAllRenderCacheResources();
        }
        return;
    }

    const float clampedDt = (std::isfinite(dtSec) && dtSec > 0.0f)
        ? (std::min)(dtSec, 0.25f)
        : 0.0f;

    float playerOrg[3]{0.0f, 0.0f, 0.0f};
    const float* triggerOrigin = nullptr;
    if (TryReadPlayerOriginSeh(playerOrg) != 0) {
        triggerOrigin = playerOrg;
    } else if (IsFiniteVec3(viewOrigin)) {
        triggerOrigin = viewOrigin;
    }

    // 1. Advance transforms, attach parents, animation timers, and radius trigger edges
    std::vector<se::client_ents::RadiusTriggerEvent> events;
    se::client_ents::Tick(clampedDt, triggerOrigin, events, &ResolveServerParentCallback, nullptr);
    g_lastRenderTickMs.store(NowSteadyMs(), std::memory_order_release);
    if (!events.empty()) {
        QueueTriggerEvents(events);
    }

    // 2. Prune DObj/XAnimTree entries for any deleted client entities
    PruneStaleRenderCacheEntries();

    // 3. Read current retail sceneModel/sceneDObj counts and caps safely
    std::uint32_t sceneModelCount = 0u;
    std::uint32_t sceneModelLimit = 0u;
    std::uint32_t sceneDObjCount = 0u;
    std::uint32_t sceneDObjLimit = 0u;
    const std::uint16_t* sceneDObjIndex = nullptr;
    const std::uint16_t* sceneModelIndex = nullptr;
    if (TryReadSceneCapsAndCountsSeh(&sceneModelCount, &sceneModelLimit,
                                     &sceneDObjCount, &sceneDObjLimit,
                                     &sceneDObjIndex, &sceneModelIndex) == 0) {
        return;
    }

    const std::uint32_t safeModelCap = (sceneModelLimit > kSceneSafetyHeadroom)
        ? (sceneModelLimit - static_cast<std::uint32_t>(kSceneSafetyHeadroom))
        : 0u;
    const std::uint32_t safeDObjCap = (sceneDObjLimit > kSceneSafetyHeadroom)
        ? (sceneDObjLimit - static_cast<std::uint32_t>(kSceneSafetyHeadroom))
        : 0u;

    std::uint32_t modelBudget = (sceneModelCount < safeModelCap) ? (safeModelCap - sceneModelCount) : 0u;
    std::uint32_t dobjBudget  = (sceneDObjCount < safeDObjCap)   ? (safeDObjCap - sceneDObjCount)   : 0u;
    if (modelBudget == 0u && dobjBudget == 0u) {
        return;
    }

    // 4. Select up to kMaxPerFrameSubmit (512) nearest active entities
    const std::size_t submitCap = (std::min)(
        kMaxPerFrameSubmit,
        static_cast<std::size_t>(modelBudget + dobjBudget));

    std::vector<se::client_ents::RenderSubmitItem> batch;
    se::client_ents::SnapshotBatchForRender(viewOrigin, submitCap, batch);
    if (batch.empty()) {
        return;
    }

    // 5. Submit rigid props via R_AddXModelToScene (0x006B2A70) and animated/outlined via R_AddDObjToScene (0x006BFDF0)
    std::uint32_t entNumCursor = kSceneEntNumMin;
    for (const auto& item : batch) {
        XModel* xmodel = GetCachedXModel(item.modelName);
        if (!xmodel) continue;

        if (!item.NeedsDObjPath()) {
            if (modelBudget == 0u) continue;
            const std::size_t slotIdx = static_cast<std::size_t>(item.id & se::client_ents::kSlotIndexMask);
            if (g_rigidLightingEntityIds[slotIdx] != item.id) {
                g_rigidLightingEntityIds[slotIdx] = item.id;
                g_rigidLightingHandles[slotIdx] = 0u;
            }
            if (TrySubmitXModelSeh(xmodel, item.origin, item.angles, item.scale, &g_rigidLightingHandles[slotIdx]) != 0) {
                --modelBudget;
            }
            continue;
        }

        // Animated or outlined path: SE-heap DObj + free entnum in 1024..1535
        if (dobjBudget == 0u) continue;
        std::uint32_t freeEntNum = 0u;
        if (TryFindFreeSceneEntNumSeh(sceneDObjIndex, sceneModelIndex, &entNumCursor, &freeEntNum) == 0) {
            continue;
        }

        std::lock_guard<std::mutex> lock(g_renderCacheMutex);
        ClientEntRenderEntry& entry = g_renderCache[item.id];
        g_hasRenderCacheEntries.store(true, std::memory_order_release);

        const bool needsRebuild = !entry.dobjCreated ||
                                  entry.boundModel != xmodel ||
                                  entry.modelRevision != item.modelRevision ||
                                  entry.animRevision != item.animRevision;
        if (needsRebuild) {
            DestroyRenderEntryResourcesSeh(&entry);
            if (CreateAndSetupDObjSeh(&entry, xmodel, freeEntNum,
                                      item.animPlaying, item.animName.c_str(), item.animRate) == 0) {
                continue;
            }
            entry.boundModel = xmodel;
            entry.modelRevision = item.modelRevision;
            entry.animRevision = item.animRevision;
        }

        if (item.animPlaying && clampedDt > 0.0f) {
            if (UpdateDObjAnimSeh(&entry.dobj, clampedDt) == 0) {
                const long faults = InterlockedCompareExchange(&g_dobjAnimFaultCount, 0, 0);
                if (faults == 1 || (faults & 0xFF) == 0) {
                    se::log::Warn("client_ents", "DObjUpdateClientInfo SEH fault on id=%u (total_faults=%ld)",
                                  item.id, faults);
                }
            }
        }

        if (item.outline.enabled) {
            if (entry.lastOutlineEntNum >= 0 && entry.lastOutlineEntNum != static_cast<int>(freeEntNum)) {
                SE_RenderClearEntityOutline(entry.lastOutlineEntNum);
            }
            SE_RenderSetEntityOutline(static_cast<int>(freeEntNum),
                                      item.outline.rgb[0], item.outline.rgb[1], item.outline.rgb[2],
                                      item.outline.alpha, item.outline.width, item.outline.throughWalls);
            entry.lastOutlineEntNum = static_cast<int>(freeEntNum);
        } else if (entry.lastOutlineEntNum >= 0) {
            SE_RenderClearEntityOutline(entry.lastOutlineEntNum);
            entry.lastOutlineEntNum = -1;
        }

        if (TrySubmitDObjSeh(&entry.dobj, entry.pose, freeEntNum,
                             item.origin, item.angles, item.scale,
                             item.cachedLightingHandle) != 0) {
            --dobjBudget;
        }
    }
}

void SE_ClientEntsTickServer(float dtSec) {
    const bool hasEnts = se::client_ents::HasActiveEntities();
    const bool hasPending = (g_pendingTriggerCount.load(std::memory_order_acquire) != 0u);
    if (!hasEnts && !hasPending) {
        return;
    }

    // Fallback tick if client renderer has not ticked within the last 50ms (e.g. headless/server tick)
    if (hasEnts) {
        const std::uint64_t nowMs = NowSteadyMs();
        const std::uint64_t lastMs = g_lastRenderTickMs.load(std::memory_order_acquire);
        if (lastMs == 0u || (nowMs > lastMs && (nowMs - lastMs) >= 50u)) {
            const float clampedDt = (std::isfinite(dtSec) && dtSec > 0.0f)
                ? (std::min)(dtSec, 0.25f)
                : 0.0f;
            float playerOrg[3]{0.0f, 0.0f, 0.0f};
            const float* playerPtr = (TryReadPlayerOriginSeh(playerOrg) != 0) ? playerOrg : nullptr;
            std::vector<se::client_ents::RadiusTriggerEvent> events;
            se::client_ents::Tick(clampedDt, playerPtr, events, &ResolveServerParentCallback, nullptr);
            if (!events.empty()) {
                QueueTriggerEvents(events);
            }
        }
    }

    if (g_pendingTriggerCount.load(std::memory_order_acquire) == 0u) {
        return;
    }

    std::vector<se::client_ents::RadiusTriggerEvent> toDispatch;
    {
        std::lock_guard<std::mutex> lock(g_triggerEventMutex);
        toDispatch.swap(g_pendingTriggerEvents);
        g_pendingTriggerCount.store(0u, std::memory_order_release);
    }

    for (const auto& ev : toDispatch) {
        const auto inst = static_cast<scriptInstance_t>(ev.scriptInstance);
        if ((inst != SCRIPTINSTANCE_SERVER && inst != SCRIPTINSTANCE_CLIENT) ||
            !se::vm::IsVmActive(inst) || ev.callbackId == 0u) {
            continue;
        }

        std::vector<se::vm::SavedValue> args;
        args.reserve(3);
        args.push_back(se::vm::MakeIntValue(static_cast<int>(ev.entityId)));
        args.push_back(se::vm::MakeIntValue(ev.entered ? 1 : 0));
        args.push_back(se::vm::MakeFloatValue(ev.distance));

        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(inst, ev.callbackId, args, ret);
        se::vm::ReleaseSavedValue(ret, inst);
        se::vm::ReleaseSavedValues(args, inst);
    }
}

void SE_ShutdownClientEnts(scriptInstance_t inst) {
    if (inst == SCRIPTINSTANCE_CLIENT) {
        se::client_ents::ClearRadiusTriggersForInstance(static_cast<std::uint8_t>(SCRIPTINSTANCE_CLIENT));
        {
            std::lock_guard<std::mutex> lock(g_triggerEventMutex);
            g_pendingTriggerEvents.erase(
                std::remove_if(g_pendingTriggerEvents.begin(), g_pendingTriggerEvents.end(),
                               [](const se::client_ents::RadiusTriggerEvent& ev) {
                                   return ev.scriptInstance == static_cast<std::uint8_t>(SCRIPTINSTANCE_CLIENT);
                               }),
                g_pendingTriggerEvents.end());
            g_pendingTriggerCount.store(static_cast<std::uint32_t>(g_pendingTriggerEvents.size()),
                                        std::memory_order_release);
        }

        // Always release cached DObjs/XAnimTrees/XModel* before client FastFile teardown
        // so remote co-op clients never UAF unloaded assets on disconnect or map change.
        FreeAllRenderCacheResources();

        const bool serverActive = (com_sv_running != nullptr && com_sv_running->current.enabled);
        if (!serverActive) {
            {
                std::lock_guard<std::mutex> lock(g_triggerEventMutex);
                g_pendingTriggerEvents.clear();
                g_pendingTriggerCount.store(0u, std::memory_order_release);
            }
            se::client_ents::ResetAll();
            g_lastRenderTickMs.store(0u, std::memory_order_release);
        }
        return;
    }

    if (inst != SCRIPTINSTANCE_SERVER) return;

    {
        std::lock_guard<std::mutex> lock(g_triggerEventMutex);
        g_pendingTriggerEvents.clear();
        g_pendingTriggerCount.store(0u, std::memory_order_release);
    }

    FreeAllRenderCacheResources();
    std::memset(g_rigidLightingHandles, 0, sizeof(g_rigidLightingHandles));
    std::memset(g_rigidLightingEntityIds, 0, sizeof(g_rigidLightingEntityIds));
    se::client_ents::ResetAll();
    g_lastRenderTickMs.store(0u, std::memory_order_release);
}

void SE_ClientEntsBindNavHooks(const SeClientEntNavHooks& hooks) {
    std::lock_guard<std::mutex> lock(g_navHooksMutex);
    g_navHooks = hooks;
}

const LmseClientEntsApi* SE_GetClientEntsApi() {
    return &g_clientEntsApi;
}
