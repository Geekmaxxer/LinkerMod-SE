#include "stdafx.h"
#include "se_geom3d_bridge.hpp"
#include "se_render_bridge.hpp"
#include "se_render_v3_bridge.hpp"
#include "se_script_vm.hpp"

#include "../se_core/se_log.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_rtt_camera.hpp"
#include "../se_core/se_script_registry.hpp"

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

// =========================================================================
// Verified Retail Addresses (BlackOps.exe 0x00400000 - wave15_renderer.json)
// =========================================================================

using R_InitExtraCam_t = void(__cdecl*)(int configMode);
using R_IsExtraCamReady_t = int(__cdecl*)();
using R_ClearExtraCamScene_t = void*(__cdecl*)(int localClientNum);
using CL_RenderExtraCam_t = int(__cdecl*)(refdef_s* refdef, int frameTime);
using DB_FindXAssetHeader_t = XAssetHeader(__cdecl*)(XAssetType type, const char* name, bool errorIfMissing, int waitTime);

using Com_GetClientDObj_t = DObj*(__cdecl*)(int handle, int localClientNum);
using Com_GetServerDObj_t = DObj*(__cdecl*)(int entnum);
using DObjGetBoneIndex_t = int(__cdecl*)(DObj* obj, unsigned short name, unsigned char* index, int modelIndex);
using SL_FindLowercaseString_t = unsigned int(__cdecl*)(const char* str, int inst);

constexpr std::uintptr_t kR_InitExtraCamAddr = 0x006CEB30u;
constexpr std::uintptr_t kR_IsExtraCamReadyAddr = 0x006CEC00u;
constexpr std::uintptr_t kR_ClearExtraCamSceneAddr = 0x006C7EC0u;
constexpr std::uintptr_t kCL_RenderExtraCamAddr = 0x00629770u;

const auto kR_InitExtraCam = reinterpret_cast<R_InitExtraCam_t>(kR_InitExtraCamAddr);
const auto kR_IsExtraCamReady = reinterpret_cast<R_IsExtraCamReady_t>(kR_IsExtraCamReadyAddr);
const auto kR_ClearExtraCamScene = reinterpret_cast<R_ClearExtraCamScene_t>(kR_ClearExtraCamSceneAddr);
const auto kCL_RenderExtraCam = reinterpret_cast<CL_RenderExtraCam_t>(kCL_RenderExtraCamAddr);
const auto kDB_FindXAssetHeader = reinterpret_cast<DB_FindXAssetHeader_t>(0x00699370u);

const auto kCom_GetClientDObj = reinterpret_cast<Com_GetClientDObj_t>(0x00501850u);
const auto kCom_GetServerDObj = reinterpret_cast<Com_GetServerDObj_t>(0x0047E340u);
const auto kDObjGetBoneIndex = reinterpret_cast<DObjGetBoneIndex_t>(0x005F8A90u);
const auto kSL_FindLowercaseString = reinterpret_cast<SL_FindLowercaseString_t>(0x0055ABF0u);

constexpr std::uintptr_t kClientConnStateAddr = 0x02910164u;
constexpr std::uintptr_t kCgArrayPtrAddr = 0x02FF5354u;
constexpr std::size_t kCgExtraCamEntityOffset = 0xA46CCu;
constexpr int kEntityNumNone = 1023;
constexpr std::uintptr_t kCgEntitiesPtrAddr = 0x02FF6684u;
constexpr std::uintptr_t kSceneViewInfoCountAddr = 0x0396EECCu;
constexpr std::uintptr_t kExtraCamWidthAddr = 0x0460C144u;
constexpr std::uintptr_t kExtraCamHeightAddr = 0x0460C148u;
constexpr std::uintptr_t kGfxRenderTargetMissileCamImageAddr = 0x045EB3A0u;
constexpr std::uintptr_t kGfxRenderTargetMissileCamWidthAddr = 0x045EB3ACu;
constexpr std::uintptr_t kGfxRenderTargetMissileCamHeightAddr = 0x045EB3AEu;

// Verified refdef_s byte offsets (wave15_renderer.json)
constexpr std::size_t kRefdefX = 0x00u;
constexpr std::size_t kRefdefY = 0x04u;
constexpr std::size_t kRefdefWidth = 0x08u;
constexpr std::size_t kRefdefHeight = 0x0Cu;
constexpr std::size_t kRefdefTanHalfFovX = 0x10u;
constexpr std::size_t kRefdefTanHalfFovY = 0x14u;
constexpr std::size_t kRefdefFovX = 0x18u;
constexpr std::size_t kRefdefViewOrg = 0x20u;
constexpr std::size_t kRefdefViewAxis = 0x34u;
constexpr std::size_t kRefdefTime = 0x58u;
constexpr std::size_t kRefdefZNear = 0x5Cu;
constexpr std::size_t kRefdefUseScissorViewport = 0x183A0u;
constexpr std::size_t kRefdefLocalClientNum = 0x183A4u;
constexpr std::size_t kRefdefIsExtraCam = 0x184E1u;
constexpr std::size_t kRefdefCopyBytes = 0x18540u;

// Static aligned staging buffer (~100 KB) to avoid stack allocation of refdef_s.
alignas(16) std::uint8_t g_extraCamRefdefBuf[0x18600u]{};

// =========================================================================
// Bridge State
// =========================================================================

std::atomic<bool> g_hooksInstalled{false};
std::atomic<bool> g_extraCamVerified{false};
std::atomic<bool> g_deviceLost{false};
std::atomic<bool> g_hasGpuResources{false};
std::atomic<bool> g_pendingGpuCleanup{false};
std::atomic<bool> g_hasPendingCapture{false};

std::mutex g_pendingMutex;
std::string g_pendingCaptureKey;

std::mutex g_tagAtomMutex;
std::unordered_map<std::string, std::uint16_t> g_tagAtomCache;

struct BoundGfxImageState {
    std::string assetName;
    GfxImage* gfxImage = nullptr;
    IDirect3DBaseTexture9* origTex = nullptr;
    std::uint16_t origW = 0u;
    std::uint16_t origH = 0u;
    char origLevels = 0;
    bool active = false;
};

struct RttGpuEntry {
    IDirect3DTexture9* tex = nullptr;
    UINT width = 0u;
    UINT height = 0u;
    D3DFORMAT format = D3DFMT_UNKNOWN;
    std::uint64_t generation = 0u;
    bool hasValidCapture = false;
    BoundGfxImageState bound;
};

std::mutex g_gpuMutex;
std::unordered_map<std::string, RttGpuEntry> g_camGpu;
IDirect3DDevice9* g_boundDevice = nullptr;
IDirect3DStateBlock9* g_rttStateBlock = nullptr;
std::uint64_t g_lastObservedResetEpoch = 0u;

struct RttQuadVertex {
    float x, y, z, rhw;
    D3DCOLOR color;
    float u, v;
};
constexpr DWORD kRttQuadFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

struct DObjAnimMatRaw {
    float quat[4];
    float trans[3];
    float transWeight;
};

// =========================================================================
// Pure-POD SEH Helpers (No C++ destructors inside __try frames)
// =========================================================================

static bool IsFinite3Raw(const float v[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

static int QueryExtraCamReadySeh() {
    __try {
        return kR_IsExtraCamReady() != 0 ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int InitExtraCamIfNeededSeh() {
    __try {
        if (kR_IsExtraCamReady() != 0) {
            return 1;
        }
        // Mode 2 allocates 0.6x backbuffer (high clarity for up to 1024px RTT cameras).
        kR_InitExtraCam(2);
        if (kR_IsExtraCamReady() != 0) {
            return 1;
        }
        // Fallback to mode 1 (256x256) if display-scaled allocation failed.
        kR_InitExtraCam(1);
        return kR_IsExtraCamReady() != 0 ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int QueryMissileCamTextureSeh(IDirect3DTexture9** outTex) {
    if (!outTex) return 0;
    *outTex = nullptr;
    __try {
        auto* const* slot = reinterpret_cast<GfxImage* const*>(kGfxRenderTargetMissileCamImageAddr);
        GfxImage* img = slot ? *slot : nullptr;
        if (!img || !img->texture.map) return 0;
        *outTex = img->texture.map;
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outTex = nullptr;
        return 0;
    }
}

static int CanSubmitExtraCamNowSeh() {
    __try {
        const int connState = *reinterpret_cast<const int*>(kClientConnStateAddr);
        if (connState != 10) return 0; // Require CA_ACTIVE

        const auto* cg = *reinterpret_cast<const std::uint8_t* const*>(kCgArrayPtrAddr);
        if (!cg) return 0;

        // Do not conflict if retail stock ExtraCam (e.g. Valkyrie / Camera Spike) is active.
        const int stockExtraCamEnt = *reinterpret_cast<const int*>(cg + kCgExtraCamEntityOffset);
        if (stockExtraCamEnt != kEntityNumNone) return 0;

        // Main scene must have submitted exactly 1 viewInfo so ExtraCam occupies slot [1].
        const int viewInfoCount = *reinterpret_cast<const int*>(kSceneViewInfoCountAddr);
        if (viewInfoCount != 1) return 0;

        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static void QueryExtraCamRtDimensionsSeh(std::uint32_t fallbackW, std::uint32_t fallbackH,
                                         std::uint32_t* outW, std::uint32_t* outH) {
    std::uint32_t w = fallbackW;
    std::uint32_t h = fallbackH;
    __try {
        const std::uint32_t ecW = *reinterpret_cast<const std::uint32_t*>(kExtraCamWidthAddr);
        const std::uint32_t ecH = *reinterpret_cast<const std::uint32_t*>(kExtraCamHeightAddr);
        if (ecW >= 64u && ecW <= 4096u && ecH >= 64u && ecH <= 4096u) {
            w = ecW;
            h = ecH;
        } else {
            const std::uint16_t rtW = *reinterpret_cast<const std::uint16_t*>(kGfxRenderTargetMissileCamWidthAddr);
            const std::uint16_t rtH = *reinterpret_cast<const std::uint16_t*>(kGfxRenderTargetMissileCamHeightAddr);
            if (rtW >= 64u && rtH >= 64u) {
                w = rtW;
                h = rtH;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        w = fallbackW;
        h = fallbackH;
    }
    *outW = w;
    *outH = h;
}

static int CopyAndSubmitExtraCamSeh(const void* mainRefdefPtr,
                                    std::uint32_t rtW, std::uint32_t rtH,
                                    float fovX, float tanHalfFovX, float tanHalfFovY,
                                    const float vieworg[3], const float viewaxis[3][3]) {
    if (!mainRefdefPtr) return 0;
    __try {
        std::memcpy(g_extraCamRefdefBuf, mainRefdefPtr, kRefdefCopyBytes);

        std::uint32_t zero = 0u;
        std::memcpy(g_extraCamRefdefBuf + kRefdefX, &zero, sizeof(zero));
        std::memcpy(g_extraCamRefdefBuf + kRefdefY, &zero, sizeof(zero));
        std::memcpy(g_extraCamRefdefBuf + kRefdefWidth, &rtW, sizeof(rtW));
        std::memcpy(g_extraCamRefdefBuf + kRefdefHeight, &rtH, sizeof(rtH));
        std::memcpy(g_extraCamRefdefBuf + kRefdefTanHalfFovX, &tanHalfFovX, sizeof(tanHalfFovX));
        std::memcpy(g_extraCamRefdefBuf + kRefdefTanHalfFovY, &tanHalfFovY, sizeof(tanHalfFovY));
        std::memcpy(g_extraCamRefdefBuf + kRefdefFovX, &fovX, sizeof(fovX));
        std::memcpy(g_extraCamRefdefBuf + kRefdefViewOrg, vieworg, sizeof(float) * 3u);
        std::memcpy(g_extraCamRefdefBuf + kRefdefViewAxis, viewaxis, sizeof(float) * 9u);

        float zNear = 4.0f;
        std::memcpy(&zNear, g_extraCamRefdefBuf + kRefdefZNear, sizeof(zNear));
        if (!std::isfinite(zNear) || zNear < 1.0f) {
            zNear = 4.0f;
            std::memcpy(g_extraCamRefdefBuf + kRefdefZNear, &zNear, sizeof(zNear));
        }

        g_extraCamRefdefBuf[kRefdefUseScissorViewport] = 0u;
        std::int32_t localClientNum = 0;
        std::memcpy(g_extraCamRefdefBuf + kRefdefLocalClientNum, &localClientNum, sizeof(localClientNum));
        g_extraCamRefdefBuf[kRefdefIsExtraCam] = 1u;

        std::int32_t frameTime = 0;
        std::memcpy(&frameTime, g_extraCamRefdefBuf + kRefdefTime, sizeof(frameTime));

        kR_ClearExtraCamScene(0);
        kCL_RenderExtraCam(reinterpret_cast<refdef_s*>(g_extraCamRefdefBuf), frameTime);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int TryReadEntityPoseSeh(int entNum, float outOrigin[3], float outAngles[3]) {
    if (entNum < 0 || entNum >= MAX_GENTITIES || !outOrigin || !outAngles) return 0;
    __try {
        const std::int32_t connState = *reinterpret_cast<const std::int32_t*>(kClientConnStateAddr);
        if (connState == 10) {
            const auto* cgEnts = *reinterpret_cast<const std::uint8_t* const*>(kCgEntitiesPtrAddr);
            if (cgEnts) {
                const std::uint8_t* cent = cgEnts + static_cast<std::size_t>(entNum) * 0x31Cu;
                if ((cent[0x310u] & 2u) != 0u) {
                    const auto* org = reinterpret_cast<const float*>(cent + 0x24u);
                    const auto* ang = reinterpret_cast<const float*>(cent + 0x30u);
                    if (IsFinite3Raw(org)) {
                        outOrigin[0] = org[0];
                        outOrigin[1] = org[1];
                        outOrigin[2] = org[2];
                        if (IsFinite3Raw(ang)) {
                            outAngles[0] = ang[0];
                            outAngles[1] = ang[1];
                            outAngles[2] = ang[2];
                        } else {
                            outAngles[0] = outAngles[1] = outAngles[2] = 0.0f;
                        }
                        return 1;
                    }
                }
            }
        }
        const auto* gent = reinterpret_cast<const std::uint8_t*>(&g_entities[entNum]);
        if (gent[0xDDu] != 0u) {
            const auto* org = reinterpret_cast<const float*>(gent + 0x11Cu);
            const auto* ang = reinterpret_cast<const float*>(gent + 0x128u);
            if (IsFinite3Raw(org)) {
                outOrigin[0] = org[0];
                outOrigin[1] = org[1];
                outOrigin[2] = org[2];
                if (IsFinite3Raw(ang)) {
                    outAngles[0] = ang[0];
                    outAngles[1] = ang[1];
                    outAngles[2] = ang[2];
                } else {
                    outAngles[0] = outAngles[1] = outAngles[2] = 0.0f;
                }
                return 1;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

static int TryReadBoneOriginSeh(int entNum, std::uint16_t tagAtom, const float entOrg[3], float outOrigin[3]) {
    if (entNum < 0 || entNum >= MAX_GENTITIES || tagAtom == 0u || !entOrg || !outOrigin) return 0;
    __try {
        DObj* dobj = kCom_GetClientDObj(entNum, 0);
        if (!dobj || dobj->locked != 0) {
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
        if (!IsFinite3Raw(t)) return 0;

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

std::uint16_t LookupTagAtom(const std::string& tagLower) {
    if (tagLower.empty()) return 0u;
    {
        std::lock_guard<std::mutex> lock(g_tagAtomMutex);
        auto it = g_tagAtomCache.find(tagLower);
        if (it != g_tagAtomCache.end()) {
            return it->second;
        }
    }
    const unsigned int raw = kSL_FindLowercaseString(tagLower.c_str(), 0);
    const std::uint16_t atom = static_cast<std::uint16_t>(raw & 0xFFFFu);
    if (atom != 0u) {
        std::lock_guard<std::mutex> lock(g_tagAtomMutex);
        if (g_tagAtomCache.size() < 256u) {
            g_tagAtomCache.emplace(tagLower, atom);
        }
    }
    return atom;
}

// =========================================================================
// GPU Resource Management Helpers (Render Thread / g_gpuMutex)
// =========================================================================

void RestoreBoundImageLocked(BoundGfxImageState& bound) {
    if (bound.active && bound.gfxImage) {
        bound.gfxImage->texture.basemap = bound.origTex;
        bound.gfxImage->width = bound.origW;
        bound.gfxImage->height = bound.origH;
        bound.gfxImage->levelCount = bound.origLevels;
    }
    bound.gfxImage = nullptr;
    bound.origTex = nullptr;
    bound.origW = 0u;
    bound.origH = 0u;
    bound.origLevels = 0;
    bound.assetName.clear();
    bound.active = false;
}

void ReleaseGpuEntryLocked(RttGpuEntry& entry) {
    RestoreBoundImageLocked(entry.bound);
    if (entry.tex) {
        entry.tex->Release();
        entry.tex = nullptr;
    }
    entry.width = 0u;
    entry.height = 0u;
    entry.format = D3DFMT_UNKNOWN;
    entry.hasValidCapture = false;
}

void ReleaseAllRttGpuResourcesLocked() {
    for (auto& kv : g_camGpu) {
        ReleaseGpuEntryLocked(kv.second);
    }
    g_camGpu.clear();
    if (g_rttStateBlock) {
        g_rttStateBlock->Release();
        g_rttStateBlock = nullptr;
    }
    g_hasGpuResources.store(false, std::memory_order_release);
}

bool EnsureCameraRtTextureLocked(IDirect3DDevice9* dev, RttGpuEntry& entry,
                                 UINT width, UINT height, D3DFORMAT preferredFmt,
                                 std::uint64_t generation) {
    if (!dev || width == 0u || height == 0u) return false;
    if (entry.tex &&
        entry.width == width &&
        entry.height == height &&
        entry.generation == generation &&
        (entry.format == preferredFmt || preferredFmt == D3DFMT_UNKNOWN)) {
        return true;
    }

    // Restore any bound GfxImage before releasing old texture.
    RestoreBoundImageLocked(entry.bound);
    if (entry.tex) {
        entry.tex->Release();
        entry.tex = nullptr;
    }
    entry.hasValidCapture = false;

    D3DFORMAT chosenFmt = (preferredFmt != D3DFMT_UNKNOWN) ? preferredFmt : D3DFMT_A8R8G8B8;
    IDirect3DTexture9* created = nullptr;
    HRESULT hr = dev->CreateTexture(
        width, height, 1, D3DUSAGE_RENDERTARGET, chosenFmt, D3DPOOL_DEFAULT, &created, nullptr);
    if (FAILED(hr) || !created) {
        chosenFmt = D3DFMT_A8R8G8B8;
        hr = dev->CreateTexture(
            width, height, 1, D3DUSAGE_RENDERTARGET, chosenFmt, D3DPOOL_DEFAULT, &created, nullptr);
    }
    if (FAILED(hr) || !created) {
        se::log::Warn("render_v3", "CreateTexture failed for RTT camera (%ux%u) hr=0x%08X",
                      width, height, static_cast<unsigned int>(hr));
        return false;
    }

    entry.tex = created;
    entry.width = width;
    entry.height = height;
    entry.format = chosenFmt;
    entry.generation = generation;
    g_hasGpuResources.store(true, std::memory_order_release);
    return true;
}

void SyncCameraImageBindLocked(const se::rtt::CameraState& cam, RttGpuEntry& entry) {
    if (cam.boundImageName.empty() || !entry.tex || !entry.hasValidCapture) {
        if (entry.bound.active) {
            RestoreBoundImageLocked(entry.bound);
        }
        return;
    }

    if (entry.bound.active &&
        entry.bound.assetName == cam.boundImageName &&
        entry.bound.gfxImage != nullptr) {
        if (entry.bound.gfxImage->texture.map != entry.tex) {
            entry.bound.gfxImage->texture.map = entry.tex;
            entry.bound.gfxImage->width = static_cast<std::uint16_t>(entry.width);
            entry.bound.gfxImage->height = static_cast<std::uint16_t>(entry.height);
            entry.bound.gfxImage->levelCount = 1;
        }
        return;
    }

    // Target image changed: restore previous binding first.
    if (entry.bound.active) {
        RestoreBoundImageLocked(entry.bound);
    }

    XAssetHeader hdr = kDB_FindXAssetHeader(ASSET_TYPE_IMAGE, cam.boundImageName.c_str(), false, 0);
    GfxImage* img = hdr.image;
    if (!img || !img->name || img->name[0] == '$') {
        return;
    }

    // Prevent two RTT entries from double-capturing the same GfxImage original texture.
    for (auto& kv : g_camGpu) {
        if (&kv.second != &entry && kv.second.bound.active && kv.second.bound.gfxImage == img) {
            RestoreBoundImageLocked(kv.second.bound);
        }
    }

    entry.bound.assetName = cam.boundImageName;
    entry.bound.gfxImage = img;
    entry.bound.origTex = img->texture.basemap;
    entry.bound.origW = img->width;
    entry.bound.origH = img->height;
    entry.bound.origLevels = img->levelCount;
    entry.bound.active = true;

    img->texture.map = entry.tex;
    img->width = static_cast<std::uint16_t>(entry.width);
    img->height = static_cast<std::uint16_t>(entry.height);
    img->levelCount = 1;
}

void DrawCameraOverlayQuad(IDirect3DDevice9* dev, float x, float y, float w, float h,
                           float alpha, IDirect3DTexture9* tex) {
    if (!dev || !tex || w <= 0.0f || h <= 0.0f || alpha <= 0.0f) return;
    const float clampedAlpha = (alpha < 0.0f) ? 0.0f : ((alpha > 1.0f) ? 1.0f : alpha);
    const DWORD aByte = static_cast<DWORD>(clampedAlpha * 255.0f + 0.5f);
    const D3DCOLOR color = D3DCOLOR_ARGB(aByte, 255u, 255u, 255u);

    const RttQuadVertex verts[4] = {
        {x - 0.5f,     y - 0.5f,     0.0f, 1.0f, color, 0.0f, 0.0f},
        {x + w - 0.5f, y - 0.5f,     0.0f, 1.0f, color, 1.0f, 0.0f},
        {x - 0.5f,     y + h - 0.5f, 0.0f, 1.0f, color, 0.0f, 1.0f},
        {x + w - 0.5f, y + h - 0.5f, 0.0f, 1.0f, color, 1.0f, 1.0f},
    };

    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(kRttQuadFvf);
    dev->SetTexture(0, tex);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, verts, sizeof(RttQuadVertex));
    dev->SetTexture(0, nullptr);
}

// =========================================================================
// Script Argument Helpers
// =========================================================================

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

bool ReadVec3ArgSafe(scriptInstance_t inst, unsigned int idx, float outVec[3]) {
    if (se::vm::GetNumParam(inst) <= idx ||
        se::vm::GetType(idx, inst) != se::vm::kVarVector) {
        return false;
    }
    se::vm::GetVector(idx, outVec, inst);
    return IsFinite3Raw(outVec);
}

int ReadEntNumArg(scriptInstance_t inst, unsigned int idx) {
    if (se::vm::GetNumParam(inst) <= idx) return -1;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) {
        const int entNum = se::vm::GetInt(idx, inst);
        if (entNum < 0 || entNum >= MAX_GENTITIES) return -1;
        if (inst == SCRIPTINSTANCE_SERVER) {
            const auto* gent = reinterpret_cast<const std::uint8_t*>(&g_entities[entNum]);
            if (gent[0xDDu] == 0u) return -1;
        }
        return entNum;
    }
    if (t == se::vm::kVarPointer) {
        const unsigned int objId = se::vm::GetObject(idx, inst);
        if (objId == 0u || se::vm::GetObjectType(inst, objId) != se::vm::kObjTypeEntity) {
            return -1;
        }
        const scr_entref_t ref = se::vm::GetEntityRef(idx, inst);
        if (ref.classnum != 0u || ref.entnum >= MAX_GENTITIES) {
            return -1;
        }
        const int entNum = static_cast<int>(ref.entnum);
        if (inst == SCRIPTINSTANCE_SERVER) {
            const auto* gent = reinterpret_cast<const std::uint8_t*>(&g_entities[entNum]);
            if (gent[0xDDu] == 0u) return -1;
        }
        return entNum;
    }
    return -1;
}

// =========================================================================
// GSC / CSC Builtins (Wave 15A: RTT Secondary 3D Cameras)
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_CreateCameraRT() {
    const char* id = ReadStringArgSafe(Inst, 0u);
    if (se::vm::GetNumParam(Inst) < 4 || !id || !*id) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int width = ReadIntArg(Inst, 1u, 256);
    const int height = ReadIntArg(Inst, 2u, 256);
    const float fov = ReadNumArg(Inst, 3u, se::rtt::kDefaultFov);
    const int fpsLimit = ReadIntArg(Inst, 4u, 0);
    const bool ok = se::rtt::CreateCamera(id, width, height, fov, fpsLimit);
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetCameraRTPose() {
    const char* id = ReadStringArgSafe(Inst, 0u);
    float origin[3]{};
    float angles[3]{};
    if (se::vm::GetNumParam(Inst) < 3 || !id || !*id ||
        !ReadVec3ArgSafe(Inst, 1u, origin) ||
        !ReadVec3ArgSafe(Inst, 2u, angles)) {
        se::vm::AddInt(0, Inst);
        return;
    }

    bool hasFov = false;
    float fov = se::rtt::kDefaultFov;
    if (se::vm::GetNumParam(Inst) >= 4) {
        const int t = se::vm::GetType(3u, Inst);
        if (t == se::vm::kVarFloat || t == se::vm::kVarInteger) {
            const float candidate = ReadNumArg(Inst, 3u, se::rtt::kDefaultFov);
            if (std::isfinite(candidate)) {
                hasFov = true;
                fov = candidate;
            }
        }
    }
    const bool ok = se::rtt::SetPose(id, origin, angles, hasFov, fov);
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AttachCameraRT() {
    const char* id = ReadStringArgSafe(Inst, 0u);
    if (se::vm::GetNumParam(Inst) < 2 || !id || !*id) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int entNum = ReadEntNumArg(Inst, 1u);
    if (entNum < 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* tagName = ReadStringArgSafe(Inst, 2u);
    if (!tagName) tagName = "";

    float offset[3]{0.0f, 0.0f, 0.0f};
    const float* offsetPtr = nullptr;
    if (ReadVec3ArgSafe(Inst, 3u, offset)) {
        offsetPtr = offset;
    }

    float angles[3]{0.0f, 0.0f, 0.0f};
    const float* anglesPtr = nullptr;
    if (ReadVec3ArgSafe(Inst, 4u, angles)) {
        anglesPtr = angles;
    }

    const bool ok = se::rtt::AttachCamera(id, entNum, tagName, offsetPtr, anglesPtr);
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_BindCameraRTToImage() {
    const char* id = ReadStringArgSafe(Inst, 0u);
    if (!id || !*id) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* targetImg = ReadStringArgSafe(Inst, 1u);
    if (!targetImg) targetImg = "";
    const bool ok = se::rtt::BindToImage(id, targetImg);
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OverlayCameraRT() {
    const char* id = ReadStringArgSafe(Inst, 0u);
    if (se::vm::GetNumParam(Inst) < 5 || !id || !*id) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float x = ReadNumArg(Inst, 1u, 0.0f);
    const float y = ReadNumArg(Inst, 2u, 0.0f);
    const float w = ReadNumArg(Inst, 3u, 0.0f);
    const float h = ReadNumArg(Inst, 4u, 0.0f);
    const float alpha = ReadNumArg(Inst, 5u, 1.0f);
    const int zOrder = ReadIntArg(Inst, 6u, 0);
    const bool ok = se::rtt::SetOverlay(id, x, y, w, h, alpha, zOrder);
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_DestroyCameraRT() {
    const char* id = ReadStringArgSafe(Inst, 0u);
    if (!id || !*id) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const bool ok = se::rtt::DestroyCamera(id);
    if (ok && !se::rtt::HasActiveCameras()) {
        g_pendingGpuCleanup.store(true, std::memory_order_release);
    }
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetCameraRTStats() {
    se::rtt::CameraState snap{};
    bool found = false;
    const char* id = ReadStringArgSafe(Inst, 0u);
    if (id && *id) {
        found = se::rtt::GetCameraSnapshot(id, snap);
    }
    const int extraCamReady = g_extraCamVerified.load(std::memory_order_acquire)
        ? QueryExtraCamReadySeh()
        : 0;

    se::vm::MakeArray(Inst);
    se::vm::AddArrayKeyInt("active", found ? 1 : 0, Inst);
    se::vm::AddArrayKeyInt("width", found ? snap.width : 0, Inst);
    se::vm::AddArrayKeyInt("height", found ? snap.height : 0, Inst);
    se::vm::AddArrayKeyInt("frames_rendered", found ? static_cast<int>(snap.framesRendered) : 0, Inst);
    se::vm::AddArrayKeyInt("extracam_ready", extraCamReady, Inst);
}

} // namespace

// =========================================================================
// Public Bridge Entry Points
// =========================================================================

void SE_InstallRenderV3Hooks() {
    if (g_hooksInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    static constexpr std::uint8_t kExpRInitExtraCam[16] = {
        0x80, 0x3D, 0x50, 0xC1, 0x60, 0x04, 0x00, 0x75,
        0x60, 0xA1, 0xC8, 0xFE, 0x47, 0x02, 0x80, 0x78
    };
    static constexpr std::uint8_t kExpRIsExtraCamReady[16] = {
        0x80, 0x3D, 0x50, 0xC1, 0x60, 0x04, 0x00, 0x74,
        0x0F, 0x83, 0x3D, 0xA0, 0xB3, 0x5E, 0x04, 0x00
    };
    static constexpr std::uint8_t kExpRClearExtraCamScene[16] = {
        0x8B, 0x44, 0x24, 0x04, 0x53, 0x56, 0x33, 0xDB,
        0x57, 0xA3, 0x94, 0xF7, 0xB1, 0x03, 0x89, 0x1D
    };
    static constexpr std::uint8_t kExpCLRenderExtraCam[16] = {
        0x8B, 0x44, 0x24, 0x04, 0xF3, 0x0F, 0x10, 0x40,
        0x20, 0xF3, 0x0F, 0x11, 0x05, 0xE8, 0x75, 0xEE
    };

    const bool okInit = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kR_InitExtraCamAddr), kExpRInitExtraCam, sizeof(kExpRInitExtraCam));
    const bool okReady = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kR_IsExtraCamReadyAddr), kExpRIsExtraCamReady, sizeof(kExpRIsExtraCamReady));
    const bool okClear = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kR_ClearExtraCamSceneAddr), kExpRClearExtraCamScene, sizeof(kExpRClearExtraCamScene));
    const bool okRender = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kCL_RenderExtraCamAddr), kExpCLRenderExtraCam, sizeof(kExpCLRenderExtraCam));

    const bool allVerified = okInit && okReady && okClear && okRender;
    g_extraCamVerified.store(allVerified, std::memory_order_release);

    if (allVerified) {
        se::log::Info("render_v3",
            "Wave 15A ExtraCam signatures verified (init=%d ready=%d clear=%d render=%d)",
            okInit ? 1 : 0, okReady ? 1 : 0, okClear ? 1 : 0, okRender ? 1 : 0);
    } else {
        se::log::Error("render_v3",
            "Wave 15A ExtraCam signature verification FAILED (init=%d ready=%d clear=%d render=%d) - fail-closed",
            okInit ? 1 : 0, okReady ? 1 : 0, okClear ? 1 : 0, okRender ? 1 : 0);
    }
}

void SE_RegisterRenderV3Builtins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };

    regBoth("se_createcamerart",      (void*)&Builtin_SE_CreateCameraRT<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_CreateCameraRT<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setcamerartpose",     (void*)&Builtin_SE_SetCameraRTPose<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_SetCameraRTPose<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_attachcamerart",      (void*)&Builtin_SE_AttachCameraRT<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_AttachCameraRT<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_bindcamerarttoimage", (void*)&Builtin_SE_BindCameraRTToImage<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_BindCameraRTToImage<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_overlaycamerart",     (void*)&Builtin_SE_OverlayCameraRT<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_OverlayCameraRT<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_destroycamerart",     (void*)&Builtin_SE_DestroyCameraRT<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_DestroyCameraRT<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getcamerartstats",    (void*)&Builtin_SE_GetCameraRTStats<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_GetCameraRTStats<SCRIPTINSTANCE_CLIENT>);

    se::script_reg::RegisterFeature("rtt_cameras");
}

void SE_RttSubmitExtraCamOnMainFrame(const void* mainRefdefPtr, std::uint64_t nowMs) {
    // Lock-free zero-overhead skip when no RTT cameras are active.
    if (!se::rtt::HasActiveCameras()) {
        return;
    }
    if (!mainRefdefPtr || !g_extraCamVerified.load(std::memory_order_acquire) ||
        g_deviceLost.load(std::memory_order_acquire)) {
        return;
    }
    if (CanSubmitExtraCamNowSeh() == 0) {
        return;
    }
    if (InitExtraCamIfNeededSeh() == 0) {
        return;
    }

    std::string chosenId;
    if (!se::rtt::SelectNextCameraToRender(nowMs, chosenId)) {
        return;
    }

    se::rtt::CameraState cam{};
    if (!se::rtt::GetCameraSnapshot(chosenId, cam)) {
        return;
    }

    float finalOrigin[3] = {cam.origin[0], cam.origin[1], cam.origin[2]};
    float finalAngles[3] = {cam.angles[0], cam.angles[1], cam.angles[2]};

    if (cam.attachedEntNum >= 0) {
        float entOrigin[3]{};
        float entAngles[3]{};
        if (TryReadEntityPoseSeh(cam.attachedEntNum, entOrigin, entAngles) != 0) {
            float baseOrigin[3] = {entOrigin[0], entOrigin[1], entOrigin[2]};
            if (!cam.attachTag.empty()) {
                const std::uint16_t atom = LookupTagAtom(cam.attachTag);
                float boneOrigin[3]{};
                if (atom != 0u && TryReadBoneOriginSeh(cam.attachedEntNum, atom, entOrigin, boneOrigin) != 0) {
                    baseOrigin[0] = boneOrigin[0];
                    baseOrigin[1] = boneOrigin[1];
                    baseOrigin[2] = boneOrigin[2];
                }
            }
            se::rtt::ComputeAttachedWorldPose(
                baseOrigin, entAngles, cam.attachOffset, cam.attachAngles,
                finalOrigin, finalAngles);
        }
    }

    float viewAxis[3][3]{};
    se::rtt::AnglesToViewAxis(finalAngles, viewAxis);

    float tanHalfFovX = 0.0f;
    float tanHalfFovY = 0.0f;
    se::rtt::ComputeTanHalfFov(cam.fov, cam.width, cam.height, tanHalfFovX, tanHalfFovY);

    std::uint32_t rtW = static_cast<std::uint32_t>(cam.width);
    std::uint32_t rtH = static_cast<std::uint32_t>(cam.height);
    QueryExtraCamRtDimensionsSeh(rtW, rtH, &rtW, &rtH);

    if (CopyAndSubmitExtraCamSeh(
            mainRefdefPtr, rtW, rtH, cam.fov, tanHalfFovX, tanHalfFovY, finalOrigin, viewAxis) != 0) {
        {
            std::lock_guard<std::mutex> lock(g_pendingMutex);
            g_pendingCaptureKey = se::rtt::NormalizeCameraKey(cam.id);
        }
        g_hasPendingCapture.store(true, std::memory_order_release);
    }
}

bool SE_RttNeedsPresentWork() noexcept {
    return se::rtt::HasActiveCameras() ||
           g_hasGpuResources.load(std::memory_order_acquire) ||
           g_pendingGpuCleanup.load(std::memory_order_acquire);
}

void SE_RttCaptureAndDrawOnPresent(IDirect3DDevice9* dev) {
    if (!dev || g_deviceLost.load(std::memory_order_acquire)) {
        return;
    }

    // Lock-free fast-path when dormant and no stale GPU resources or pending cleanups remain.
    if (!SE_RttNeedsPresentWork()) {
        return;
    }

    const std::uint64_t currentEpoch = se::rtt::GetResetEpoch();
    const bool needCleanup = g_pendingGpuCleanup.exchange(false, std::memory_order_acq_rel);
    const bool hasActive = se::rtt::HasActiveCameras();

    {
        std::lock_guard<std::mutex> lock(g_gpuMutex);
        if (needCleanup || !hasActive || currentEpoch != g_lastObservedResetEpoch ||
            (g_boundDevice != nullptr && g_boundDevice != dev)) {
            ReleaseAllRttGpuResourcesLocked();
            g_lastObservedResetEpoch = currentEpoch;
        }
        g_boundDevice = dev;
    }

    if (!hasActive) {
        return;
    }

    const auto cameras = se::rtt::SnapshotAllCameras();
    std::unordered_map<std::string, const se::rtt::CameraState*> activeByKey;
    activeByKey.reserve(cameras.size());
    for (const auto& cam : cameras) {
        activeByKey.emplace(se::rtt::NormalizeCameraKey(cam.id), &cam);
    }

    std::string captureKey;
    const bool doCapture = g_hasPendingCapture.exchange(false, std::memory_order_acq_rel);
    if (doCapture) {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        captureKey = g_pendingCaptureKey;
        g_pendingCaptureKey.clear();
    }

    std::string capturedCamIdForStats;

    struct PendingOverlayDraw {
        IDirect3DTexture9* tex = nullptr;
        float rect[4]{0.0f, 0.0f, 0.0f, 0.0f};
        float alpha = 1.0f;
        int zOrder = 0;
        std::string id;
    };
    std::vector<PendingOverlayDraw> overlayDraws;

    {
        std::unique_lock<std::mutex> lock(g_gpuMutex);

        // 1. Prune GPU textures / GfxImage bindings for cameras that were destroyed.
        for (auto it = g_camGpu.begin(); it != g_camGpu.end(); ) {
            if (activeByKey.find(it->first) == activeByKey.end()) {
                ReleaseGpuEntryLocked(it->second);
                it = g_camGpu.erase(it);
            } else {
                ++it;
            }
        }

        // 2. Capture $missilecam (RT 22) into the scheduled camera's D3DPOOL_DEFAULT texture.
        if (doCapture && !captureKey.empty()) {
            auto camIt = activeByKey.find(captureKey);
            if (camIt != activeByKey.end()) {
                const se::rtt::CameraState& cam = *camIt->second;
                IDirect3DTexture9* missileTex = nullptr;
                if (QueryMissileCamTextureSeh(&missileTex) != 0 && missileTex != nullptr) {
                    IDirect3DSurface9* srcSurf = nullptr;
                    if (SUCCEEDED(missileTex->GetSurfaceLevel(0, &srcSurf)) && srcSurf != nullptr) {
                        D3DSURFACE_DESC srcDesc{};
                        srcSurf->GetDesc(&srcDesc);

                        auto& gpu = g_camGpu[captureKey];
                        if (EnsureCameraRtTextureLocked(
                                dev, gpu,
                                static_cast<UINT>(cam.width),
                                static_cast<UINT>(cam.height),
                                srcDesc.Format,
                                cam.generation)) {
                            IDirect3DSurface9* dstSurf = nullptr;
                            if (SUCCEEDED(gpu.tex->GetSurfaceLevel(0, &dstSurf)) && dstSurf != nullptr) {
                                HRESULT hr = dev->StretchRect(srcSurf, nullptr, dstSurf, nullptr, D3DTEXF_LINEAR);
                                if (FAILED(hr)) {
                                    hr = dev->StretchRect(srcSurf, nullptr, dstSurf, nullptr, D3DTEXF_NONE);
                                }
                                if (SUCCEEDED(hr)) {
                                    gpu.hasValidCapture = true;
                                    capturedCamIdForStats = cam.id;
                                }
                                dstSurf->Release();
                            }
                        }
                        srcSurf->Release();
                    }
                }
            }
        }

        // 3a. Collect any newly requested GfxImage targets so we can evict competing swappers
        // outside g_gpuMutex (L5-02 mutual exclusion, zero lock-order inversion).
        std::vector<GfxImage*> newBindTargets;
        for (const auto& cam : cameras) {
            if (cam.boundImageName.empty()) continue;
            const std::string key = se::rtt::NormalizeCameraKey(cam.id);
            auto gpuIt = g_camGpu.find(key);
            if (gpuIt == g_camGpu.end() || !gpuIt->second.tex || !gpuIt->second.hasValidCapture) {
                continue;
            }
            if (gpuIt->second.bound.active &&
                gpuIt->second.bound.assetName == cam.boundImageName &&
                gpuIt->second.bound.gfxImage != nullptr) {
                continue;
            }
            XAssetHeader hdr = kDB_FindXAssetHeader(ASSET_TYPE_IMAGE, cam.boundImageName.c_str(), false, 0);
            if (hdr.image && hdr.image->name && hdr.image->name[0] != '$') {
                newBindTargets.push_back(hdr.image);
            }
        }

        // Temporarily release g_gpuMutex while evicting competing GfxImage owners.
        if (!newBindTargets.empty()) {
            lock.unlock();
            for (GfxImage* targetImg : newBindTargets) {
                SE_RenderRestoreSwappedImageIfOwned(targetImg);
                SE_Geom3dRestoreAnimatedImageIfOwned(targetImg);
            }
            lock.lock();
        }

        // 3b. Synchronize SE_BindCameraRTToImage bindings & gather active overlay quads.
        for (const auto& cam : cameras) {
            const std::string key = se::rtt::NormalizeCameraKey(cam.id);
            auto gpuIt = g_camGpu.find(key);
            if (gpuIt == g_camGpu.end()) {
                continue;
            }
            SyncCameraImageBindLocked(cam, gpuIt->second);

            if (cam.overlayActive && gpuIt->second.tex && gpuIt->second.hasValidCapture) {
                PendingOverlayDraw draw{};
                draw.tex = gpuIt->second.tex;
                draw.rect[0] = cam.overlayRect[0];
                draw.rect[1] = cam.overlayRect[1];
                draw.rect[2] = cam.overlayRect[2];
                draw.rect[3] = cam.overlayRect[3];
                draw.alpha = cam.overlayAlpha;
                draw.zOrder = cam.overlayZOrder;
                draw.id = cam.id;
                overlayDraws.push_back(std::move(draw));
            }
        }

        g_hasGpuResources.store(!g_camGpu.empty() || g_rttStateBlock != nullptr, std::memory_order_release);
    }

    if (!capturedCamIdForStats.empty()) {
        se::rtt::RecordFrameRendered(capturedCamIdForStats);
    }

    // 4. Draw SE_OverlayCameraRT quads sorted by zOrder ascending.
    if (overlayDraws.empty() || !SE_IsActiveGameplayForOverlays()) {
        return;
    }

    std::stable_sort(overlayDraws.begin(), overlayDraws.end(),
        [](const PendingOverlayDraw& a, const PendingOverlayDraw& b) {
            if (a.zOrder != b.zOrder) return a.zOrder < b.zOrder;
            return a.id < b.id;
        });

    D3DVIEWPORT9 vp{};
    if (FAILED(dev->GetViewport(&vp)) || vp.Width == 0u || vp.Height == 0u) {
        return;
    }
    const float vpW = static_cast<float>(vp.Width);
    const float vpH = static_cast<float>(vp.Height);

    IDirect3DStateBlock9* stateBlock = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_gpuMutex);
        if (!g_rttStateBlock) {
            dev->CreateStateBlock(D3DSBT_ALL, &g_rttStateBlock);
            if (g_rttStateBlock) {
                g_hasGpuResources.store(true, std::memory_order_release);
            }
        }
        stateBlock = g_rttStateBlock;
    }

    if (stateBlock) {
        stateBlock->Capture();
    }

    const HRESULT hrBegin = dev->BeginScene();
    const bool startedScene = SUCCEEDED(hrBegin);
    if (startedScene || hrBegin == D3DERR_INVALIDCALL) {
        for (const auto& draw : overlayDraws) {
            DrawCameraOverlayQuad(
                dev,
                draw.rect[0] * vpW,
                draw.rect[1] * vpH,
                draw.rect[2] * vpW,
                draw.rect[3] * vpH,
                draw.alpha,
                draw.tex);
        }
        if (startedScene) {
            dev->EndScene();
        }
    }

    if (stateBlock) {
        stateBlock->Apply();
    }
}

IDirect3DTexture9* SE_RttGetCameraTexture(const char* camId) {
    if (!camId || !*camId || !g_hasGpuResources.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::string key = se::rtt::NormalizeCameraKey(camId);
    if (key.size() > 3u && key.rfind("rt:", 0u) == 0u) {
        std::lock_guard<std::mutex> lock(g_gpuMutex);
        auto directIt = g_camGpu.find(key);
        if (directIt != g_camGpu.end() && directIt->second.hasValidCapture && directIt->second.tex) {
            return directIt->second.tex;
        }
        key.erase(0u, 3u);
        auto strippedIt = g_camGpu.find(key);
        if (strippedIt != g_camGpu.end() && strippedIt->second.hasValidCapture && strippedIt->second.tex) {
            return strippedIt->second.tex;
        }
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(g_gpuMutex);
    auto it = g_camGpu.find(key);
    if (it == g_camGpu.end() || !it->second.hasValidCapture || !it->second.tex) {
        return nullptr;
    }
    return it->second.tex;
}

void SE_RttOnImageRelease(GfxImage* image) {
    if (!image || !g_hasGpuResources.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_gpuMutex);
    for (auto& kv : g_camGpu) {
        if (kv.second.bound.active && kv.second.bound.gfxImage == image) {
            RestoreBoundImageLocked(kv.second.bound);
        }
    }
}

void SE_RttRestoreBoundImageIfOwned(GfxImage* image) {
    if (!image || !g_hasGpuResources.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<std::string> evictedCamKeys;
    {
        std::lock_guard<std::mutex> lock(g_gpuMutex);
        for (auto& kv : g_camGpu) {
            if (kv.second.bound.active && kv.second.bound.gfxImage == image) {
                RestoreBoundImageLocked(kv.second.bound);
                evictedCamKeys.push_back(kv.first);
            }
        }
    }
    for (const auto& camKey : evictedCamKeys) {
        se::rtt::BindToImage(camKey, "");
    }
}

void SE_RttOnDeviceLost() {
    g_deviceLost.store(true, std::memory_order_release);
    g_hasPendingCapture.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        g_pendingCaptureKey.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_gpuMutex);
        ReleaseAllRttGpuResourcesLocked();
        g_boundDevice = nullptr;
    }
}

void SE_RttOnDeviceReset() {
    // Retail R_ResetDevice -> R_InitRenderTargets_PC automatically recreates $missilecam when active.
    // Per-camera D3DPOOL_DEFAULT textures and GfxImage bindings recreate lazily on next Present.
    g_deviceLost.store(false, std::memory_order_release);
    se::log::Info("render_v3", "SE_RttOnDeviceReset complete (active_cameras=%u)",
                  static_cast<unsigned int>(se::rtt::GetActiveCount()));
}

void SE_ShutdownRenderV3(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER) {
        return;
    }

    se::rtt::ResetAll();
    g_hasPendingCapture.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(g_pendingMutex);
        g_pendingCaptureKey.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_tagAtomMutex);
        g_tagAtomCache.clear();
    }

    // Restore GfxImage pointers immediately before zone unload; release D3D9 COM textures on render thread.
    {
        std::lock_guard<std::mutex> lock(g_gpuMutex);
        for (auto& kv : g_camGpu) {
            RestoreBoundImageLocked(kv.second.bound);
        }
    }
    g_pendingGpuCleanup.store(true, std::memory_order_release);
}
