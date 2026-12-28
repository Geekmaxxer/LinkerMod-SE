#include "stdafx.h"
#include "se_geom3d_bridge.hpp"
#include "se_render_bridge.hpp"
#include "se_render_v3_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_stdlib_bridge.hpp"

#include "../se_core/se_geom3d.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_overlay_state.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// =========================================================================
// Verified Retail BlackOps.exe Addresses (docs/binary_proofs/wave15_renderer.json)
// =========================================================================

using DB_FindXAssetHeader_t = XAssetHeader(__cdecl*)(XAssetType type, const char* name, bool errorIfMissing, int waitTime);
using R_BuildSpotShadowMatrix_t = int(__cdecl*)(const float* forward, const float* right, const float* up, float* outMat4x4);
using R_BuildSpotProjMatrix_t = void*(__cdecl*)(float cosHalfFovOuter, float nearPlane, float farPlane, float* outMat4x4);

using R_SetSunColor_t = void(__cdecl*)(const float* diffuseRgb, const float* specularRgb);
using R_ResetSunColor_t = void(__cdecl*)();
using R_SetSunDirection_t = int*(__cdecl*)(const float* unitSunDir);
using R_ResetSunDirection_t = void(__cdecl*)();

using R_SetFogFromServer_t = char*(__cdecl*)(
    int localClientNum, float startDist, float r, float g, float b,
    float invHalfwayDist, float invHalfwayHeight, float baseHeight, float maxOpacity,
    float sunR, float sunG, float sunB,
    float sunDirX, float sunDirY, float sunDirZ,
    float sunBeginFadeAngle, float sunEndFadeAngle, float sunFogScale);
using R_SwitchFog_t = void*(__cdecl*)(int localClientNum, int fogvarIndex, int startTimeMs, int transitionTimeMs);

using Com_GetServerDObj_t = DObj*(__cdecl*)(int entnum);
using Com_GetClientDObj_t = DObj*(__cdecl*)(int handle, int localClientNum);
using DObjGetBoneIndex_t = int(__cdecl*)(DObj* obj, unsigned short name, unsigned char* index, int modelIndex);
using SL_FindLowercaseString_t = unsigned int(__cdecl*)(const char* str, int inst);

const auto kDB_FindXAssetHeader      = reinterpret_cast<DB_FindXAssetHeader_t>(0x00699370u);
const auto kR_BuildSpotShadowMatrix  = reinterpret_cast<R_BuildSpotShadowMatrix_t>(0x00496710u);
const auto kR_BuildSpotProjMatrix    = reinterpret_cast<R_BuildSpotProjMatrix_t>(0x0066C300u);
const auto kR_SetSunColor            = reinterpret_cast<R_SetSunColor_t>(0x006ECB10u);
const auto kR_ResetSunColor          = reinterpret_cast<R_ResetSunColor_t>(0x006ECD40u);
const auto kR_SetSunDirection        = reinterpret_cast<R_SetSunDirection_t>(0x006ECD50u);
const auto kR_ResetSunDirection      = reinterpret_cast<R_ResetSunDirection_t>(0x006ECE10u);
const auto kR_SetFogFromServer       = reinterpret_cast<R_SetFogFromServer_t>(0x006ED370u);
const auto kR_SwitchFog              = reinterpret_cast<R_SwitchFog_t>(0x006ED580u);

const auto kCom_GetServerDObj        = reinterpret_cast<Com_GetServerDObj_t>(0x0047E340u);
const auto kCom_GetClientDObj        = reinterpret_cast<Com_GetClientDObj_t>(0x00501850u);
const auto kDObjGetBoneIndex         = reinterpret_cast<DObjGetBoneIndex_t>(0x005F8A90u);
const auto kSL_FindLowercaseString   = reinterpret_cast<SL_FindLowercaseString_t>(0x0055ABF0u);

constexpr std::uintptr_t kSceneDefTimeAddr        = 0x03AC3058u;
constexpr std::uintptr_t kSceneAddedLightCount    = 0x03AC306Cu;
constexpr std::uintptr_t kSceneAddedLightArray    = 0x03AC3070u;
constexpr std::size_t    kGfxLightSize            = 0x170u;
constexpr int            kMaxSceneLights          = 32;

constexpr std::uintptr_t kRgpSpotLightDefAddr     = 0x0396A1C0u;
constexpr std::uintptr_t kRgpWorldPtrAddr         = 0x0396A24Cu;
constexpr std::uintptr_t kRgFogSettingsAddr       = 0x0396E664u;
constexpr std::uintptr_t kCgEntitiesPtrAddr       = 0x02FF6684u;
constexpr std::uintptr_t kClientConnStateAddr     = 0x02910164u;

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;

const std::vector<std::string> kAnimImageExts = {".png", ".jpg", ".jpeg", ".dds", ".bmp", ".tga"};

// =========================================================================
// Render-Thread Owned D3D9 Resources
// =========================================================================

struct AnimatedImageGpuRecord {
    std::string targetLower;
    std::filesystem::path absPath;
    int cols = 1;
    int rows = 1;

    // Decoded full RGBA sheet cached in CPU RAM for instant device-reset recovery
    std::vector<std::uint8_t> sheetRgba;
    UINT sheetW = 0u;
    UINT sheetH = 0u;
    UINT frameW = 0u;
    UINT frameH = 0u;

    // Swapped GfxImage tracking (always restored on unload / device lost / image release)
    GfxImage* gfxImage = nullptr;
    IDirect3DBaseTexture9* origTex = nullptr;
    std::uint16_t origW = 0u;
    std::uint16_t origH = 0u;
    char origLevels = 0;

    IDirect3DTexture9* frameTex = nullptr;
    int uploadedFrame = -1;
    bool active = false;
    bool loadFailed = false;
};

std::mutex g_animGpuMutex;
std::unordered_map<std::string, AnimatedImageGpuRecord> g_animGpuRecords;
std::vector<IDirect3DTexture9*> g_deferredReleaseTextures;
std::atomic<bool> g_hasPendingGpuCleanup{false};

std::mutex g_tagAtomMutex;
std::unordered_map<std::string, std::uint16_t> g_tagAtomCache;

IDirect3DDevice9* g_boundDevice = nullptr;
IDirect3DStateBlock9* g_stateBlock = nullptr;
std::unordered_map<int, ID3DXFont*> g_text3dFonts;
std::vector<se::geom3d::Vertex3D> g_scratchDepthTris;
std::vector<se::geom3d::Vertex3D> g_scratchOverlayTris;

std::string ToLowerNormPath(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        char ch = static_cast<char>(std::tolower(c));
        if (ch == '\\') ch = '/';
        out.push_back(ch);
    }
    return out;
}

// =========================================================================
// Math & Argument Helpers
// =========================================================================

bool IsFiniteVec3(const float v[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

bool NormalizeVec3(const float in[3], float out[3]) {
    const float lenSq = in[0] * in[0] + in[1] * in[1] + in[2] * in[2];
    if (!std::isfinite(lenSq) || lenSq <= 1e-8f) {
        out[0] = 1.0f;
        out[1] = 0.0f;
        out[2] = 0.0f;
        return false;
    }
    const float inv = 1.0f / std::sqrt(lenSq);
    out[0] = in[0] * inv;
    out[1] = in[1] * inv;
    out[2] = in[2] * inv;
    return true;
}

float SrgbToLinear(float c) {
    if (!std::isfinite(c) || c <= 0.0f) return 0.0f;
    return std::pow(c, 2.2f);
}

void AnglesToForward(const float anglesDeg[3], float outForward[3]) {
    const float pitch = anglesDeg[0] * kDegToRad;
    const float yaw = anglesDeg[1] * kDegToRad;
    const float cp = std::cos(pitch);
    outForward[0] = cp * std::cos(yaw);
    outForward[1] = cp * std::sin(yaw);
    outForward[2] = -std::sin(pitch);
    NormalizeVec3(outForward, outForward);
}

void QuatToForward(const float q[4], float outForward[3]) {
    // Rotate +X axis (1, 0, 0) by unit quaternion (x, y, z, w)
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float raw[3] = {
        1.0f - 2.0f * (y * y + z * z),
        2.0f * (x * y + w * z),
        2.0f * (x * z - w * y)
    };
    if (!NormalizeVec3(raw, outForward)) {
        outForward[0] = 1.0f;
        outForward[1] = 0.0f;
        outForward[2] = 0.0f;
    }
}

int SafeFloatToInt(float v, int defVal) {
    if (!std::isfinite(v)) return defVal;
    const double d = static_cast<double>(v);
    constexpr double kMaxI = static_cast<double>((std::numeric_limits<int>::max)());
    constexpr double kMinI = static_cast<double>((std::numeric_limits<int>::min)());
    if (d >= kMaxI) return (std::numeric_limits<int>::max)();
    if (d <= kMinI) return (std::numeric_limits<int>::min)();
    return static_cast<int>(d);
}

float ReadNumArg(scriptInstance_t inst, unsigned int idx, float defVal) {
    if (se::vm::GetNumParam(inst) <= idx) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarFloat) {
        const float v = se::vm::GetFloat(idx, inst);
        return std::isfinite(v) ? v : defVal;
    }
    if (t == se::vm::kVarInteger) return static_cast<float>(se::vm::GetInt(idx, inst));
    return defVal;
}

int ReadIntArg(scriptInstance_t inst, unsigned int idx, int defVal) {
    if (se::vm::GetNumParam(inst) <= idx) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return SafeFloatToInt(se::vm::GetFloat(idx, inst), defVal);
    return defVal;
}

const char* ReadStringArgSafe(scriptInstance_t inst, unsigned int idx) {
    if (se::vm::GetNumParam(inst) <= idx) return nullptr;
    const int t = se::vm::GetType(idx, inst);
    if (t != se::vm::kVarString && t != se::vm::kVarIString) return nullptr;
    return se::vm::GetString(idx, inst);
}

bool ReadVec3Arg(scriptInstance_t inst, unsigned int idx, float outVec[3]) {
    if (se::vm::GetNumParam(inst) <= idx ||
        se::vm::GetType(idx, inst) != se::vm::kVarVector) {
        return false;
    }
    se::vm::GetVector(idx, outVec, inst);
    return IsFiniteVec3(outVec);
}

void FormatVec3(const float v[3], char* buf, std::size_t bufSize) {
    std::snprintf(buf, bufSize, "%.5f %.5f %.5f", v[0], v[1], v[2]);
}

void ReadDvarVec3(const char* name, float outVec[3], float fallback) {
    outVec[0] = outVec[1] = outVec[2] = fallback;
    dvar_s* d = Dvar_FindVar(name);
    if (!d) return;
    if (d->type == DVAR_TYPE_FLOAT_3 || d->type == DVAR_TYPE_FLOAT_4 ||
        d->type == DVAR_TYPE_LINEAR_COLOR_RGB || d->type == DVAR_TYPE_COLOR_XYZ) {
        if (IsFiniteVec3(d->current.vector)) {
            outVec[0] = d->current.vector[0];
            outVec[1] = d->current.vector[1];
            outVec[2] = d->current.vector[2];
        }
    }
}

bool ReadDvarBool(const char* name, bool fallback) {
    dvar_s* d = Dvar_FindVar(name);
    if (!d) return fallback;
    return (d->type == DVAR_TYPE_BOOL) ? d->current.enabled : (d->current.integer != 0);
}

// =========================================================================
// Pure-POD SEH Helpers for Retail Engine Memory Access
// =========================================================================

struct DObjAnimMatRaw {
    float quat[4];
    float trans[3];
    float transWeight;
};

static int WriteGfxSpotLightSeh(const float origin[3], const float forward[3],
                                const float right[3], const float up[3],
                                float cosInner, float cosOuter,
                                const float srgbCol[3], const float linearCol[3],
                                float radius) {
    __try {
        void* spotDef = *reinterpret_cast<void* const*>(kRgpSpotLightDefAddr);
        if (!spotDef) return 0;

        auto* countPtr = reinterpret_cast<std::int32_t*>(kSceneAddedLightCount);
        const std::int32_t curCount = *countPtr;
        if (curCount < 0 || curCount >= kMaxSceneLights) return 0;

        auto* slot = reinterpret_cast<std::uint8_t*>(kSceneAddedLightArray) +
                     static_cast<std::size_t>(curCount) * kGfxLightSize;
        std::memset(slot, 0, kGfxLightSize);

        // Verified GfxLight (sizeof = 0x170) layout from wave15_renderer.json
        slot[0x00u] = 2u; // GFX_LIGHT_TYPE_SPOT
        slot[0x01u] = 0u; // canUseShadowMap = 0 (unshadowed technique 115)
        const float clampedRange = (radius < 1.0f) ? 1.0f : ((radius > 65535.0f) ? 65535.0f : radius);
        *reinterpret_cast<std::uint16_t*>(slot + 0x02u) = static_cast<std::uint16_t>(clampedRange);

        auto* colorPtr = reinterpret_cast<float*>(slot + 0x04u);
        colorPtr[0] = srgbCol[0];
        colorPtr[1] = srgbCol[1];
        colorPtr[2] = srgbCol[2];

        // CRITICAL IDA PROOF: GfxLight::dir (+0x10) stores -forward!
        auto* dirPtr = reinterpret_cast<float*>(slot + 0x10u);
        dirPtr[0] = -forward[0];
        dirPtr[1] = -forward[1];
        dirPtr[2] = -forward[2];

        auto* orgPtr = reinterpret_cast<float*>(slot + 0x1Cu);
        orgPtr[0] = origin[0];
        orgPtr[1] = origin[1];
        orgPtr[2] = origin[2];

        *reinterpret_cast<float*>(slot + 0x28u) = radius;
        *reinterpret_cast<float*>(slot + 0x2Cu) = cosOuter;
        *reinterpret_cast<float*>(slot + 0x30u) = cosInner;
        *reinterpret_cast<std::int32_t*>(slot + 0x34u) = 1;  // exponent
        *reinterpret_cast<std::int32_t*>(slot + 0x38u) = -1; // spotShadowIndex (-1 = unshadowed)

        auto* linPtr = reinterpret_cast<float*>(slot + 0x4Cu);
        linPtr[0] = linearCol[0];
        linPtr[1] = linearCol[1];
        linPtr[2] = linearCol[2];
        *reinterpret_cast<float*>(slot + 0x58u) = 1.0f; // linearColor.w

        auto* specPtr = reinterpret_cast<float*>(slot + 0x5Cu);
        specPtr[0] = linearCol[0];
        specPtr[1] = linearCol[1];
        specPtr[2] = linearCol[2];
        *reinterpret_cast<float*>(slot + 0x68u) = 1.0f; // specularColor.w

        *reinterpret_cast<float*>(slot + 0x7Cu) = 0.0f;   // nearEdge
        *reinterpret_cast<float*>(slot + 0x80u) = radius; // farEdge
        *reinterpret_cast<float*>(slot + 0x84u) = 0.0f;   // cutOn
        *reinterpret_cast<float*>(slot + 0x88u) = 0.0f;   // cutOff
        *reinterpret_cast<float*>(slot + 0x8Cu) = 1.0f;   // aGamma
        *reinterpret_cast<float*>(slot + 0x90u) = 0.0f;   // falloff0
        *reinterpret_cast<float*>(slot + 0x94u) = 0.0f;   // falloff1
        *reinterpret_cast<float*>(slot + 0x98u) = 1.0f;   // roundness

        // CRITICAL IDA PROOF: innerEdgeX/Y MUST NEVER equal outerEdgeX/Y (div-by-zero in shader constants)
        *reinterpret_cast<float*>(slot + 0x9Cu) = 0.75f; // innerEdgeX
        *reinterpret_cast<float*>(slot + 0xA0u) = 1.0f;  // outerEdgeX
        *reinterpret_cast<float*>(slot + 0xA4u) = 0.75f; // innerEdgeY
        *reinterpret_cast<float*>(slot + 0xA8u) = 1.0f;  // outerEdgeY

        kR_BuildSpotShadowMatrix(forward, right, up, reinterpret_cast<float*>(slot + 0xE0u));
        kR_BuildSpotProjMatrix(cosOuter, 1.0f, radius, reinterpret_cast<float*>(slot + 0x120u));

        *reinterpret_cast<void**>(slot + 0x160u) = spotDef;
        *countPtr = curCount + 1;
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int TryReadEntityPoseSeh(int entNum, float outOrigin[3], float outAngles[3]) {
    if (entNum < 0 || entNum >= MAX_GENTITIES) return 0;
    __try {
        const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(kClientConnStateAddr);
        if (connState == 10) {
            const auto* cgEnts = *reinterpret_cast<const std::uint8_t* const*>(kCgEntitiesPtrAddr);
            if (cgEnts) {
                const std::uint8_t* cent = cgEnts + static_cast<std::size_t>(entNum) * 0x31Cu;
                if ((cent[0x310u] & 2u) != 0u) {
                    const auto* org = reinterpret_cast<const float*>(cent + 0x24u);
                    const auto* ang = reinterpret_cast<const float*>(cent + 0x30u);
                    if (IsFiniteVec3(org) && IsFiniteVec3(ang)) {
                        outOrigin[0] = org[0]; outOrigin[1] = org[1]; outOrigin[2] = org[2];
                        outAngles[0] = ang[0]; outAngles[1] = ang[1]; outAngles[2] = ang[2];
                        return 1;
                    }
                }
            }
        }
        const auto* gent = reinterpret_cast<const std::uint8_t*>(&g_entities[entNum]);
        if (gent[0xDDu] != 0u) {
            const auto* org = reinterpret_cast<const float*>(gent + 0x11Cu);
            const auto* ang = reinterpret_cast<const float*>(gent + 0x128u);
            if (IsFiniteVec3(org) && IsFiniteVec3(ang)) {
                outOrigin[0] = org[0]; outOrigin[1] = org[1]; outOrigin[2] = org[2];
                outAngles[0] = ang[0]; outAngles[1] = ang[1]; outAngles[2] = ang[2];
                return 1;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

static int TryReadBonePoseSeh(int entNum, std::uint16_t tagAtom, bool isClient,
                              float outOrigin[3], float outQuat[4]) {
    __try {
        float entOrg[3]{0.0f, 0.0f, 0.0f};
        DObj* dobj = nullptr;
        if (isClient) {
            const auto* cgEnts = *reinterpret_cast<const std::uint8_t* const*>(kCgEntitiesPtrAddr);
            if (!cgEnts) return 0;
            const std::uint8_t* cent = cgEnts + static_cast<std::size_t>(entNum) * 0x31Cu;
            if ((cent[0x310u] & 2u) == 0u) return 0;
            const auto* org = reinterpret_cast<const float*>(cent + 0x24u);
            if (!IsFiniteVec3(org)) return 0;
            entOrg[0] = org[0]; entOrg[1] = org[1]; entOrg[2] = org[2];
            dobj = kCom_GetClientDObj(entNum, 0);
        } else {
            const auto* gent = reinterpret_cast<const std::uint8_t*>(&g_entities[entNum]);
            if (gent[0xDDu] == 0u) return 0;
            const auto* org = reinterpret_cast<const float*>(gent + 0x11Cu);
            if (!IsFiniteVec3(org)) return 0;
            entOrg[0] = org[0]; entOrg[1] = org[1]; entOrg[2] = org[2];
            dobj = kCom_GetServerDObj(entNum);
        }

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
        if (deltaX * deltaX + deltaY * deltaY + deltaZ * deltaZ > 180.0f * 180.0f) return 0;
        if (t[0] == 0.0f && t[1] == 0.0f && t[2] == 0.0f) return 0;

        outOrigin[0] = t[0]; outOrigin[1] = t[1]; outOrigin[2] = t[2];
        outQuat[0] = mats[boneIdx].quat[0];
        outQuat[1] = mats[boneIdx].quat[1];
        outQuat[2] = mats[boneIdx].quat[2];
        outQuat[3] = mats[boneIdx].quat[3];
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

std::uint16_t ResolveTagAtomCached(const char* tagName) {
    if (!tagName || !tagName[0]) return 0u;
    {
        std::lock_guard<std::mutex> lock(g_tagAtomMutex);
        const auto it = g_tagAtomCache.find(tagName);
        if (it != g_tagAtomCache.end()) return it->second;
    }
    const unsigned int atom = kSL_FindLowercaseString(tagName, 0);
    if (atom != 0u && atom <= 0xFFFFu) {
        const auto u16 = static_cast<std::uint16_t>(atom);
        std::lock_guard<std::mutex> lock(g_tagAtomMutex);
        if (g_tagAtomCache.size() < 512u) {
            g_tagAtomCache.emplace(tagName, u16);
        }
        return u16;
    }
    return 0u;
}

bool ResolveAttachedSpotPose(int entNum, const std::string& tagName,
                             float outOrigin[3], float outForward[3]) {
    if (!tagName.empty() && _stricmp(tagName.c_str(), "tag_origin") != 0) {
        const std::uint16_t atom = ResolveTagAtomCached(tagName.c_str());
        if (atom != 0u) {
            float quat[4]{0.0f, 0.0f, 0.0f, 1.0f};
            const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(kClientConnStateAddr);
            if (connState == 10 && TryReadBonePoseSeh(entNum, atom, true, outOrigin, quat) == 1) {
                QuatToForward(quat, outForward);
                return true;
            }
            if (TryReadBonePoseSeh(entNum, atom, false, outOrigin, quat) == 1) {
                QuatToForward(quat, outForward);
                return true;
            }
        }
    }
    float angles[3]{0.0f, 0.0f, 0.0f};
    if (TryReadEntityPoseSeh(entNum, outOrigin, angles) == 1) {
        AnglesToForward(angles, outForward);
        return true;
    }
    return false;
}

// =========================================================================
// Native Atmosphere SEH Bridges (Fog, Sun, Active T5 Film Tweaks)
// =========================================================================

static int CaptureRetailFogBaselineSeh(float* outStart, float* outHalf,
                                       float outRgb[3], float* outMaxOp) {
    __try {
        // rg.fogSettings[0] at 0x0396E664, current GfxFog at +0xA0
        const auto* curFog = reinterpret_cast<const std::uint8_t*>(kRgFogSettingsAddr + 0xA0u);
        const auto* col = reinterpret_cast<const float*>(curFog + 0x08u);
        const float startDist = *reinterpret_cast<const float*>(curFog + 0x18u);
        const float density = *reinterpret_cast<const float*>(curFog + 0x1Cu);

        *outStart = (std::isfinite(startDist) && startDist >= 0.0f) ? startDist : 0.0f;
        *outHalf = (std::isfinite(density) && density > 1e-6f) ? (1.0f / density) : 10000.0f;
        outRgb[0] = std::isfinite(col[0]) ? col[0] : 0.0f;
        outRgb[1] = std::isfinite(col[1]) ? col[1] : 0.0f;
        outRgb[2] = std::isfinite(col[2]) ? col[2] : 0.0f;
        *outMaxOp = std::isfinite(col[3]) ? col[3] : 0.0f;
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int ApplyRetailFogSeh(float startDist, float halfDist,
                             const float rgb[3], float maxOpacity) {
    __try {
        const float invHalf = (halfDist > 0.001f) ? (1.0f / halfDist) : 0.0f;
        const int sceneTime = *reinterpret_cast<const std::int32_t*>(kSceneDefTimeAddr);
        kR_SetFogFromServer(
            0, startDist, rgb[0], rgb[1], rgb[2],
            invHalf, 0.0f, 0.0f, maxOpacity,
            rgb[0], rgb[1], rgb[2],
            0.0f, 0.0f, 1.0f,
            0.0f, 0.0f, 0.0f);
        kR_SwitchFog(0, 1, sceneTime, 0);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int DisableRetailFogSeh() {
    __try {
        const int sceneTime = *reinterpret_cast<const std::int32_t*>(kSceneDefTimeAddr);
        kR_SwitchFog(0, 0, sceneTime, 0);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int CaptureRetailSunBaselineSeh(float outColor[3], float outDir[3], float* outIntensity) {
    __try {
        const auto* world = *reinterpret_cast<const std::uint8_t* const*>(kRgpWorldPtrAddr);
        if (!world) return 0;

        const float sunLight = *reinterpret_cast<const float*>(world + 0xACu);
        const auto* sunPrim = *reinterpret_cast<const std::uint8_t* const*>(world + 0xECu);
        const auto* sunDir = reinterpret_cast<const float*>(world + 0xF0u);

        *outIntensity = (std::isfinite(sunLight) && sunLight >= 0.0f) ? sunLight : 1.0f;
        if (sunPrim) {
            const auto* c = reinterpret_cast<const float*>(sunPrim + 0x04u);
            if (IsFiniteVec3(c)) {
                outColor[0] = c[0]; outColor[1] = c[1]; outColor[2] = c[2];
            } else {
                outColor[0] = outColor[1] = outColor[2] = 1.0f;
            }
        } else {
            outColor[0] = outColor[1] = outColor[2] = 1.0f;
        }
        if (IsFiniteVec3(sunDir)) {
            outDir[0] = sunDir[0]; outDir[1] = sunDir[1]; outDir[2] = sunDir[2];
        } else {
            outDir[0] = 0.0f; outDir[1] = 0.0f; outDir[2] = 1.0f;
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int ApplyRetailSunSeh(const float rgb[3], const float unitDir[3], float intensity) {
    __try {
        const auto* world = *reinterpret_cast<const std::uint8_t* const*>(kRgpWorldPtrAddr);
        if (!world) return 0;

        const float scaled[3] = {
            rgb[0] * intensity,
            rgb[1] * intensity,
            rgb[2] * intensity
        };
        kR_SetSunColor(scaled, scaled);
        kR_SetSunDirection(unitDir);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int ResetRetailSunSeh() {
    __try {
        kR_ResetSunColor();
        kR_ResetSunDirection();
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void EnsureFilmBaselineCaptured() {
    if (se::geom3d::GetFilmTweakLerpState().baselineCaptured) return;
    const bool useTweaks = ReadDvarBool("r_filmUseTweaks", false);
    const bool enable = ReadDvarBool("r_filmTweakEnable", false);
    float contrast[3]{}, saturation[3]{}, darkTint[3]{}, midTint[3]{}, lightTint[3]{}, bleach[3]{}, hue[3]{};
    ReadDvarVec3("r_filmTweakContrast",   contrast,   1.0f);
    ReadDvarVec3("r_filmTweakSaturation", saturation, 1.0f);
    ReadDvarVec3("r_filmTweakDarkTint",   darkTint,   1.0f);
    ReadDvarVec3("r_filmTweakMidTint",    midTint,    1.0f);
    ReadDvarVec3("r_filmTweakLightTint",  lightTint,  1.0f);
    ReadDvarVec3("r_filmTweakBleach",     bleach,     0.0f);
    ReadDvarVec3("r_filmTweakHue",        hue,        0.0f);

    se::geom3d::CaptureFilmBaselineIfNeeded(
        useTweaks, enable, contrast, saturation,
        darkTint, midTint, lightTint, bleach, hue);
}

void ApplyFilmTweakDvars(bool useTweaks, bool enable,
                         const float contrast[3], const float saturation[3],
                         const float darkTint[3], const float midTint[3],
                         const float lightTint[3], const float bleach[3],
                         const float* optHue = nullptr) {
    // Active T5 3-band film tweak dvars verified in R_SetFilmInfo (0x006C2F20).
    // Note: legacy r_filmTweakBrightness and r_filmTweakDesaturation have 0 consumers in T5.
    Dvar_SetFromStringByNameFromSource("r_filmUseTweaks",   useTweaks ? "1" : "0", DVAR_SOURCE_INTERNAL, 0u);
    Dvar_SetFromStringByNameFromSource("r_filmTweakEnable", enable    ? "1" : "0", DVAR_SOURCE_INTERNAL, 0u);

    char buf[96]{};
    FormatVec3(contrast, buf, sizeof(buf));
    Dvar_SetFromStringByNameFromSource("r_filmTweakContrast", buf, DVAR_SOURCE_INTERNAL, 0u);

    FormatVec3(saturation, buf, sizeof(buf));
    Dvar_SetFromStringByNameFromSource("r_filmTweakSaturation", buf, DVAR_SOURCE_INTERNAL, 0u);

    FormatVec3(darkTint, buf, sizeof(buf));
    Dvar_SetFromStringByNameFromSource("r_filmTweakDarkTint", buf, DVAR_SOURCE_INTERNAL, 0u);

    FormatVec3(midTint, buf, sizeof(buf));
    Dvar_SetFromStringByNameFromSource("r_filmTweakMidTint", buf, DVAR_SOURCE_INTERNAL, 0u);

    FormatVec3(lightTint, buf, sizeof(buf));
    Dvar_SetFromStringByNameFromSource("r_filmTweakLightTint", buf, DVAR_SOURCE_INTERNAL, 0u);

    FormatVec3(bleach, buf, sizeof(buf));
    Dvar_SetFromStringByNameFromSource("r_filmTweakBleach", buf, DVAR_SOURCE_INTERNAL, 0u);

    if (optHue) {
        FormatVec3(optHue, buf, sizeof(buf));
        Dvar_SetFromStringByNameFromSource("r_filmTweakHue", buf, DVAR_SOURCE_INTERNAL, 0u);
    }
}

void RevertFilmTweaksToBaseline() {
    const auto st = se::geom3d::GetFilmTweakLerpState();
    if (st.baselineCaptured) {
        ApplyFilmTweakDvars(st.baseUseTweaks, st.baseEnable,
                            st.baseContrast, st.baseSaturation,
                            st.baseDarkTint, st.baseMidTint,
                            st.baseLightTint, st.baseBleach,
                            st.baseHue);
    } else if (st.active) {
        const float ones[3]{1.0f, 1.0f, 1.0f};
        const float zeros[3]{0.0f, 0.0f, 0.0f};
        ApplyFilmTweakDvars(false, false, ones, ones, ones, ones, ones, zeros, zeros);
    }
    se::geom3d::ClearFilmTweakLerp();
}

void ApplyDirtyAtmosphereLerps() {
    if (!se::geom3d::HasActiveAtmosphereLerps()) return;

    se::geom3d::FogLerpState fog{};
    if (se::geom3d::ConsumeFogDirty(fog)) {
        ApplyRetailFogSeh(fog.curStartDist, fog.curHalfDist, fog.curRgb, fog.curMaxOpacity);
    }

    se::geom3d::SunLerpState sun{};
    if (se::geom3d::ConsumeSunDirty(sun)) {
        ApplyRetailSunSeh(sun.curColorRgb, sun.curDir, sun.curIntensity);
    }

    se::geom3d::FilmTweakLerpState film{};
    if (se::geom3d::ConsumeFilmDirty(film)) {
        ApplyFilmTweakDvars(true, true,
                            film.curContrast, film.curSaturation,
                            film.curDarkTint, film.curMidTint,
                            film.curLightTint, film.curBleach);
    }
}

// =========================================================================
// Animated Runtime Textures (D3D9 GfxImage Frame Updater)
// =========================================================================

void RestoreGfxImageOnlyLocked(AnimatedImageGpuRecord& rec) {
    if (rec.active && rec.gfxImage) {
        rec.gfxImage->texture.basemap = rec.origTex;
        rec.gfxImage->width = rec.origW;
        rec.gfxImage->height = rec.origH;
        rec.gfxImage->levelCount = rec.origLevels;
    }
    rec.uploadedFrame = -1;
    rec.active = false;
}

void RestoreAnimGpuRecordLocked(AnimatedImageGpuRecord& rec) {
    RestoreGfxImageOnlyLocked(rec);
    if (rec.frameTex) {
        rec.frameTex->Release();
        rec.frameTex = nullptr;
    }
}

void DrainDeferredTextureReleasesOnRenderThread() {
    if (!g_hasPendingGpuCleanup.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    std::vector<IDirect3DTexture9*> toRelease;
    {
        std::lock_guard<std::mutex> lock(g_animGpuMutex);
        toRelease.swap(g_deferredReleaseTextures);
    }
    for (IDirect3DTexture9* tex : toRelease) {
        if (tex) tex->Release();
    }
}

bool DecodeSpriteSheetToRgba(IDirect3DDevice9* dev, const std::filesystem::path& absPath,
                             std::vector<std::uint8_t>& outRgba, UINT& outW, UINT& outH) {
    std::ifstream ifs(absPath, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::vector<std::uint8_t> fileBytes((std::istreambuf_iterator<char>(ifs)),
                                        std::istreambuf_iterator<char>());
    if (fileBytes.empty() || fileBytes.size() > se::sfs::kMaxFileBytes) return false;

    D3DXIMAGE_INFO info{};
    IDirect3DTexture9* sysTex = nullptr;
    const HRESULT hr = D3DXCreateTextureFromFileInMemoryEx(
        dev, fileBytes.data(), static_cast<UINT>(fileBytes.size()),
        D3DX_DEFAULT_NONPOW2, D3DX_DEFAULT_NONPOW2, 1,
        0u, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM,
        D3DX_FILTER_NONE, D3DX_FILTER_NONE, 0, &info, nullptr, &sysTex);
    if (FAILED(hr) || !sysTex) return false;

    D3DSURFACE_DESC desc{};
    if (FAILED(sysTex->GetLevelDesc(0, &desc)) || desc.Width == 0u || desc.Height == 0u) {
        sysTex->Release();
        return false;
    }

    D3DLOCKED_RECT lr{};
    if (FAILED(sysTex->LockRect(0, &lr, nullptr, D3DLOCK_READONLY)) || !lr.pBits) {
        sysTex->Release();
        return false;
    }

    const UINT rowBytes = desc.Width * 4u;
    outRgba.resize(static_cast<std::size_t>(rowBytes) * static_cast<std::size_t>(desc.Height));
    const auto* src = static_cast<const std::uint8_t*>(lr.pBits);
    for (UINT y = 0u; y < desc.Height; ++y) {
        std::memcpy(outRgba.data() + static_cast<std::size_t>(y) * rowBytes,
                    src + static_cast<std::size_t>(y) * static_cast<std::size_t>(lr.Pitch),
                    rowBytes);
    }

    sysTex->UnlockRect(0);
    sysTex->Release();
    outW = desc.Width;
    outH = desc.Height;
    return true;
}

bool UploadAnimatedFrameToTexture(AnimatedImageGpuRecord& rec, int frameIdx) {
    if (!rec.frameTex || rec.sheetRgba.empty() || rec.frameW == 0u || rec.frameH == 0u) return false;
    const int total = rec.cols * rec.rows;
    if (total <= 0) return false;
    const int clampedFrame = (frameIdx < 0) ? 0 : (frameIdx % total);
    const UINT col = static_cast<UINT>(clampedFrame % rec.cols);
    const UINT row = static_cast<UINT>(clampedFrame / rec.cols);
    const UINT srcX = col * rec.frameW;
    const UINT srcY = row * rec.frameH;
    if (srcX + rec.frameW > rec.sheetW || srcY + rec.frameH > rec.sheetH) return false;

    const DWORD lockFlags = IsD3D9ExAvailable() ? D3DLOCK_DISCARD : 0u;
    D3DLOCKED_RECT lr{};
    if (FAILED(rec.frameTex->LockRect(0, &lr, nullptr, lockFlags)) || !lr.pBits) {
        return false;
    }

    const std::size_t sheetStride = static_cast<std::size_t>(rec.sheetW) * 4u;
    const std::size_t frameRowBytes = static_cast<std::size_t>(rec.frameW) * 4u;
    auto* dst = static_cast<std::uint8_t*>(lr.pBits);
    for (UINT y = 0u; y < rec.frameH; ++y) {
        const std::size_t srcOffset =
            (static_cast<std::size_t>(srcY + y) * sheetStride) +
            (static_cast<std::size_t>(srcX) * 4u);
        std::memcpy(dst + static_cast<std::size_t>(y) * static_cast<std::size_t>(lr.Pitch),
                    rec.sheetRgba.data() + srcOffset,
                    frameRowBytes);
    }

    rec.frameTex->UnlockRect(0);
    rec.uploadedFrame = clampedFrame;
    return true;
}

void ProcessAnimatedImagesOnRenderThread(IDirect3DDevice9* dev) {
    if (!dev || !se::geom3d::HasActiveAnimatedImages()) return;

    const auto items = se::geom3d::SnapshotAnimatedImages();
    const DWORD usage = IsD3D9ExAvailable() ? D3DUSAGE_DYNAMIC : 0u;
    const D3DPOOL pool = IsD3D9ExAvailable() ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED;

    for (const auto& item : items) {
        if (item.unloadRequested) {
            {
                std::lock_guard<std::mutex> lock(g_animGpuMutex);
                auto it = g_animGpuRecords.find(item.targetImageLower);
                if (it != g_animGpuRecords.end()) {
                    RestoreAnimGpuRecordLocked(it->second);
                    g_animGpuRecords.erase(it);
                }
            }
            se::geom3d::MarkAnimatedImageUnloaded(item.targetImageLower);
            continue;
        }

        int dirtyFrame = item.currentFrame;
        const bool frameChanged = se::geom3d::ConsumeAnimatedImageFrameDirty(item.targetImageLower, dirtyFrame);

        std::unique_lock<std::mutex> lock(g_animGpuMutex);
        AnimatedImageGpuRecord* rec = &g_animGpuRecords[item.targetImageLower];
        const bool pathChanged = (rec->absPath != item.absPath || rec->cols != item.cols || rec->rows != item.rows);
        if (pathChanged) {
            RestoreAnimGpuRecordLocked(*rec);
            rec->targetLower = item.targetImageLower;
            rec->absPath = item.absPath;
            rec->cols = item.cols;
            rec->rows = item.rows;
            rec->sheetRgba.clear();
            rec->sheetW = rec->sheetH = rec->frameW = rec->frameH = 0u;
            rec->loadFailed = false;
        }

        if (rec->loadFailed) continue;

        if (rec->sheetRgba.empty()) {
            if (!DecodeSpriteSheetToRgba(dev, rec->absPath, rec->sheetRgba, rec->sheetW, rec->sheetH)) {
                rec->loadFailed = true;
                se::log::Warn("geom3d", "SE_LoadAnimatedImage: failed to decode '%s'",
                              item.relPath.c_str());
                continue;
            }
            rec->frameW = rec->sheetW / static_cast<UINT>((std::max)(1, rec->cols));
            rec->frameH = rec->sheetH / static_cast<UINT>((std::max)(1, rec->rows));
            if (rec->frameW == 0u || rec->frameH == 0u) {
                rec->loadFailed = true;
                continue;
            }
        }

        if (!rec->gfxImage || !rec->active) {
            XAssetHeader hdr = kDB_FindXAssetHeader(ASSET_TYPE_IMAGE, item.targetImageLower.c_str(), false, 0);
            GfxImage* img = hdr.image;
            if (!img) {
                rec->loadFailed = true;
                se::log::Warn("geom3d", "SE_LoadAnimatedImage: GfxImage '%s' not found",
                              item.targetImageLower.c_str());
                continue;
            }
            // L5-02: Evict any competing static image swap or RTT bind outside g_animGpuMutex
            // so we capture the true stock origTex and avoid UAF / lock-order inversion.
            lock.unlock();
            SE_RenderRestoreSwappedImageIfOwned(img);
            SE_RttRestoreBoundImageIfOwned(img);
            lock.lock();

            auto recIt = g_animGpuRecords.find(item.targetImageLower);
            if (recIt == g_animGpuRecords.end()) {
                continue;
            }
            rec = &recIt->second;
            rec->gfxImage = img;
            rec->origTex = img->texture.basemap;
            rec->origW = img->width;
            rec->origH = img->height;
            rec->origLevels = img->levelCount;
        }

        if (!rec->frameTex) {
            IDirect3DTexture9* tex = nullptr;
            const HRESULT hr = dev->CreateTexture(
                rec->frameW, rec->frameH, 1, usage, D3DFMT_A8R8G8B8, pool, &tex, nullptr);
            if (FAILED(hr) || !tex) {
                continue;
            }
            rec->frameTex = tex;
            rec->uploadedFrame = -1;
        }

        if (!rec->active) {
            rec->gfxImage->texture.map = rec->frameTex;
            rec->gfxImage->width = static_cast<std::uint16_t>(rec->frameW);
            rec->gfxImage->height = static_cast<std::uint16_t>(rec->frameH);
            rec->gfxImage->levelCount = 1;
            rec->active = true;
        }

        if (frameChanged || rec->uploadedFrame != dirtyFrame) {
            UploadAnimatedFrameToTexture(*rec, dirtyFrame);
        }
    }
}

// =========================================================================
// 3D World Geometry & Text3D D3D9 Renderer
// =========================================================================

void ReleaseD3DResources() {
    DrainDeferredTextureReleasesOnRenderThread();
    if (g_stateBlock) {
        g_stateBlock->Release();
        g_stateBlock = nullptr;
    }
    for (auto& kv : g_text3dFonts) {
        if (kv.second) kv.second->Release();
    }
    g_text3dFonts.clear();

    std::lock_guard<std::mutex> lock(g_animGpuMutex);
    for (auto& kv : g_animGpuRecords) {
        RestoreAnimGpuRecordLocked(kv.second);
        kv.second.gfxImage = nullptr;
    }
}

ID3DXFont* GetOrCreateText3DFont(IDirect3DDevice9* dev, float vpH, float scale) {
    const float clamped = (std::max)(0.25f, (std::min)(8.0f, scale));
    int px = static_cast<int>(std::lround(20.0f * (vpH / 1080.0f) * clamped));
    px = (std::max)(10, (std::min)(96, px));
    if (px > 12) px = (px + 1) & ~1;

    auto it = g_text3dFonts.find(px);
    if (it != g_text3dFonts.end()) return it->second;
    if (g_text3dFonts.size() >= 32u) {
        return g_text3dFonts.empty() ? nullptr : g_text3dFonts.begin()->second;
    }

    ID3DXFont* font = nullptr;
    const UINT weight = (px >= 24) ? FW_BOLD : FW_SEMIBOLD;
    if (SUCCEEDED(D3DXCreateFontA(dev, px, 0, weight, 1, FALSE, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                  DEFAULT_PITCH | FF_SWISS, "Arial", &font)) && font) {
        g_text3dFonts.emplace(px, font);
        return font;
    }
    return nullptr;
}

bool BuildFallbackViewProjFromCamera(float outViewProj[16]) {
    const auto cam = se::overlay::GetCamera();
    if (!cam.valid) return false;

    const D3DXVECTOR3 eye(cam.vieworg[0], cam.vieworg[1], cam.vieworg[2]);
    const D3DXVECTOR3 at(cam.vieworg[0] + cam.viewaxis[0][0],
                         cam.vieworg[1] + cam.viewaxis[0][1],
                         cam.vieworg[2] + cam.viewaxis[0][2]);
    const D3DXVECTOR3 up(cam.viewaxis[2][0], cam.viewaxis[2][1], cam.viewaxis[2][2]);

    D3DXMATRIX view{}, proj{}, vp{};
    D3DXMatrixLookAtRH(&view, &eye, &at, &up);

    // Build RH perspective matrix matching refdef tanHalfFovX/Y and near=4.0f, far=16384.0f
    const float zNear = 4.0f;
    const float zFar = 16384.0f;
    std::memset(&proj, 0, sizeof(proj));
    proj._11 = 1.0f / cam.tan_half_fov_x;
    proj._22 = 1.0f / cam.tan_half_fov_y;
    proj._33 = zFar / (zNear - zFar);
    proj._34 = -1.0f;
    proj._43 = (zNear * zFar) / (zNear - zFar);

    D3DXMatrixMultiply(&vp, &view, &proj);
    std::memcpy(outViewProj, &vp, sizeof(float) * 16u);
    return true;
}

void RenderGeom3DPrimitives(IDirect3DDevice9* dev, const float viewProj[16]) {
    // L5-11: Gate 3D world geometry & Text3D on active gameplay so nothing bleeds through Pause Menu.
    if (!dev || !se::geom3d::HasActiveGeom3D() || !SE_IsActiveGameplayForOverlays()) return;

    const auto items = se::geom3d::SnapshotGeom3D();
    if (items.empty()) return;

    float activeVp[16]{};
    if (viewProj != nullptr) {
        std::memcpy(activeVp, viewProj, sizeof(activeVp));
    } else if (!BuildFallbackViewProjFromCamera(activeVp)) {
        return;
    }

    D3DVIEWPORT9 vp{};
    if (FAILED(dev->GetViewport(&vp)) || vp.Width == 0u || vp.Height == 0u) {
        return;
    }
    const float vpW = static_cast<float>(vp.Width);
    const float vpH = static_cast<float>(vp.Height);
    const auto cam = se::overlay::GetCamera();
    const float camPos[3] = {cam.vieworg[0], cam.vieworg[1], cam.vieworg[2]};

    g_scratchDepthTris.clear();
    g_scratchOverlayTris.clear();

    for (const auto& item : items) {
        if (item.kind == se::geom3d::Geom3DKind::Text3D) continue;
        auto& dst = item.depthTest ? g_scratchDepthTris : g_scratchOverlayTris;
        switch (item.kind) {
        case se::geom3d::Geom3DKind::Arc:
            se::geom3d::GenerateArcTriangles(item, dst);
            break;
        case se::geom3d::Geom3DKind::Ribbon:
            se::geom3d::GenerateRibbonTriangles(item, cam.valid ? camPos : nullptr, dst);
            break;
        case se::geom3d::Geom3DKind::Ring:
            se::geom3d::GenerateRingTriangles(item, dst);
            break;
        case se::geom3d::Geom3DKind::Decal:
            se::geom3d::GenerateDecalTriangles(item, dst);
            break;
        case se::geom3d::Geom3DKind::Text3D:
        default:
            break;
        }
    }

    if (!g_stateBlock) {
        dev->CreateStateBlock(D3DSBT_ALL, &g_stateBlock);
    }
    if (g_stateBlock) g_stateBlock->Capture();

    if (!g_scratchDepthTris.empty() || !g_scratchOverlayTris.empty()) {
        D3DXMATRIX ident{};
        D3DXMatrixIdentity(&ident);
        D3DXMATRIX projMtx{};
        std::memcpy(&projMtx, activeVp, sizeof(projMtx));

        dev->SetVertexShader(nullptr);
        dev->SetPixelShader(nullptr);
        dev->SetTexture(0, nullptr);
        dev->SetTransform(D3DTS_WORLD, &ident);
        dev->SetTransform(D3DTS_VIEW, &ident);
        dev->SetTransform(D3DTS_PROJECTION, &projMtx);

        dev->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);

        if (!g_scratchDepthTris.empty()) {
            dev->SetRenderState(D3DRS_ZENABLE, TRUE);
            dev->DrawPrimitiveUP(
                D3DPT_TRIANGLELIST,
                static_cast<UINT>(g_scratchDepthTris.size() / 3u),
                g_scratchDepthTris.data(),
                sizeof(se::geom3d::Vertex3D));
        }

        if (!g_scratchOverlayTris.empty()) {
            dev->SetRenderState(D3DRS_ZENABLE, FALSE);
            dev->DrawPrimitiveUP(
                D3DPT_TRIANGLELIST,
                static_cast<UINT>(g_scratchOverlayTris.size() / 3u),
                g_scratchOverlayTris.data(),
                sizeof(se::geom3d::Vertex3D));
        }
    }

    // Floating 3D Text (damage numbers / world labels with 0 HUD elems)
    for (const auto& item : items) {
        if (item.kind != se::geom3d::Geom3DKind::Text3D || item.text.empty()) continue;

        float sx = 0.0f, sy = 0.0f;
        bool visible = false;
        if (viewProj != nullptr) {
            float ndcX = 0.0f, ndcY = 0.0f, ndcZ = 0.0f;
            if (se::geom3d::ProjectWorldToNdc(item.origin, activeVp, ndcX, ndcY, ndcZ) &&
                ndcZ >= 0.0f && ndcZ <= 1.0f &&
                ndcX >= -1.2f && ndcX <= 1.2f && ndcY >= -1.2f && ndcY <= 1.2f) {
                sx = (ndcX * 0.5f + 0.5f) * vpW;
                sy = (0.5f - ndcY * 0.5f) * vpH;
                visible = true;
            }
        } else if (cam.valid) {
            float dist = 0.0f;
            visible = se::overlay::WorldToScreen(cam, item.origin, sx, sy, dist);
        }

        if (!visible) continue;
        ID3DXFont* font = GetOrCreateText3DFont(dev, vpH, item.scale);
        if (!font) continue;

        const D3DCOLOR col = static_cast<D3DCOLOR>(se::geom3d::PackColorARGB(item.rgb, item.alpha));
        RECT rc{
            static_cast<LONG>(sx - 256.0f),
            static_cast<LONG>(sy - 32.0f),
            static_cast<LONG>(sx + 256.0f),
            static_cast<LONG>(sy + 64.0f)
        };
        font->DrawTextA(nullptr, item.text.c_str(), -1, &rc, DT_CENTER | DT_NOCLIP, col);
    }

    if (g_stateBlock) g_stateBlock->Apply();
}

// =========================================================================
// GSC / CSC Builtins: Spotlights
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AddDynamicSpotLight() {
    // SE_AddDynamicSpotLight(origin, dir, innerCone, outerCone, rgb, radius, intensity[, durationMs, curve, curveHz])
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 7u) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float origin[3]{}, dir[3]{}, rgb[3]{};
    if (!ReadVec3Arg(Inst, 0u, origin) || !ReadVec3Arg(Inst, 1u, dir) || !ReadVec3Arg(Inst, 4u, rgb)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float innerCone = ReadNumArg(Inst, 2u, 20.0f);
    const float outerCone = ReadNumArg(Inst, 3u, 45.0f);
    const float radius = ReadNumArg(Inst, 5u, 256.0f);
    const float intensity = ReadNumArg(Inst, 6u, 1.0f);
    const auto durationMs = static_cast<std::uint32_t>((std::max)(0, ReadIntArg(Inst, 7u, 0)));

    se::geom3d::LightCurve curve = se::geom3d::LightCurve::None;
    if (argc >= 9u) {
        const char* cStr = ReadStringArgSafe(Inst, 8u);
        if (cStr) {
            curve = se::geom3d::ParseLightCurve(cStr);
        } else if (se::vm::GetType(8u, Inst) == se::vm::kVarInteger) {
            const int ci = se::vm::GetInt(8u, Inst);
            if (ci >= 0 && ci <= 4) curve = static_cast<se::geom3d::LightCurve>(ci);
        }
    }
    const float curveHz = ReadNumArg(Inst, 9u, 4.0f);

    const int id = se::geom3d::AddSpotLight(
        origin, dir, innerCone, outerCone, rgb, radius, intensity,
        durationMs, curve, curveHz);
    se::vm::AddInt(id, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Method_SE_AttachSpotLight(scr_entref_t entref) {
    // ent SE_AttachSpotLight(tagName, innerCone, outerCone, rgb, radius, intensity[, curve, curveHz])
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (entref.classnum != 0u || entref.entnum >= MAX_GENTITIES || argc < 6u) {
        se::vm::AddInt(0, Inst);
        return;
    }
    if (Inst == SCRIPTINSTANCE_SERVER) {
        const auto* gent = reinterpret_cast<const std::uint8_t*>(&g_entities[entref.entnum]);
        if (gent[0xDDu] == 0u) {
            se::vm::AddInt(0, Inst);
            return;
        }
    }
    const char* tagName = ReadStringArgSafe(Inst, 0u);
    if (!tagName) tagName = "";
    const float innerCone = ReadNumArg(Inst, 1u, 20.0f);
    const float outerCone = ReadNumArg(Inst, 2u, 45.0f);
    float rgb[3]{};
    if (!ReadVec3Arg(Inst, 3u, rgb)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float radius = ReadNumArg(Inst, 4u, 256.0f);
    const float intensity = ReadNumArg(Inst, 5u, 1.0f);

    se::geom3d::LightCurve curve = se::geom3d::LightCurve::None;
    if (argc >= 7u) {
        const char* cStr = ReadStringArgSafe(Inst, 6u);
        if (cStr) {
            curve = se::geom3d::ParseLightCurve(cStr);
        } else if (se::vm::GetType(6u, Inst) == se::vm::kVarInteger) {
            const int ci = se::vm::GetInt(6u, Inst);
            if (ci >= 0 && ci <= 4) curve = static_cast<se::geom3d::LightCurve>(ci);
        }
    }
    const float curveHz = ReadNumArg(Inst, 7u, 4.0f);

    const int id = se::geom3d::AttachSpotLight(
        static_cast<int>(entref.entnum), tagName,
        innerCone, outerCone, rgb, radius, intensity, curve, curveHz);
    se::vm::AddInt(id, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearDynamicSpotLights() {
    se::geom3d::ClearSpotLights();
    se::vm::AddBool(true, Inst);
}

// =========================================================================
// GSC / CSC Builtins: Smooth Atmosphere Lerping
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LerpFog() {
    // SE_LerpFog(startDist, halfDist, rgb, maxOpacity, durationMs)
    if (se::vm::GetNumParam(Inst) < 5u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const float startDist = ReadNumArg(Inst, 0u, 0.0f);
    const float halfDist = ReadNumArg(Inst, 1u, 1000.0f);
    float rgb[3]{};
    if (!ReadVec3Arg(Inst, 2u, rgb)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const float maxOpacity = ReadNumArg(Inst, 3u, 1.0f);
    const auto durationMs = static_cast<std::uint32_t>((std::max)(0, ReadIntArg(Inst, 4u, 0)));

    if (!se::geom3d::GetFogLerpState().baselineCaptured) {
        float bStart = 0.0f, bHalf = 10000.0f, bRgb[3]{0.0f, 0.0f, 0.0f}, bOp = 0.0f;
        CaptureRetailFogBaselineSeh(&bStart, &bHalf, bRgb, &bOp);
        se::geom3d::CaptureFogBaselineIfNeeded(bStart, bHalf, bRgb, bOp);
    }

    const bool ok = se::geom3d::StartFogLerp(startDist, halfDist, rgb, maxOpacity, durationMs);
    if (ok && durationMs == 0u) {
        se::geom3d::FogLerpState st{};
        if (se::geom3d::ConsumeFogDirty(st)) {
            ApplyRetailFogSeh(st.curStartDist, st.curHalfDist, st.curRgb, st.curMaxOpacity);
        }
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LerpSun() {
    // SE_LerpSun(rgb, dirVec, durationMs[, intensity])
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 3u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    float rgb[3]{}, dir[3]{};
    if (!ReadVec3Arg(Inst, 0u, rgb) || !ReadVec3Arg(Inst, 1u, dir)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const auto durationMs = static_cast<std::uint32_t>((std::max)(0, ReadIntArg(Inst, 2u, 0)));
    const float intensity = (argc >= 4u) ? ReadNumArg(Inst, 3u, 1.0f) : 1.0f;

    if (!se::geom3d::GetSunLerpState().baselineCaptured) {
        float bCol[3]{1.0f, 1.0f, 1.0f}, bDir[3]{0.0f, 0.0f, 1.0f}, bInt = 1.0f;
        CaptureRetailSunBaselineSeh(bCol, bDir, &bInt);
        se::geom3d::CaptureSunBaselineIfNeeded(bCol, bDir, bInt);
    }

    const bool ok = se::geom3d::StartSunLerp(rgb, dir, intensity, durationMs);
    if (ok && durationMs == 0u) {
        se::geom3d::SunLerpState st{};
        if (se::geom3d::ConsumeSunDirty(st)) {
            ApplyRetailSunSeh(st.curColorRgb, st.curDir, st.curIntensity);
        }
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LerpFilmTweak() {
    // SE_LerpFilmTweak(contrastVec, saturationVec, darkTintVec, lightTintVec, durationMs[, midTintVec, bleachVec])
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 5u) {
        se::vm::AddBool(false, Inst);
        return;
    }
    float contrast[3]{}, saturation[3]{}, darkTint[3]{}, lightTint[3]{};
    if (!ReadVec3Arg(Inst, 0u, contrast) ||
        !ReadVec3Arg(Inst, 1u, saturation) ||
        !ReadVec3Arg(Inst, 2u, darkTint) ||
        !ReadVec3Arg(Inst, 3u, lightTint)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const auto durationMs = static_cast<std::uint32_t>((std::max)(0, ReadIntArg(Inst, 4u, 0)));

    float midTint[3]{}, bleach[3]{};
    const bool hasMid = (argc >= 6u && ReadVec3Arg(Inst, 5u, midTint));
    const bool hasBleach = (argc >= 7u && ReadVec3Arg(Inst, 6u, bleach));

    EnsureFilmBaselineCaptured();
    const bool ok = se::geom3d::StartFilmTweakLerp(
        contrast, saturation, darkTint,
        hasMid ? midTint : nullptr,
        lightTint,
        hasBleach ? bleach : nullptr,
        durationMs);
    if (ok && durationMs == 0u) {
        se::geom3d::FilmTweakLerpState st{};
        if (se::geom3d::ConsumeFilmDirty(st)) {
            ApplyFilmTweakDvars(true, true,
                                st.curContrast, st.curSaturation,
                                st.curDarkTint, st.curMidTint,
                                st.curLightTint, st.curBleach);
        }
    }
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ResetFilmTweak() {
    RevertFilmTweaksToBaseline();
    se::vm::AddBool(true, Inst);
}

// =========================================================================
// GSC / CSC Builtins: 3D World Geometry Primitives
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_WorldDrawArc() {
    // SE_WorldDrawArc(origin, axis, radius, startDeg, endDeg, segments, width, rgb, alpha[, depthTest, ttlMs])
    if (se::vm::GetNumParam(Inst) < 9u) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float origin[3]{}, axis[3]{}, rgb[3]{};
    if (!ReadVec3Arg(Inst, 0u, origin) || !ReadVec3Arg(Inst, 1u, axis) || !ReadVec3Arg(Inst, 7u, rgb)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float radius = ReadNumArg(Inst, 2u, 32.0f);
    const float startDeg = ReadNumArg(Inst, 3u, 0.0f);
    const float endDeg = ReadNumArg(Inst, 4u, 360.0f);
    const int segments = ReadIntArg(Inst, 5u, 24);
    const float width = ReadNumArg(Inst, 6u, 4.0f);
    const float alpha = ReadNumArg(Inst, 8u, 1.0f);
    const bool depthTest = ReadIntArg(Inst, 9u, 1) != 0;
    const auto ttlMs = static_cast<std::uint32_t>((std::max)(0, ReadIntArg(Inst, 10u, 0)));

    const int id = se::geom3d::AddArc(
        origin, axis, radius, startDeg, endDeg, segments, width, rgb, alpha, depthTest, ttlMs);
    se::vm::AddInt(id, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_WorldDrawRibbon() {
    // SE_WorldDrawRibbon(pointsArray, width, rgb, alpha[, depthTest, ttlMs])
    if (se::vm::GetNumParam(Inst) < 4u || se::vm::GetType(0u, Inst) != se::vm::kVarPointer) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const unsigned int arrObj = se::vm::GetObject(0u, Inst);
    const unsigned int objType = (arrObj != 0u) ? se::vm::GetObjectType(Inst, arrObj) : 0u;
    if (objType != se::vm::kObjTypeArray && objType != se::vm::kObjTypeStruct &&
        objType != se::vm::kObjTypeObject) {
        se::vm::AddInt(0, Inst);
        return;
    }
    std::vector<se::vm::ChildVarEntry> children;
    if (!se::vm::ReadArrayOrStructChildren(Inst, arrObj, children)) {
        se::vm::AddInt(0, Inst);
        return;
    }

    std::vector<std::pair<int, std::array<float, 3>>> indexedPts;
    indexedPts.reserve(children.size());
    int fallbackIdx = 0;
    for (const auto& c : children) {
        if (c.valueType != se::vm::kVarVector || !c.u.vectorValue) continue;
        const float* v = c.u.vectorValue;
        if (!IsFiniteVec3(v)) continue;
        const int key = c.isIntKey ? c.intKey : (100000 + fallbackIdx++);
        indexedPts.push_back({key, {v[0], v[1], v[2]}});
    }
    std::sort(indexedPts.begin(), indexedPts.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    std::vector<std::array<float, 3>> points;
    points.reserve(indexedPts.size());
    for (const auto& p : indexedPts) {
        points.push_back(p.second);
    }

    float rgb[3]{};
    if (points.size() < 2u || !ReadVec3Arg(Inst, 2u, rgb)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float width = ReadNumArg(Inst, 1u, 4.0f);
    const float alpha = ReadNumArg(Inst, 3u, 1.0f);
    const bool depthTest = ReadIntArg(Inst, 4u, 1) != 0;
    const auto ttlMs = static_cast<std::uint32_t>((std::max)(0, ReadIntArg(Inst, 5u, 0)));

    const int id = se::geom3d::AddRibbon(points, width, rgb, alpha, depthTest, ttlMs);
    se::vm::AddInt(id, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_WorldDrawRing() {
    // SE_WorldDrawRing(origin, normal, innerRadius, outerRadius, segments, rgb, alpha[, depthTest, ttlMs])
    if (se::vm::GetNumParam(Inst) < 7u) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float origin[3]{}, normal[3]{}, rgb[3]{};
    if (!ReadVec3Arg(Inst, 0u, origin) || !ReadVec3Arg(Inst, 1u, normal) || !ReadVec3Arg(Inst, 5u, rgb)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float innerR = ReadNumArg(Inst, 2u, 16.0f);
    const float outerR = ReadNumArg(Inst, 3u, 32.0f);
    const int segments = ReadIntArg(Inst, 4u, 24);
    const float alpha = ReadNumArg(Inst, 6u, 1.0f);
    const bool depthTest = ReadIntArg(Inst, 7u, 1) != 0;
    const auto ttlMs = static_cast<std::uint32_t>((std::max)(0, ReadIntArg(Inst, 8u, 0)));

    const int id = se::geom3d::AddRing(
        origin, normal, innerR, outerR, segments, rgb, alpha, depthTest, ttlMs);
    se::vm::AddInt(id, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_WorldDrawDecal() {
    // SE_WorldDrawDecal(origin, normal, size, rotDeg, rgb, alpha[, depthTest, ttlMs])
    if (se::vm::GetNumParam(Inst) < 6u) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float origin[3]{}, normal[3]{}, rgb[3]{};
    if (!ReadVec3Arg(Inst, 0u, origin) || !ReadVec3Arg(Inst, 1u, normal) || !ReadVec3Arg(Inst, 4u, rgb)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float size = ReadNumArg(Inst, 2u, 32.0f);
    const float rotDeg = ReadNumArg(Inst, 3u, 0.0f);
    const float alpha = ReadNumArg(Inst, 5u, 1.0f);
    const bool depthTest = ReadIntArg(Inst, 6u, 1) != 0;
    const auto ttlMs = static_cast<std::uint32_t>((std::max)(0, ReadIntArg(Inst, 7u, 0)));

    const int id = se::geom3d::AddDecal(
        origin, normal, size, rotDeg, rgb, alpha, depthTest, ttlMs);
    se::vm::AddInt(id, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_WorldDrawText3D() {
    // SE_WorldDrawText3D(origin, text, scale, rgb, alpha[, riseSpeed, ttlMs])
    const char* text = ReadStringArgSafe(Inst, 1u);
    if (se::vm::GetNumParam(Inst) < 5u || !text || !*text) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float origin[3]{}, rgb[3]{};
    if (!ReadVec3Arg(Inst, 0u, origin) || !ReadVec3Arg(Inst, 3u, rgb)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float scale = ReadNumArg(Inst, 2u, 1.0f);
    const float alpha = ReadNumArg(Inst, 4u, 1.0f);
    const float riseSpeed = ReadNumArg(Inst, 5u, 0.0f);
    const auto ttlMs = static_cast<std::uint32_t>((std::max)(0, ReadIntArg(Inst, 6u, 0)));

    const int id = se::geom3d::AddText3D(origin, text, scale, rgb, alpha, riseSpeed, ttlMs);
    se::vm::AddInt(id, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_WorldClearGeom3D() {
    se::geom3d::ClearGeom3D();
    se::vm::AddBool(true, Inst);
}

// =========================================================================
// GSC / CSC Builtins: Animated Runtime Textures
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LoadAnimatedImage() {
    // SE_LoadAnimatedImage(targetGfxImage, relSheetPath, cols, rows, fps[, loopBool])
    SE_EnsureSandboxRootConfigured();
    const char* targetImg = ReadStringArgSafe(Inst, 0u);
    const char* relPath = ReadStringArgSafe(Inst, 1u);
    if (se::vm::GetNumParam(Inst) < 5u || !targetImg || !*targetImg || !relPath || !*relPath) {
        se::vm::AddBool(false, Inst);
        return;
    }
    const int cols = ReadIntArg(Inst, 2u, 1);
    const int rows = ReadIntArg(Inst, 3u, 1);
    const float fps = ReadNumArg(Inst, 4u, 12.0f);
    const bool loop = ReadIntArg(Inst, 5u, 1) != 0;

    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, kAnimImageExts, absPath, &reason)) {
        se::log::Warn("geom3d", "SE_LoadAnimatedImage rejected '%s': %s", relPath, reason.c_str());
        se::vm::AddBool(false, Inst);
        return;
    }

    const bool ok = se::geom3d::RegisterAnimatedImage(targetImg, relPath, absPath, cols, rows, fps, loop);
    se::vm::AddBool(ok, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UnloadAnimatedImage() {
    // SE_UnloadAnimatedImage(targetGfxImage)
    const char* targetImg = ReadStringArgSafe(Inst, 0u);
    if (!targetImg || !*targetImg) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::vm::AddBool(se::geom3d::UnregisterAnimatedImage(targetImg), Inst);
}

} // namespace

// =========================================================================
// Public Coordinator Entry Points
// =========================================================================

void SE_RegisterGeom3dBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;
    using se::script_reg::RegisterFeature;

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };

    // Dynamic spotlights + light curves
    regBoth("se_adddynamicspotlight",    (void*)&Builtin_SE_AddDynamicSpotLight<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_AddDynamicSpotLight<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cleardynamicspotlights", (void*)&Builtin_SE_ClearDynamicSpotLights<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_ClearDynamicSpotLights<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerMethod, "se_attachspotlight", (void*)&Method_SE_AttachSpotLight<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientMethod, "se_attachspotlight", (void*)&Method_SE_AttachSpotLight<SCRIPTINSTANCE_CLIENT>);

    // Smooth atmosphere lerping (Fog, Sun, active T5 Film Tweaks)
    regBoth("se_lerpfog",       (void*)&Builtin_SE_LerpFog<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_LerpFog<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_lerpsun",       (void*)&Builtin_SE_LerpSun<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_LerpSun<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_lerpfilmtweak", (void*)&Builtin_SE_LerpFilmTweak<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_LerpFilmTweak<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_resetfilmtweak",(void*)&Builtin_SE_ResetFilmTweak<SCRIPTINSTANCE_SERVER>,(void*)&Builtin_SE_ResetFilmTweak<SCRIPTINSTANCE_CLIENT>);

    // 3D world geometry primitives & floating 3D text
    regBoth("se_worlddrawarc",    (void*)&Builtin_SE_WorldDrawArc<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_WorldDrawArc<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_worlddrawribbon", (void*)&Builtin_SE_WorldDrawRibbon<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_WorldDrawRibbon<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_worlddrawring",   (void*)&Builtin_SE_WorldDrawRing<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_WorldDrawRing<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_worlddrawdecal",  (void*)&Builtin_SE_WorldDrawDecal<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_WorldDrawDecal<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_worlddrawtext3d", (void*)&Builtin_SE_WorldDrawText3D<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_WorldDrawText3D<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_worldcleargeom3d",(void*)&Builtin_SE_WorldClearGeom3D<SCRIPTINSTANCE_SERVER>,(void*)&Builtin_SE_WorldClearGeom3D<SCRIPTINSTANCE_CLIENT>);

    // Animated runtime textures
    regBoth("se_loadanimatedimage",   (void*)&Builtin_SE_LoadAnimatedImage<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_LoadAnimatedImage<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_unloadanimatedimage", (void*)&Builtin_SE_UnloadAnimatedImage<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_UnloadAnimatedImage<SCRIPTINSTANCE_CLIENT>);

    RegisterFeature("dynamic_spotlights");
    RegisterFeature("smooth_atmosphere_lerp");
    RegisterFeature("world_geom3d");
    RegisterFeature("animated_runtime_images");
}

void SE_Geom3dSubmitSpotLights() {
    // Lock-free atomic fast-path: zero overhead when dormant
    if (!se::geom3d::HasActiveSpotLights()) return;

    const auto spots = se::geom3d::SnapshotSpotLights();
    for (const auto& s : spots) {
        const float effIntensity = s.intensity * s.currentMultiplier;
        if (effIntensity <= 1e-4f) continue;

        float origin[3]{s.origin[0], s.origin[1], s.origin[2]};
        float forward[3]{s.dir[0], s.dir[1], s.dir[2]};
        if (s.attached) {
            if (!ResolveAttachedSpotPose(s.entNum, s.tagName, origin, forward)) {
                continue;
            }
        }
        NormalizeVec3(forward, forward);

        float right[3]{}, up[3]{};
        se::geom3d::BuildOrthonormalBasis(forward, right, up);

        const float cosOuter = std::cos((s.outerConeDeg * 0.5f) * kDegToRad);
        float cosInner = std::cos((s.innerConeDeg * 0.5f) * kDegToRad);
        if (cosInner <= cosOuter + 0.001f) {
            cosInner = (std::min)(0.9999f, cosOuter + 0.002f);
        }

        const float srgbCol[3] = {
            s.rgb[0] * effIntensity,
            s.rgb[1] * effIntensity,
            s.rgb[2] * effIntensity
        };
        const float linearCol[3] = {
            SrgbToLinear(s.rgb[0]) * effIntensity,
            SrgbToLinear(s.rgb[1]) * effIntensity,
            SrgbToLinear(s.rgb[2]) * effIntensity
        };

        if (WriteGfxSpotLightSeh(origin, forward, right, up,
                                 cosInner, cosOuter, srgbCol, linearCol, s.radius) != 0) {
            se::overlay::RecordDynamicLightSubmit();
        }
    }
}

bool SE_Geom3dHasPendingCleanup() noexcept {
    return g_hasPendingGpuCleanup.load(std::memory_order_acquire);
}

void SE_Geom3dRenderOnPresent(IDirect3DDevice9* dev, const float viewProj[16], float dtSec) {
    // Drain any cross-thread deferred texture releases on the render thread first (L5-14).
    if (dev != nullptr) {
        DrainDeferredTextureReleasesOnRenderThread();
    }

    // Lock-free atomic fast-path: zero overhead on vanilla/legacy mods
    if (!se::geom3d::HasAnyActiveItems()) return;

    if (dev != nullptr && g_boundDevice != nullptr && g_boundDevice != dev) {
        ReleaseD3DResources();
    }
    if (dev != nullptr) {
        g_boundDevice = dev;
    }

    const float clampedDt = (std::isfinite(dtSec) && dtSec > 0.0f)
        ? (std::min)(dtSec, 0.25f)
        : 0.0f;
    if (clampedDt > 0.0f) {
        se::geom3d::Tick(clampedDt);
    }

    ApplyDirtyAtmosphereLerps();

    if (dev != nullptr) {
        ProcessAnimatedImagesOnRenderThread(dev);
        RenderGeom3DPrimitives(dev, viewProj);
    }
}

void SE_Geom3dOnDeviceLost() {
    ReleaseD3DResources();
    g_boundDevice = nullptr;
}

void SE_Geom3dOnDeviceReset() {
    // Animated textures retain their decoded CPU sheetRgba buffer and will
    // lazily recreate their D3D9 frame texture on the next Present frame.
    std::lock_guard<std::mutex> lock(g_animGpuMutex);
    for (auto& kv : g_animGpuRecords) {
        kv.second.uploadedFrame = -1;
        kv.second.loadFailed = false;
    }
}

void SE_Geom3dOnImageRelease(GfxImage* image) {
    if (!image) return;
    std::lock_guard<std::mutex> lock(g_animGpuMutex);
    for (auto& kv : g_animGpuRecords) {
        if (kv.second.gfxImage == image) {
            RestoreGfxImageOnlyLocked(kv.second);
            if (kv.second.frameTex) {
                g_deferredReleaseTextures.push_back(kv.second.frameTex);
                kv.second.frameTex = nullptr;
                g_hasPendingGpuCleanup.store(true, std::memory_order_release);
            }
            kv.second.gfxImage = nullptr;
            break;
        }
    }
}

void SE_Geom3dRestoreAnimatedImageIfOwned(GfxImage* image) {
    if (!image) return;
    std::string evictedTarget;
    {
        std::lock_guard<std::mutex> lock(g_animGpuMutex);
        for (auto it = g_animGpuRecords.begin(); it != g_animGpuRecords.end(); ++it) {
            if (it->second.gfxImage == image) {
                RestoreAnimGpuRecordLocked(it->second);
                evictedTarget = it->first;
                g_animGpuRecords.erase(it);
                break;
            }
        }
    }
    if (!evictedTarget.empty()) {
        se::geom3d::UnregisterAnimatedImage(evictedTarget);
        se::geom3d::MarkAnimatedImageUnloaded(evictedTarget);
    }
}

bool SE_Geom3dReloadAnimatedImage(const char* targetId, const char* relPath,
                                  const std::filesystem::path& absPath, bool* outMatched) {
    if (outMatched) *outMatched = false;
    if (!se::geom3d::HasActiveAnimatedImages()) {
        return false;
    }

    const std::string targetLower = targetId ? ToLowerNormPath(targetId) : std::string();
    const std::string relLower = relPath ? ToLowerNormPath(relPath) : std::string();

    const auto items = se::geom3d::SnapshotAnimatedImages();
    const se::geom3d::AnimatedImageItem* found = nullptr;
    for (const auto& item : items) {
        if (item.unloadRequested) continue;
        if ((!targetLower.empty() && item.targetImageLower == targetLower) ||
            (!relLower.empty() && ToLowerNormPath(item.relPath) == relLower)) {
            found = &item;
            break;
        }
    }
    if (!found) {
        return false;
    }

    if (outMatched) *outMatched = true;

    std::ifstream ifs(absPath, std::ios::binary);
    if (!ifs.is_open() || ifs.peek() == std::ifstream::traits_type::eof()) {
        return false;
    }

    // Invalidate render-thread GPU record so ProcessAnimatedImagesOnRenderThread re-decodes the updated sheet.
    {
        std::lock_guard<std::mutex> lock(g_animGpuMutex);
        auto it = g_animGpuRecords.find(found->targetImageLower);
        if (it != g_animGpuRecords.end()) {
            RestoreAnimGpuRecordLocked(it->second);
            it->second.sheetRgba.clear();
            it->second.sheetW = it->second.sheetH = it->second.frameW = it->second.frameH = 0u;
            it->second.loadFailed = false;
            it->second.gfxImage = nullptr;
        }
    }

    return se::geom3d::RegisterAnimatedImage(
        found->targetImageLower, found->relPath, absPath,
        found->cols, found->rows, found->fps, found->loop);
}

void SE_ShutdownGeom3d(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER) return;

    // 1. Revert smooth atmosphere overrides back to captured map baselines
    const auto fog = se::geom3d::GetFogLerpState();
    if (fog.active) {
        if (fog.baselineCaptured && fog.baseMaxOpacity > 0.0001f) {
            ApplyRetailFogSeh(fog.baseStartDist, fog.baseHalfDist, fog.baseRgb, fog.baseMaxOpacity);
        } else {
            DisableRetailFogSeh();
        }
    }

    const auto sun = se::geom3d::GetSunLerpState();
    if (sun.active) {
        ResetRetailSunSeh();
    }

    const auto film = se::geom3d::GetFilmTweakLerpState();
    if (film.active || film.baselineCaptured) {
        RevertFilmTweaksToBaseline();
    }

    // 2. Restore original GfxImage textures immediately before zone unload,
    // and defer D3D9 frameTex->Release() to the render thread (L5-14).
    {
        std::lock_guard<std::mutex> lock(g_animGpuMutex);
        bool queuedAny = false;
        for (auto& kv : g_animGpuRecords) {
            RestoreGfxImageOnlyLocked(kv.second);
            if (kv.second.frameTex) {
                g_deferredReleaseTextures.push_back(kv.second.frameTex);
                kv.second.frameTex = nullptr;
                queuedAny = true;
            }
        }
        g_animGpuRecords.clear();
        if (queuedAny) {
            g_hasPendingGpuCleanup.store(true, std::memory_order_release);
        }
    }

    // 3. Clear tag atom cache & reset all core state atomically
    {
        std::lock_guard<std::mutex> lock(g_tagAtomMutex);
        g_tagAtomCache.clear();
    }

    se::geom3d::ResetAll();
}
