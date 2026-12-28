#include "stdafx.h"
#include "se_assets_v3_bridge.hpp"
#include "se_client_ent_bridge.hpp"
#include "se_geom3d_bridge.hpp"
#include "se_hotwatch_bridge.hpp"
#include "se_plugin_bridge.hpp"
#include "se_debug_bridge.hpp"
#include "se_render_bridge.hpp"
#include "se_gamepad_bridge.hpp"
#include "se_prof_snap_bridge.hpp"
#include "se_render_v3_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_stdlib_bridge.hpp"
#include "se_ui_bridge.hpp"

#include "../se_core/se_audio_engine.hpp"
#include "../se_core/se_geom3d.hpp"
#include "../se_core/se_hotwatch.hpp"
#include "../se_core/se_input_state.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_overlay_state.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_render_lifecycle.hpp"
#include "../se_core/se_rtt_camera.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../se_core/se_ui_state.hpp"
#include "../se_core/se_version.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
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
// Verified Retail Addresses (BlackOps.exe 0x00400000)
// =========================================================================

using DB_FindXAssetHeader_t = XAssetHeader(__cdecl*)(XAssetType type, const char* name, bool errorIfMissing, int waitTime);
using Image_Release_t = void(__cdecl*)(GfxImage* image);
using R_ResetDevice_t = char(__cdecl*)();
using CG_DrawCrosshair_t = int(__cdecl*)(int localClientNum);
using HECmd_t = void(__cdecl*)(unsigned int entref);
using CL_AddDebugBox_t = void(__cdecl*)(const float* origin, const float* mins, const float* maxs, const float* color, int depthTest, int duration);
using CL_AddDebugString_t = void(__cdecl*)(const float* origin, const float* color, float scale, const char* text, int duration);
using R_AddOmniLightToScene_t = void(__cdecl*)(float* origin, int defUnused, float radius, float r, float g, float b);
using R_RenderScene_fn_t = void(__cdecl*)(refdef_s* refdef, int frameTime);
using R_EmitSpotLightWorldSurfs_fn_t = void(__cdecl*)(const void* lights, int lightCount);
using R_EmitSpotLightDObjSurfs_fn_t = void(__cdecl*)(const void* lights, int lightCount);
using R_AddDObjToScene_fn_t = char(__cdecl*)(DObj* obj, void* cpose, int entnum, int renderFxFlags,
                                             float* lightingOrigin, float a6, float a7, float a8,
                                             float radius, char a10, int customMat, void* a12,
                                             int a13, float a14, float a15);

using CG_OwnerDraw_t = int(__cdecl*)(
    uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7, uint32_t a8,
    uint32_t a9, uint32_t a10, uint32_t a11, uint32_t a12,
    uint32_t a13, uint32_t a14, uint32_t a15, uint32_t a16,
    uint32_t a17, uint32_t a18, uint32_t a19, uint32_t a20,
    uint32_t a21, uint32_t a22, uint32_t a23, uint32_t a24,
    uint32_t a25, uint32_t a26);

using CG_OwnerDrawGraphic_t = int(__cdecl*)(
    uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7, uint32_t a8,
    uint32_t a9, uint32_t a10, uint32_t a11, uint32_t a12,
    uint32_t a13, uint32_t a14, uint32_t a15, uint32_t a16,
    uint32_t a17);

const auto kDB_FindXAssetHeader = reinterpret_cast<DB_FindXAssetHeader_t>(0x00699370u);
const auto kCL_AddDebugBox = reinterpret_cast<CL_AddDebugBox_t>(0x004384E0u);
const auto kCL_AddDebugString = reinterpret_cast<CL_AddDebugString_t>(0x004AE490u);
const auto kR_AddOmniLightToScene = reinterpret_cast<R_AddOmniLightToScene_t>(0x006C02A0u);

constexpr std::uintptr_t kClientKeyCatchersAddr = 0x02910160u;
constexpr std::uintptr_t kClientConnStateAddr = 0x02910164u;
constexpr std::uint32_t kKeyCatchUiMask = 0x10u;
constexpr std::uintptr_t kCgArrayPtrAddr = 0x02FF5354u;
constexpr std::size_t kCgRefdefOffset = 0x8C100u;
constexpr std::uintptr_t kHudElemsAddr = 0x01A565A8u;
constexpr std::size_t kHudElemStride = 0x84u; // 132 bytes
constexpr std::uintptr_t kDxDevicePtrAddr = 0x03963448u; // dx.device (IDirect3DDevice9*)
constexpr std::uintptr_t kGfxRenderTargetFloatZAddr = 0x045EB274u; // gfxRenderTargets[FLOAT_Z].image (GfxImage*)
constexpr std::uintptr_t kDxHasHardwareIntzAddr = 0x03963469u; // byte_3963469 == 1 when hardware INTZ active

// Wave 11 decoupled UI & world light callbacks
std::atomic<SeUiRenderFn> g_uiRenderCb{nullptr};
std::atomic<SeUiDeviceEventFn> g_uiLostCb{nullptr};
std::atomic<SeUiDeviceEventFn> g_uiResetCb{nullptr};
std::atomic<SeWorldLightsFn> g_worldLightsCb{nullptr};
std::atomic<bool> g_depthSamplingAvailable{false};

bool QueryRetailFloatZTexture(IDirect3DTexture9*& outTex, bool& outIsIntz) {
    outTex = nullptr;
    outIsIntz = false;
    auto* const* floatzSlot = reinterpret_cast<GfxImage* const*>(kGfxRenderTargetFloatZAddr);
    GfxImage* floatzImg = floatzSlot ? *floatzSlot : nullptr;
    if (!floatzImg) return false;
    IDirect3DTexture9* tex = floatzImg->texture.map;
    if (!tex) return false;
    outTex = tex;
    outIsIntz = (*reinterpret_cast<const std::uint8_t*>(kDxHasHardwareIntzAddr) != 0u);
    return true;
}

Image_Release_t Image_Release_o = nullptr;
R_ResetDevice_t R_ResetDevice_o = nullptr;
CG_OwnerDraw_t CG_OwnerDraw_o = nullptr;
CG_OwnerDrawGraphic_t CG_OwnerDrawGraphic_o = nullptr;
CG_DrawCrosshair_t CG_DrawCrosshair_o = nullptr;
const std::uintptr_t kCG_DrawHealthAddr = 0x00772540u;
HECmd_t HECmd_Destroy_o = nullptr;
HECmd_t HECmd_Reset_o = nullptr;
HECmd_t HECmd_SetText_o = nullptr;
R_RenderScene_fn_t R_RenderScene_o = nullptr;
void* R_EmitSpotLightBModelSurfs_o = nullptr;
R_EmitSpotLightWorldSurfs_fn_t R_EmitSpotLightWorldSurfs_o = nullptr;
R_EmitSpotLightDObjSurfs_fn_t R_EmitSpotLightDObjSurfs_o = nullptr;
R_AddDObjToScene_fn_t R_AddDObjToScene_o = nullptr;

bool g_renderHooksInstalled = false;
dvar_s* g_seDevOverlayDvar = nullptr;

// Lock-free flag read by naked hk_CG_DrawHealth
extern "C" volatile std::uint32_t g_seHudHealthHiddenFlag = 0u;

void RefreshHealthHiddenFlag() {
    const std::uint32_t mask = se::overlay::GetHiddenHudMask();
    g_seHudHealthHiddenFlag = ((mask & se::overlay::kHudHealth) != 0u) ? 1u : 0u;
}

// =========================================================================
// D3D9 Render-Thread Resource State
// =========================================================================

struct SwappedImageRecord {
    GfxImage* gfx_image = nullptr;
    IDirect3DBaseTexture9* orig_tex = nullptr;
    IDirect3DTexture9* custom_tex = nullptr;
    std::uint16_t orig_w = 0u;
    std::uint16_t orig_h = 0u;
    char orig_levels = 0;
    std::vector<std::uint8_t> cached_bytes;
    bool active = false;
};

struct CompiledPostShader {
    IDirect3DPixelShader9* ps = nullptr;
    std::string compiled_source;
};

struct CachedOverlayTex {
    IDirect3DTexture9* tex = nullptr;
    UINT w = 0u;
    UINT h = 0u;
};

std::mutex g_swapMapMutex;
std::unordered_map<std::string, SwappedImageRecord> g_swappedImages;

IDirect3DDevice9* g_boundDevice = nullptr;
IDirect3DStateBlock9* g_stateBlock = nullptr;
ID3DXFont* g_font = nullptr;
ID3DXFont* g_devFont = nullptr;
ID3DXLine* g_line = nullptr;
IDirect3DTexture9* g_postRtTex = nullptr;
IDirect3DTexture9* g_postRtTexB = nullptr;
UINT g_postRtW = 0u;
UINT g_postRtH = 0u;
D3DFORMAT g_postRtFmt = D3DFMT_UNKNOWN;
std::unordered_map<std::string, CompiledPostShader> g_compiledShaders;
std::unordered_map<std::string, CachedOverlayTex> g_overlayTextures;
std::unordered_map<int, ID3DXFont*> g_scaledFonts;
std::atomic<bool> g_pendingOverlayTexPurge{false};

void OnDeviceLost(IDirect3DDevice9* device);
void OnDeviceReset(IDirect3DDevice9* device);

// GPU 3D Silhouette Entity Outline Resources & Per-Frame Instance Tracking
struct HighlightInstance {
    int ent_num = -1;
    float origin[3]{0.0f, 0.0f, 0.0f};
    float radius = 32.0f;
    float color[4]{1.0f, 1.0f, 1.0f, 1.0f};
    bool through_walls = false;
    float width = 1.0f;
    std::vector<const XSurface*> surfs;
};

std::mutex g_outlineListMutex;
std::vector<HighlightInstance> g_stagingOutlineInsts;
std::vector<HighlightInstance> g_activeOutlineInsts;
std::atomic<bool> g_hasActiveOutlineDraws{false};
std::atomic<std::uint32_t> g_totalPresentFrames{0u};
std::atomic<std::uint32_t> g_fastpathSkipFrames{0u};

IDirect3DSurface9* g_outlineMaskSurf = nullptr;
IDirect3DTexture9* g_outlineMaskTex = nullptr;
IDirect3DSurface9* g_outlineMaskTexSurf = nullptr;
UINT g_outlineMaskW = 0u;
UINT g_outlineMaskH = 0u;
D3DMULTISAMPLE_TYPE g_outlineMaskMsType = D3DMULTISAMPLE_NONE;
DWORD g_outlineMaskMsQual = 0u;
IDirect3DPixelShader9* g_psOutlineMask = nullptr;
IDirect3DPixelShader9* g_psOutlineComposite = nullptr;
bool g_outlineShadersFailed = false;
bool g_outlineMaskDirty = false;
float g_activeOutlineWidth = 1.0f;

struct OutlineDiagCounters {
    std::atomic<std::uint32_t> staged{0u};
    std::atomic<std::uint32_t> postRigid{0u};
    std::atomic<std::uint32_t> postSkin{0u};
    std::atomic<std::uint32_t> surfHits{0u};
    std::atomic<std::uint32_t> distFails{0u};
    std::atomic<std::uint32_t> cwSkips{0u};
    std::atomic<std::uint32_t> rtSkips{0u};
    std::atomic<std::uint32_t> tgtFails{0u};
    std::atomic<std::uint32_t> maskDraws{0u};
    std::atomic<std::uint32_t> composites{0u};
    std::atomic<std::uint32_t> lastZFunc{0u};
    std::atomic<std::uint32_t> lastRtW{0u};
    std::atomic<std::uint32_t> lastRtH{0u};
    std::atomic<std::uint32_t> lastRtFmt{0u};
    std::atomic<std::uint32_t> lastRtMs{0u};
    std::atomic<std::uint32_t> lastBbW{0u};
    std::atomic<std::uint32_t> lastBbH{0u};
    std::atomic<std::uint32_t> lastSetRtHr{0u};
    std::atomic<std::uint32_t> framesWithHl{0u};
};
OutlineDiagCounters g_outlineDiag{};

static const char* kOutlineMaskHlsl =
    "float4 u_color : register(c0);\n"
    "float4 main() : COLOR0 {\n"
    "    return u_color;\n"
    "}\n";

static const char* kOutlineCompositeHlsl =
    "sampler2D s0 : register(s0);\n"
    "float4 u_texel : register(c0);\n"
    "float4 main(float2 uv : TEXCOORD0) : COLOR0 {\n"
    "    float4 c = tex2D(s0, uv);\n"
    "    if (c.a >= 0.25) {\n"
    "        if (c.a < 0.75) {\n"
    "            return float4(c.rgb, 0.14);\n"
    "        }\n"
    "        return float4(0.0, 0.0, 0.0, 0.0);\n"
    "    }\n"
    "    float2 t = u_texel.xy * u_texel.z;\n"
    "    float maxA = 0.0;\n"
    "    float3 bestCol = float3(0.0, 0.0, 0.0);\n"
    "    float2 dirs[12] = {\n"
    "        float2( 1.000,  0.000), float2(-1.000,  0.000),\n"
    "        float2( 0.000,  1.000), float2( 0.000, -1.000),\n"
    "        float2( 0.866,  0.500), float2(-0.866,  0.500),\n"
    "        float2( 0.866, -0.500), float2(-0.866, -0.500),\n"
    "        float2( 0.500,  0.866), float2(-0.500,  0.866),\n"
    "        float2( 0.500, -0.866), float2(-0.500, -0.866)\n"
    "    };\n"
    "    [unroll]\n"
    "    for (int i = 0; i < 12; ++i) {\n"
    "        float4 n1 = tex2D(s0, uv + dirs[i] * t * 1.20);\n"
    "        if (n1.a > maxA) { maxA = n1.a; bestCol = n1.rgb; }\n"
    "        float4 n2 = tex2D(s0, uv + dirs[i] * t * 2.20);\n"
    "        if (n2.a > maxA) { maxA = n2.a; bestCol = n2.rgb; }\n"
    "        float4 n3 = tex2D(s0, uv + dirs[i] * t * 3.20);\n"
    "        if (n3.a > maxA) { maxA = n3.a; bestCol = n3.rgb; }\n"
    "    }\n"
    "    if (maxA < 0.25) {\n"
    "        return float4(0.0, 0.0, 0.0, 0.0);\n"
    "    }\n"
    "    return float4(bestCol, 1.0);\n"
    "}\n";

std::chrono::steady_clock::time_point g_startTime = std::chrono::steady_clock::now();
std::chrono::steady_clock::time_point g_lastFrameTime = std::chrono::steady_clock::now();
float g_smoothedFps = 60.0f;

std::uint64_t NowMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

D3DCOLOR FloatRgbaToD3D(const float c[4]) {
    auto toByte = [](float v) -> DWORD {
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        return static_cast<DWORD>(v * 255.0f + 0.5f);
    };
    return D3DCOLOR_ARGB(toByte(c[3]), toByte(c[0]), toByte(c[1]), toByte(c[2]));
}

struct QuadVertex {
    float x, y, z, rhw;
    D3DCOLOR color;
    float u, v;
};
constexpr DWORD kQuadFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

void DrawQuad2DUV(IDirect3DDevice9* device, float x, float y, float w, float h,
                  D3DCOLOR color, IDirect3DTexture9* tex,
                  float u0, float v0, float u1, float v1) {
    if (w <= 0.0f || h <= 0.0f) return;
    QuadVertex verts[4] = {
        {x - 0.5f,     y - 0.5f,     0.0f, 1.0f, color, u0, v0},
        {x + w - 0.5f, y - 0.5f,     0.0f, 1.0f, color, u1, v0},
        {x - 0.5f,     y + h - 0.5f, 0.0f, 1.0f, color, u0, v1},
        {x + w - 0.5f, y + h - 0.5f, 0.0f, 1.0f, color, u1, v1},
    };
    device->SetVertexShader(nullptr);
    device->SetPixelShader(nullptr);
    device->SetFVF(kQuadFvf);
    device->SetTexture(0, tex);
    device->SetRenderState(D3DRS_ZENABLE, FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    if (tex) {
        device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
        device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
        device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
        device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        device->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    } else {
        device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    }
    device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, verts, sizeof(QuadVertex));
    device->SetTexture(0, nullptr);
}

void DrawQuad2D(IDirect3DDevice9* device, float x, float y, float w, float h,
                D3DCOLOR color, IDirect3DTexture9* tex = nullptr) {
    DrawQuad2DUV(device, x, y, w, h, color, tex, 0.0f, 0.0f, 1.0f, 1.0f);
}

void RestoreSwappedImageRecordLocked(SwappedImageRecord& rec) {
    if (rec.active && rec.gfx_image) {
        rec.gfx_image->texture.basemap = rec.orig_tex;
        rec.gfx_image->width = rec.orig_w;
        rec.gfx_image->height = rec.orig_h;
        rec.gfx_image->levelCount = rec.orig_levels;
    }
    if (rec.custom_tex) {
        rec.custom_tex->Release();
        rec.custom_tex = nullptr;
    }
    rec.active = false;
}

void EnsureDevOverlayDvar() {
    if (!g_seDevOverlayDvar) {
        g_seDevOverlayDvar = Dvar_FindVar("se_devoverlay");
        if (!g_seDevOverlayDvar) {
            g_seDevOverlayDvar = Dvar_RegisterBool(
                "se_devoverlay", false, DVAR_EXTERNAL,
                "Toggle LinkerMod-SE live developer inspector overlay");
        }
    }
}

void EnsureRenderObjects(IDirect3DDevice9* device) {
    if (!g_stateBlock) {
        device->CreateStateBlock(D3DSBT_ALL, &g_stateBlock);
    }
    if (!g_font) {
        D3DXCreateFontA(device, 20, 0, FW_SEMIBOLD, 1, FALSE, DEFAULT_CHARSET,
                        OUT_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS,
                        "Arial", &g_font);
    }
    if (!g_devFont) {
        D3DXCreateFontA(device, 15, 0, FW_NORMAL, 1, FALSE, DEFAULT_CHARSET,
                        OUT_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN,
                        "Consolas", &g_devFont);
    }
    if (!g_line) {
        D3DXCreateLine(device, &g_line);
        if (g_line) g_line->SetAntialias(TRUE);
    }
}

void ReleaseAllDeviceResources() {
    if (g_stateBlock) { g_stateBlock->Release(); g_stateBlock = nullptr; }
    if (g_font) { g_font->Release(); g_font = nullptr; }
    if (g_devFont) { g_devFont->Release(); g_devFont = nullptr; }
    if (g_line) { g_line->Release(); g_line = nullptr; }
    if (g_postRtTex) { g_postRtTex->Release(); g_postRtTex = nullptr; }
    if (g_postRtTexB) { g_postRtTexB->Release(); g_postRtTexB = nullptr; }
    g_postRtW = 0u;
    g_postRtH = 0u;
    g_postRtFmt = D3DFMT_UNKNOWN;

    for (auto& kv : g_compiledShaders) {
        if (kv.second.ps) kv.second.ps->Release();
    }
    g_compiledShaders.clear();

    for (auto& kv : g_overlayTextures) {
        if (kv.second.tex) kv.second.tex->Release();
    }
    g_overlayTextures.clear();

    for (auto& kv : g_scaledFonts) {
        if (kv.second) kv.second->Release();
    }
    g_scaledFonts.clear();

    if (g_outlineMaskSurf) { g_outlineMaskSurf->Release(); g_outlineMaskSurf = nullptr; }
    if (g_outlineMaskTexSurf) { g_outlineMaskTexSurf->Release(); g_outlineMaskTexSurf = nullptr; }
    if (g_outlineMaskTex) { g_outlineMaskTex->Release(); g_outlineMaskTex = nullptr; }
    if (g_psOutlineMask) { g_psOutlineMask->Release(); g_psOutlineMask = nullptr; }
    if (g_psOutlineComposite) { g_psOutlineComposite->Release(); g_psOutlineComposite = nullptr; }
    g_outlineMaskW = 0u;
    g_outlineMaskH = 0u;
    g_outlineMaskMsType = D3DMULTISAMPLE_NONE;
    g_outlineMaskMsQual = 0u;
    g_outlineShadersFailed = false;
    g_outlineMaskDirty = false;

    // Restore original GfxImage pointers before releasing custom textures
    std::lock_guard<std::mutex> lock(g_swapMapMutex);
    for (auto& kv : g_swappedImages) {
        RestoreSwappedImageRecordLocked(kv.second);
        kv.second.gfx_image = nullptr;
    }
}

IDirect3DTexture9* GetOrCreateOverlayTexture(IDirect3DDevice9* device, const std::filesystem::path& absPath) {
    if (absPath.empty()) return nullptr;
    const std::string key = absPath.string();
    auto it = g_overlayTextures.find(key);
    if (it != g_overlayTextures.end()) {
        return it->second.tex;
    }
    std::ifstream ifs(absPath, std::ios::binary);
    if (!ifs.is_open()) return nullptr;
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(ifs)),
                                    std::istreambuf_iterator<char>());
    if (bytes.empty()) return nullptr;

    const DWORD usage = IsD3D9ExAvailable() ? D3DUSAGE_DYNAMIC : 0u;
    const D3DPOOL pool = IsD3D9ExAvailable() ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED;
    D3DXIMAGE_INFO info{};
    IDirect3DTexture9* tex = nullptr;
    const HRESULT hr = D3DXCreateTextureFromFileInMemoryEx(
        device, bytes.data(), static_cast<UINT>(bytes.size()),
        D3DX_DEFAULT_NONPOW2, D3DX_DEFAULT_NONPOW2, 1,
        usage, D3DFMT_A8R8G8B8, pool,
        D3DX_FILTER_LINEAR, D3DX_FILTER_NONE, 0, &info, nullptr, &tex);
    if (FAILED(hr) || !tex) {
        return nullptr;
    }
    g_overlayTextures[key] = CachedOverlayTex{tex, info.Width, info.Height};
    return tex;
}

void UpdateCameraAndAudioListener() {
    const int connState = *reinterpret_cast<const int*>(kClientConnStateAddr);
    const std::uint8_t* cg = *reinterpret_cast<const std::uint8_t* const*>(kCgArrayPtrAddr);
    if (connState != 10 || !cg) {
        se::overlay::CameraSnapshot empty{};
        se::overlay::UpdateCamera(empty);
        return;
    }
    const std::uint8_t* refdef = cg + kCgRefdefOffset;
    se::overlay::CameraSnapshot cam{};
    std::memcpy(&cam.width, refdef + 0x08u, sizeof(cam.width));
    std::memcpy(&cam.height, refdef + 0x0Cu, sizeof(cam.height));
    std::memcpy(&cam.tan_half_fov_x, refdef + 0x10u, sizeof(cam.tan_half_fov_x));
    std::memcpy(&cam.tan_half_fov_y, refdef + 0x14u, sizeof(cam.tan_half_fov_y));
    std::memcpy(cam.vieworg, refdef + 0x20u, sizeof(cam.vieworg));
    std::memcpy(cam.viewaxis, refdef + 0x34u, sizeof(cam.viewaxis));
    cam.valid = (cam.width > 0u && cam.height > 0u &&
                 cam.tan_half_fov_x > 1e-5f && cam.tan_half_fov_y > 1e-5f);
    se::overlay::UpdateCamera(cam);
    if (cam.valid) {
        se::audio::Engine().UpdateListener(cam.vieworg, cam.viewaxis[0], cam.viewaxis[1], cam.viewaxis[2]);
    }
}

void ProcessPendingImageSwaps(IDirect3DDevice9* device) {
    const auto reqs = se::overlay::SnapshotImageSwapRequests();
    if (reqs.empty()) return;

    const DWORD usage = IsD3D9ExAvailable() ? D3DUSAGE_DYNAMIC : 0u;
    const D3DPOOL pool = IsD3D9ExAvailable() ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED;

    for (const auto& req : reqs) {
        if (req.unload_requested) {
            std::lock_guard<std::mutex> lock(g_swapMapMutex);
            auto it = g_swappedImages.find(req.asset_name_lower);
            if (it != g_swappedImages.end()) {
                RestoreSwappedImageRecordLocked(it->second);
                g_swappedImages.erase(it);
            }
            se::overlay::MarkImageSwapProcessed(req.asset_name_lower, true);
            continue;
        }

        XAssetHeader hdr = kDB_FindXAssetHeader(ASSET_TYPE_IMAGE, req.asset_name_lower.c_str(), false, 0);
        GfxImage* img = hdr.image;
        if (!img || !img->name || img->mapType != 3) { // MAPTYPE_2D == 3 in T5 (check fallback via mapType != 0)
            // Note: In T5 MAPTYPE_2D is 0x3; still allow any non-null GfxImage with valid texture
            if (!img) {
                se::log::Warn("render", "SE_LoadImage: GfxImage '%s' not found in asset DB",
                              req.asset_name_lower.c_str());
                se::overlay::MarkImageSwapProcessed(req.asset_name_lower, true);
                continue;
            }
        }

        D3DXIMAGE_INFO info{};
        IDirect3DTexture9* newTex = nullptr;
        const HRESULT hr = D3DXCreateTextureFromFileInMemoryEx(
            device, req.file_bytes.data(), static_cast<UINT>(req.file_bytes.size()),
            D3DX_DEFAULT_NONPOW2, D3DX_DEFAULT_NONPOW2, 1,
            usage, D3DFMT_A8R8G8B8, pool,
            D3DX_FILTER_LINEAR, D3DX_FILTER_NONE, 0, &info, nullptr, &newTex);
        if (FAILED(hr) || !newTex) {
            se::log::Warn("render", "SE_LoadImage: D3DXCreateTextureFromFileInMemoryEx failed for '%s' hr=0x%08X",
                          req.asset_name_lower.c_str(), static_cast<unsigned int>(hr));
            se::overlay::MarkImageSwapProcessed(req.asset_name_lower, true);
            continue;
        }

        // L5-02: Evict any competing RTT camera bind or animated image before capturing orig_tex.
        SE_RttRestoreBoundImageIfOwned(img);
        SE_Geom3dRestoreAnimatedImageIfOwned(img);

        {
            std::lock_guard<std::mutex> lock(g_swapMapMutex);
            auto& rec = g_swappedImages[req.asset_name_lower];
            if (rec.active && rec.gfx_image == img) {
                if (rec.custom_tex) rec.custom_tex->Release();
            } else {
                if (rec.active) RestoreSwappedImageRecordLocked(rec);
                rec.gfx_image = img;
                rec.orig_tex = img->texture.basemap;
                rec.orig_w = img->width;
                rec.orig_h = img->height;
                rec.orig_levels = img->levelCount;
            }
            rec.custom_tex = newTex;
            rec.cached_bytes = req.file_bytes;
            rec.active = true;

            img->texture.map = newTex;
            img->width = static_cast<std::uint16_t>(info.Width);
            img->height = static_cast<std::uint16_t>(info.Height);
            img->levelCount = 1;
        }
        se::overlay::MarkImageSwapProcessed(req.asset_name_lower, false);
        se::log::Info("render", "SE_LoadImage: swapped GfxImage '%s' (%ux%u)",
                      req.asset_name_lower.c_str(), info.Width, info.Height);
    }
}

void SaveBackbufferToFile(IDirect3DDevice9* device, const std::filesystem::path& targetPath, bool postShaderMode) {
    IDirect3DSurface9* bb = nullptr;
    HRESULT hr = device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    if (FAILED(hr) || !bb) {
        se::overlay::CompleteScreenshot(false, "error:GetBackBuffer");
        return;
    }

    D3DSURFACE_DESC bbDesc{};
    bb->GetDesc(&bbDesc);

    IDirect3DSurface9* srcSurf = bb;
    IDirect3DSurface9* resolvedSurf = nullptr;
    if (bbDesc.MultiSampleType != D3DMULTISAMPLE_NONE) {
        if (SUCCEEDED(device->CreateRenderTarget(
                bbDesc.Width, bbDesc.Height, bbDesc.Format,
                D3DMULTISAMPLE_NONE, 0, FALSE, &resolvedSurf, nullptr)) && resolvedSurf) {
            if (SUCCEEDED(device->StretchRect(bb, nullptr, resolvedSurf, nullptr, D3DTEXF_NONE))) {
                srcSurf = resolvedSurf;
            }
        }
    }

    D3DXIMAGE_FILEFORMAT fmt = D3DXIFF_JPG;
    std::string ext = targetPath.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".png") fmt = D3DXIFF_PNG;
    else if (ext == ".bmp") fmt = D3DXIFF_BMP;

    ID3DXBuffer* encoded = nullptr;
    hr = D3DXSaveSurfaceToFileInMemory(&encoded, fmt, srcSurf, nullptr, nullptr);
    if (resolvedSurf) resolvedSurf->Release();
    bb->Release();

    if (FAILED(hr) || !encoded || !encoded->GetBufferPointer() || encoded->GetBufferSize() == 0u) {
        if (encoded) encoded->Release();
        se::overlay::CompleteScreenshot(false, "error:D3DXSaveSurface");
        return;
    }

    const std::string_view payload(
        static_cast<const char*>(encoded->GetBufferPointer()),
        encoded->GetBufferSize());
    const bool written = se::sfs::AtomicWriteFile(targetPath, payload);
    encoded->Release();

    if (written) {
        se::overlay::CompleteScreenshot(true, "ok");
        se::log::Info("render", "SE_CaptureScreenshot saved %s (mode=%s)",
                      targetPath.string().c_str(), postShaderMode ? "post_shader" : "clean");
    } else {
        se::overlay::CompleteScreenshot(false, "error:AtomicWriteFile");
    }
}

void ProcessPendingScreenshot(IDirect3DDevice9* device, bool postShaderStage) {
    std::filesystem::path targetPath;
    if (!se::overlay::TakePendingScreenshotForStage(postShaderStage, targetPath)) {
        return;
    }
    SaveBackbufferToFile(device, targetPath, postShaderStage);
}

void RenderPostShaders(IDirect3DDevice9* device, float vpW, float vpH, float timeSec, float dtSec) {
    const auto shaders = se::overlay::SnapshotPostShaders();

    // L5-07: Prune compiled shaders that were unloaded BEFORE early-returning on empty.
    for (auto it = g_compiledShaders.begin(); it != g_compiledShaders.end(); ) {
        const bool stillExists = std::any_of(shaders.begin(), shaders.end(),
            [&](const se::overlay::PostShaderSpec& s) { return s.name == it->first; });
        if (!stillExists) {
            if (it->second.ps) it->second.ps->Release();
            it = g_compiledShaders.erase(it);
        } else {
            ++it;
        }
    }

    if (shaders.empty()) {
        if (g_postRtTex) { g_postRtTex->Release(); g_postRtTex = nullptr; }
        if (g_postRtTexB) { g_postRtTexB->Release(); g_postRtTexB = nullptr; }
        g_postRtW = 0u;
        g_postRtH = 0u;
        g_postRtFmt = D3DFMT_UNKNOWN;
        return;
    }

    std::vector<std::pair<const se::overlay::PostShaderSpec*, IDirect3DPixelShader9*>> activePasses;
    activePasses.reserve(shaders.size());
    for (const auto& spec : shaders) {
        auto& comp = g_compiledShaders[spec.name];
        if (spec.dirty || comp.compiled_source != spec.hlsl_source) {
            if (comp.ps) {
                comp.ps->Release();
                comp.ps = nullptr;
            }
            comp.compiled_source = spec.hlsl_source;
            ID3DXBuffer* code = nullptr;
            ID3DXBuffer* errs = nullptr;
            const HRESULT hr = D3DXCompileShader(
                spec.hlsl_source.c_str(), static_cast<UINT>(spec.hlsl_source.size()),
                nullptr, nullptr, "main", "ps_3_0", 0, &code, &errs, nullptr);
            if (FAILED(hr) || !code) {
                std::string errMsg = "D3DXCompileShader failed";
                if (errs && errs->GetBufferPointer()) {
                    errMsg.assign(static_cast<const char*>(errs->GetBufferPointer()),
                                  errs->GetBufferSize());
                }
                se::overlay::SetPostShaderCompileResult(spec.name, false, errMsg);
                se::log::Warn("render", "SE_LoadPostShader '%s' compile failed: %s",
                              spec.name.c_str(), errMsg.c_str());
            } else {
                const HRESULT hrPs = device->CreatePixelShader(
                    static_cast<const DWORD*>(code->GetBufferPointer()), &comp.ps);
                if (SUCCEEDED(hrPs) && comp.ps) {
                    se::overlay::SetPostShaderCompileResult(spec.name, true, "");
                    se::log::Info("render", "SE_LoadPostShader '%s' compiled ps_3_0 OK (order=%d)",
                                  spec.name.c_str(), spec.pass_order);
                } else {
                    se::overlay::SetPostShaderCompileResult(spec.name, false, "CreatePixelShader failed");
                }
            }
            if (code) code->Release();
            if (errs) errs->Release();
        }
        if (spec.enabled && comp.ps) {
            activePasses.emplace_back(&spec, comp.ps);
        }
    }

    if (activePasses.empty()) return;

    IDirect3DSurface9* bb = nullptr;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) {
        return;
    }
    D3DSURFACE_DESC bbDesc{};
    bb->GetDesc(&bbDesc);

    auto createRtTex = [&](IDirect3DTexture9*& outTex) -> bool {
        if (outTex) {
            outTex->Release();
            outTex = nullptr;
        }
        HRESULT hrRt = device->CreateTexture(
            bbDesc.Width, bbDesc.Height, 1, D3DUSAGE_RENDERTARGET,
            bbDesc.Format, D3DPOOL_DEFAULT, &outTex, nullptr);
        if (FAILED(hrRt)) {
            hrRt = device->CreateTexture(
                bbDesc.Width, bbDesc.Height, 1, D3DUSAGE_RENDERTARGET,
                D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &outTex, nullptr);
        }
        return SUCCEEDED(hrRt) && outTex != nullptr;
    };

    const bool sizeChanged = (g_postRtW != bbDesc.Width || g_postRtH != bbDesc.Height || g_postRtFmt != bbDesc.Format);
    if (!g_postRtTex || sizeChanged) {
        if (g_postRtTexB) {
            g_postRtTexB->Release();
            g_postRtTexB = nullptr;
        }
        if (createRtTex(g_postRtTex)) {
            g_postRtW = bbDesc.Width;
            g_postRtH = bbDesc.Height;
            g_postRtFmt = bbDesc.Format;
        }
    }
    if (!g_postRtTex) {
        bb->Release();
        return;
    }

    const bool needPingPong = (activePasses.size() > 1u);
    if (needPingPong && !g_postRtTexB) {
        if (!createRtTex(g_postRtTexB)) {
            bb->Release();
            return;
        }
    }

    IDirect3DSurface9* rtSurfA = nullptr;
    if (FAILED(g_postRtTex->GetSurfaceLevel(0, &rtSurfA)) || !rtSurfA) {
        bb->Release();
        return;
    }
    IDirect3DSurface9* rtSurfB = nullptr;
    if (needPingPong) {
        if (FAILED(g_postRtTexB->GetSurfaceLevel(0, &rtSurfB)) || !rtSurfB) {
            rtSurfA->Release();
            bb->Release();
            return;
        }
    }

    // Seed RT_A from the current backbuffer once; subsequent passes ping-pong RT_A <-> RT_B
    if (FAILED(device->StretchRect(bb, nullptr, rtSurfA, nullptr, D3DTEXF_NONE))) {
        if (rtSurfB) rtSurfB->Release();
        rtSurfA->Release();
        bb->Release();
        return;
    }

    IDirect3DSurface9* origRt = nullptr;
    device->GetRenderTarget(0, &origRt);
    IDirect3DSurface9* origDs = nullptr;
    device->GetDepthStencilSurface(&origDs);
    D3DVIEWPORT9 origVp{};
    const bool hasOrigVp = SUCCEEDED(device->GetViewport(&origVp));

    // Detach depth-stencil while rendering to non-MSAA ping-pong targets (shader samples $floatz on s1)
    if (needPingPong && origDs) {
        device->SetDepthStencilSurface(nullptr);
    }

    IDirect3DTexture9* depthTex = nullptr;
    bool isIntz = false;
    const bool hasDepth = QueryRetailFloatZTexture(depthTex, isIntz);
    g_depthSamplingAvailable.store(hasDepth, std::memory_order_release);

    const float rtW = static_cast<float>(bbDesc.Width);
    const float rtH = static_cast<float>(bbDesc.Height);
    const QuadVertex fsVerts[4] = {
        {-0.5f,       -0.5f,       0.0f, 1.0f, 0xFFFFFFFFu, 0.0f, 0.0f},
        {rtW - 0.5f,  -0.5f,       0.0f, 1.0f, 0xFFFFFFFFu, 1.0f, 0.0f},
        {-0.5f,       rtH - 0.5f,  0.0f, 1.0f, 0xFFFFFFFFu, 0.0f, 1.0f},
        {rtW - 0.5f,  rtH - 0.5f,  0.0f, 1.0f, 0xFFFFFFFFu, 1.0f, 1.0f},
    };
    const D3DVIEWPORT9 fullVp{0u, 0u, bbDesc.Width, bbDesc.Height, 0.0f, 1.0f};
    const std::size_t totalPasses = activePasses.size();

    for (std::size_t passIdx = 0; passIdx < totalPasses; ++passIdx) {
        const auto& spec = *activePasses[passIdx].first;
        IDirect3DPixelShader9* ps = activePasses[passIdx].second;

        const bool isLastPass = (passIdx + 1u == totalPasses);
        IDirect3DTexture9* srcTex = ((passIdx & 1u) == 0u) ? g_postRtTex : g_postRtTexB;
        IDirect3DSurface9* dstSurf = isLastPass ? bb : (((passIdx & 1u) == 0u) ? rtSurfB : rtSurfA);

        if (isLastPass && needPingPong && origDs) {
            device->SetRenderTarget(0, dstSurf);
            device->SetDepthStencilSurface(origDs);
        } else {
            device->SetRenderTarget(0, dstSurf);
        }
        device->SetViewport(&fullVp);

        const float c0[4] = {vpW, vpH, timeSec, dtSec};
        const float c15[4] = {
            hasDepth ? 1.0f : 0.0f,
            (hasDepth && isIntz) ? 1.0f : 0.0f,
            static_cast<float>(passIdx),
            static_cast<float>(totalPasses)
        };

        device->SetVertexShader(nullptr);
        device->SetPixelShader(ps);
        device->SetPixelShaderConstantF(0, c0, 1);
        for (int slot = 1; slot <= 14; ++slot) {
            device->SetPixelShaderConstantF(
                static_cast<UINT>(slot),
                spec.params[static_cast<std::size_t>(slot)].data(), 1);
        }
        device->SetPixelShaderConstantF(15, c15, 1);

        device->SetFVF(kQuadFvf);
        device->SetTexture(0, srcTex);
        device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);

        device->SetTexture(1, hasDepth ? depthTex : nullptr);
        device->SetSamplerState(1, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        device->SetSamplerState(1, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        device->SetSamplerState(1, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        device->SetSamplerState(1, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        device->SetSamplerState(1, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);

        device->SetRenderState(D3DRS_ZENABLE, FALSE);
        device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        SE_HotWatchBindSamplers(device, spec.name.c_str());
        device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, fsVerts, sizeof(QuadVertex));
        SE_HotWatchUnbindSamplers(device);
        se::overlay::RecordPostShaderPass();
    }

    device->SetPixelShader(nullptr);
    device->SetTexture(0, nullptr);
    device->SetTexture(1, nullptr);
    if (origRt) {
        device->SetRenderTarget(0, origRt);
        origRt->Release();
    } else {
        device->SetRenderTarget(0, bb);
    }
    if (origDs) {
        device->SetDepthStencilSurface(origDs);
        origDs->Release();
    }
    if (hasOrigVp) {
        device->SetViewport(&origVp);
    }
    if (rtSurfB) rtSurfB->Release();
    rtSurfA->Release();
    bb->Release();
}

void DrawProjectedBox3D(const se::overlay::CameraSnapshot& cam,
                        const float center[3], const float mins[3], const float maxs[3],
                        D3DCOLOR color, float lineWidth) {
    if (!g_line || !cam.valid) return;

    float corners[8][3];
    for (int i = 0; i < 8; ++i) {
        corners[i][0] = center[0] + ((i & 1) ? maxs[0] : mins[0]);
        corners[i][1] = center[1] + ((i & 2) ? maxs[1] : mins[1]);
        corners[i][2] = center[2] + ((i & 4) ? maxs[2] : mins[2]);
    }
    D3DXVECTOR2 pts[8]{};
    bool vis[8]{};
    for (int i = 0; i < 8; ++i) {
        float dist = 0.0f;
        vis[i] = se::overlay::WorldToScreen(cam, corners[i], pts[i].x, pts[i].y, dist);
    }
    static constexpr int kEdges[12][2] = {
        {0,1}, {1,3}, {3,2}, {2,0},
        {4,5}, {5,7}, {7,6}, {6,4},
        {0,4}, {1,5}, {2,6}, {3,7}
    };
    g_line->SetWidth(lineWidth);
    g_line->Begin();
    for (const auto& e : kEdges) {
        if (vis[e[0]] && vis[e[1]]) {
            D3DXVECTOR2 seg[2] = {pts[e[0]], pts[e[1]]};
            g_line->Draw(seg, 2, color);
        }
    }
    g_line->End();
}

bool EnsureOutlineShaders(IDirect3DDevice9* device) {
    if (g_psOutlineMask && g_psOutlineComposite) return true;
    if (g_outlineShadersFailed || !device) return false;

    auto compilePs = [&](const char* src, IDirect3DPixelShader9** outPs, const char* label) -> bool {
        ID3DXBuffer* code = nullptr;
        ID3DXBuffer* errs = nullptr;
        const HRESULT hr = D3DXCompileShader(
            src, static_cast<UINT>(std::strlen(src)),
            nullptr, nullptr, "main", "ps_3_0", 0, &code, &errs, nullptr);
        if (FAILED(hr) || !code) {
            std::string errMsg = "compile_failed";
            if (errs && errs->GetBufferPointer()) {
                errMsg.assign(static_cast<const char*>(errs->GetBufferPointer()), errs->GetBufferSize());
            }
            se::log::Warn("render", "GPU silhouette shader '%s' failed: %s", label, errMsg.c_str());
            if (code) code->Release();
            if (errs) errs->Release();
            return false;
        }
        const HRESULT hrPs = device->CreatePixelShader(
            static_cast<const DWORD*>(code->GetBufferPointer()), outPs);
        code->Release();
        if (errs) errs->Release();
        return SUCCEEDED(hrPs) && (*outPs != nullptr);
    };

    if (!compilePs(kOutlineMaskHlsl, &g_psOutlineMask, "outline_mask") ||
        !compilePs(kOutlineCompositeHlsl, &g_psOutlineComposite, "outline_composite")) {
        if (g_psOutlineMask) { g_psOutlineMask->Release(); g_psOutlineMask = nullptr; }
        if (g_psOutlineComposite) { g_psOutlineComposite->Release(); g_psOutlineComposite = nullptr; }
        g_outlineShadersFailed = true;
        return false;
    }
    return true;
}

bool EnsureOutlineTargets(IDirect3DDevice9* device, UINT w, UINT h,
                          D3DMULTISAMPLE_TYPE msType, DWORD msQual) {
    if (!device || w == 0u || h == 0u) return false;
    if (g_outlineMaskSurf && g_outlineMaskTex && g_outlineMaskTexSurf &&
        g_outlineMaskW == w && g_outlineMaskH == h &&
        g_outlineMaskMsType == msType && g_outlineMaskMsQual == msQual) {
        return true;
    }

    if (g_outlineMaskSurf) { g_outlineMaskSurf->Release(); g_outlineMaskSurf = nullptr; }
    if (g_outlineMaskTexSurf) { g_outlineMaskTexSurf->Release(); g_outlineMaskTexSurf = nullptr; }
    if (g_outlineMaskTex) { g_outlineMaskTex->Release(); g_outlineMaskTex = nullptr; }

    HRESULT hr = device->CreateTexture(
        w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
        &g_outlineMaskTex, nullptr);
    if (FAILED(hr) || !g_outlineMaskTex) return false;

    hr = g_outlineMaskTex->GetSurfaceLevel(0, &g_outlineMaskTexSurf);
    if (FAILED(hr) || !g_outlineMaskTexSurf) {
        g_outlineMaskTex->Release();
        g_outlineMaskTex = nullptr;
        return false;
    }

    if (msType != D3DMULTISAMPLE_NONE) {
        hr = device->CreateRenderTarget(
            w, h, D3DFMT_A8R8G8B8, msType, msQual, FALSE, &g_outlineMaskSurf, nullptr);
        if (FAILED(hr) || !g_outlineMaskSurf) {
            g_outlineMaskTexSurf->Release(); g_outlineMaskTexSurf = nullptr;
            g_outlineMaskTex->Release(); g_outlineMaskTex = nullptr;
            return false;
        }
    } else {
        g_outlineMaskSurf = g_outlineMaskTexSurf;
        g_outlineMaskSurf->AddRef();
    }

    g_outlineMaskW = w;
    g_outlineMaskH = h;
    g_outlineMaskMsType = msType;
    g_outlineMaskMsQual = msQual;
    return true;
}

void RenderSilhouetteOutlineComposite(IDirect3DDevice9* device, float vpW, float vpH) {
    if (!g_outlineMaskDirty) return;
    g_outlineMaskDirty = false;
    if (!device || !g_outlineMaskSurf || !g_outlineMaskTex || !g_outlineMaskTexSurf) return;
    if (!EnsureOutlineShaders(device)) return;

    if (g_outlineMaskSurf != g_outlineMaskTexSurf) {
        if (FAILED(device->StretchRect(g_outlineMaskSurf, nullptr, g_outlineMaskTexSurf, nullptr, D3DTEXF_NONE))) {
            return;
        }
    }

    const QuadVertex fsVerts[4] = {
        {-0.5f,       -0.5f,       0.0f, 1.0f, 0xFFFFFFFFu, 0.0f, 0.0f},
        {vpW - 0.5f,  -0.5f,       0.0f, 1.0f, 0xFFFFFFFFu, 1.0f, 0.0f},
        {-0.5f,       vpH - 0.5f,  0.0f, 1.0f, 0xFFFFFFFFu, 0.0f, 1.0f},
        {vpW - 0.5f,  vpH - 0.5f,  0.0f, 1.0f, 0xFFFFFFFFu, 1.0f, 1.0f},
    };
    const float widthMul = (std::max)(0.25f, (std::min)(4.0f, g_activeOutlineWidth));
    const float scale = (std::max)(0.80f, (std::min)(2.0f, vpH / 1080.0f)) * widthMul;
    const float c0[4] = {
        1.0f / static_cast<float>((std::max)(1u, g_outlineMaskW)),
        1.0f / static_cast<float>((std::max)(1u, g_outlineMaskH)),
        scale,
        0.0f
    };

    device->SetVertexShader(nullptr);
    device->SetPixelShader(g_psOutlineComposite);
    device->SetPixelShaderConstantF(0, c0, 1);
    device->SetFVF(kQuadFvf);
    device->SetTexture(0, g_outlineMaskTex);
    device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    device->SetRenderState(D3DRS_ZENABLE, FALSE);
    device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, fsVerts, sizeof(QuadVertex));
    g_outlineDiag.composites.fetch_add(1u, std::memory_order_relaxed);
    device->SetPixelShader(nullptr);
    device->SetTexture(0, nullptr);
}

void RenderWorldPrimitivesAndHighlights(IDirect3DDevice9* device, const se::overlay::CameraSnapshot& cam,
                                        std::uint64_t nowMs) {
    if (!cam.valid) return;

    const auto prims = se::overlay::PruneAndSnapshotWorldPrimitives(nowMs);
    for (const auto& p : prims) {
        const D3DCOLOR col = FloatRgbaToD3D(p.color);
        if (p.kind == se::overlay::WorldPrimKind::Beam && g_line) {
            D3DXVECTOR2 pts[2]{};
            float d0 = 0.0f, d1 = 0.0f;
            if (se::overlay::WorldToScreen(cam, p.p0, pts[0].x, pts[0].y, d0) &&
                se::overlay::WorldToScreen(cam, p.p1, pts[1].x, pts[1].y, d1)) {
                g_line->SetWidth(p.width);
                g_line->Begin();
                g_line->Draw(pts, 2, col);
                g_line->End();
            }
        } else if (p.kind == se::overlay::WorldPrimKind::Billboard) {
            float sx = 0.0f, sy = 0.0f, dist = 0.0f;
            if (se::overlay::WorldToScreen(cam, p.p0, sx, sy, dist)) {
                IDirect3DTexture9* tex = GetOrCreateOverlayTexture(device, p.image_abs_path);
                DrawQuad2D(device, sx - p.width * 0.5f, sy - p.height * 0.5f, p.width, p.height, col, tex);
                if (!p.text.empty() && g_font) {
                    RECT rc{static_cast<LONG>(sx - 200.0f), static_cast<LONG>(sy - 16.0f),
                            static_cast<LONG>(sx + 200.0f), static_cast<LONG>(sy + 24.0f)};
                    g_font->DrawTextA(nullptr, p.text.c_str(), -1, &rc, DT_CENTER | DT_NOCLIP, col);
                }
            }
        } else if (p.kind == se::overlay::WorldPrimKind::Box3D) {
            DrawProjectedBox3D(cam, p.p0, p.p1, p.p2, col, 2.0f);
        }
    }
}

ID3DXFont* GetOrCreateScaledFont(IDirect3DDevice9* device, float vpH, float fontScale) {
    if (!device) return g_font;
    const float clampedScale = (std::max)(0.25f, (std::min)(8.0f, fontScale));
    const float rawPx = 20.0f * (vpH / 1080.0f) * clampedScale;
    int px = static_cast<int>(std::lround(rawPx));
    px = (std::max)(10, (std::min)(128, px));
    if (px == 20 && g_font) return g_font;
    // Quantize to 2px buckets to keep cache compact while preserving smooth scaling
    if (px > 12) px = (px + 1) & ~1;
    auto it = g_scaledFonts.find(px);
    if (it != g_scaledFonts.end()) return it->second ? it->second : g_font;
    if (g_scaledFonts.size() >= 48u) return g_font;
    ID3DXFont* created = nullptr;
    const UINT weight = (px >= 28) ? FW_BOLD : FW_SEMIBOLD;
    if (SUCCEEDED(D3DXCreateFontA(device, px, 0, weight, 1, FALSE, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                                  "Arial", &created)) && created) {
        g_scaledFonts.emplace(px, created);
        return created;
    }
    return g_font;
}

void RenderOverlaysAndUnlimitedHud(IDirect3DDevice9* device, float vpW, float vpH) {
    if (!SE_IsActiveGameplayForOverlays()) {
        return;
    }
    const auto items = se::overlay::SnapshotOverlaysSorted();
    for (const auto& item : items) {
        const float px = (item.x <= 1.0f && item.x >= 0.0f && item.w <= 1.0f && item.h <= 1.0f &&
                          item.kind != se::overlay::OverlayKind::Text)
            ? (item.x * vpW) : item.x;
        const float py = (item.y <= 1.0f && item.y >= 0.0f && item.w <= 1.0f && item.h <= 1.0f &&
                          item.kind != se::overlay::OverlayKind::Text)
            ? (item.y * vpH) : item.y;
        const float pw = (item.w <= 1.0f && item.w > 0.0f && item.kind != se::overlay::OverlayKind::Text)
            ? (item.w * vpW) : item.w;
        const float ph = (item.h <= 1.0f && item.h > 0.0f && item.kind != se::overlay::OverlayKind::Text)
            ? (item.h * vpH) : item.h;

        if (item.kind == se::overlay::OverlayKind::Rect) {
            DrawQuad2D(device, px, py, pw, ph, FloatRgbaToD3D(item.color), nullptr);
        } else if (item.kind == se::overlay::OverlayKind::Bar) {
            DrawQuad2D(device, px, py, pw, ph, FloatRgbaToD3D(item.bg_color), nullptr);
            DrawQuad2D(device, px, py, pw * item.progress, ph, FloatRgbaToD3D(item.color), nullptr);
        } else if (item.kind == se::overlay::OverlayKind::Image) {
            IDirect3DTexture9* tex = GetOrCreateOverlayTexture(device, item.image_abs_path);
            if (tex) {
                if (item.has_custom_uv) {
                    DrawQuad2DUV(device, px, py, pw, ph, FloatRgbaToD3D(item.color), tex,
                                 item.u0, item.v0, item.u1, item.v1);
                } else {
                    DrawQuad2D(device, px, py, pw, ph, FloatRgbaToD3D(item.color), tex);
                }
            }
        } else if (item.kind == se::overlay::OverlayKind::Sprite) {
            IDirect3DTexture9* tex = GetOrCreateOverlayTexture(device, item.image_abs_path);
            if (tex) {
                float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
                if (item.has_custom_uv) {
                    u0 = item.u0;
                    v0 = item.v0;
                    u1 = item.u1;
                    v1 = item.v1;
                } else {
                    se::overlay::ComputeFlipbookUV(
                        item.cols, item.rows, item.fps, item.loop, item.start_ms, NowMs(),
                        u0, v0, u1, v1);
                }
                DrawQuad2DUV(device, px, py, pw, ph, FloatRgbaToD3D(item.color), tex, u0, v0, u1, v1);
            }
        } else if (item.kind == se::overlay::OverlayKind::Text && g_font) {
            ID3DXFont* drawFont = GetOrCreateScaledFont(device, vpH, item.font_scale);
            const float tx = (item.x >= 0.0f && item.x <= 1.0f) ? (item.x * vpW) : item.x;
            const float ty = (item.y >= 0.0f && item.y <= 1.0f) ? (item.y * vpH) : item.y;
            const LONG boxH = static_cast<LONG>((std::max)(64.0f, 32.0f * (vpH / 1080.0f) * item.font_scale + 32.0f));
            DWORD fmt = DT_NOCLIP;
            RECT rc{};
            if (item.align == se::overlay::TextAlign::Center) {
                fmt |= DT_CENTER;
                rc = {static_cast<LONG>(tx - 400.0f), static_cast<LONG>(ty),
                      static_cast<LONG>(tx + 400.0f), static_cast<LONG>(ty + boxH)};
            } else if (item.align == se::overlay::TextAlign::Right) {
                fmt |= DT_RIGHT;
                rc = {static_cast<LONG>(tx - 800.0f), static_cast<LONG>(ty),
                      static_cast<LONG>(tx), static_cast<LONG>(ty + boxH)};
            } else {
                fmt |= DT_LEFT;
                rc = {static_cast<LONG>(tx), static_cast<LONG>(ty),
                      static_cast<LONG>(tx + 800.0f), static_cast<LONG>(ty + boxH)};
            }
            if (drawFont) {
                drawFont->DrawTextA(nullptr, item.text.c_str(), -1, &rc, fmt, FloatRgbaToD3D(item.color));
            }
        }
    }

    // SetTextUnlimited HudElem overlay pass
    const auto hudTexts = se::overlay::SnapshotHudUnlimitedText();
    if (!hudTexts.empty() && g_font && *reinterpret_cast<const int*>(kClientConnStateAddr) == 10) {
        const auto* base = reinterpret_cast<const std::uint8_t*>(kHudElemsAddr);
        for (const auto& entry : hudTexts) {
            if (entry.elem_index < 0 || entry.elem_index >= static_cast<int>(se::overlay::kMaxHudElems)) continue;
            const std::uint8_t* elem = base + static_cast<std::size_t>(entry.elem_index) * kHudElemStride;
            if (elem[0x6Eu] == 0u) continue; // HE_TYPE_FREE
            float hx = 0.0f, hy = 0.0f;
            std::memcpy(&hx, elem + 0x00u, sizeof(hx));
            std::memcpy(&hy, elem + 0x04u, sizeof(hy));
            const std::uint8_t r = elem[0x18u];
            const std::uint8_t g = elem[0x19u];
            const std::uint8_t b = elem[0x1Au];
            const std::uint8_t a = elem[0x1Bu];
            if (a == 0u) continue;
            const std::uint8_t alignOrg = elem[0x70u];
            const std::uint8_t alignScreen = elem[0x71u];

            float sx = 0.0f, sy = 0.0f;
            se::overlay::ProjectVirtual640x480(hx, hy, alignOrg, alignScreen, vpW, vpH, sx, sy);

            RECT rc{static_cast<LONG>(sx), static_cast<LONG>(sy),
                    static_cast<LONG>(sx + 900.0f), static_cast<LONG>(sy + 200.0f)};
            g_font->DrawTextA(nullptr, entry.text.c_str(), -1, &rc, DT_LEFT | DT_NOCLIP,
                              D3DCOLOR_ARGB(a, r, g, b));
        }
    }

    if (!items.empty() || !hudTexts.empty()) {
        se::overlay::RecordOverlayPass();
    }
}

void RenderDevOverlay(IDirect3DDevice9* device) {
    EnsureDevOverlayDvar();
    if (!g_seDevOverlayDvar || !g_seDevOverlayDvar->current.enabled || !g_devFont) {
        return;
    }

    int activeEnts = 0;
    for (int i = 0; i < MAX_GENTITIES; ++i) {
        const auto* ent = reinterpret_cast<const std::uint8_t*>(&g_entities[i]);
        if (*(ent + 0xDDu) != 0u) ++activeEnts;
    }
    const char* mapname = Dvar_GetString("mapname");
    const char* fsGame = (fs_gameDirVar && fs_gameDirVar->current.string) ? fs_gameDirVar->current.string : "";
    float cx = 0.0f, cy = 0.0f;
    se::input::GetCursorPos(cx, cy);

    char buf[512]{};
    std::snprintf(buf, sizeof(buf),
        "LinkerMod-SE v%s | FPS: %.1f\n"
        "Map: %s  Mod: %s\n"
        "Ents: %d / %d  HUD Mask: 0x%04X\n"
        "Overlays: %u  Shaders: %u  Swaps: %u  Audio: %u\n"
        "Cursor: %s (%.0f, %.0f)  Consume: 0x%04X",
        LMSE_VERSION_STRING, g_smoothedFps,
        mapname ? mapname : "<none>",
        (fsGame && *fsGame) ? fsGame : "<base>",
        activeEnts, MAX_GENTITIES,
        se::overlay::GetHiddenHudMask(),
        static_cast<unsigned int>(se::overlay::OverlayCount()),
        static_cast<unsigned int>(se::overlay::ActivePostShaderCount()),
        static_cast<unsigned int>(se::overlay::SwappedImageCount()),
        static_cast<unsigned int>(se::audio::Engine().ActiveVoiceCount()),
        se::input::GetCursorMode() ? "ON" : "OFF", cx, cy,
        se::input::GetConsumeMask());

    DrawQuad2D(device, 12.0f, 12.0f, 410.0f, 102.0f, D3DCOLOR_ARGB(185, 10, 14, 20), nullptr);
    RECT rc{20, 18, 416, 112};
    g_devFont->DrawTextA(nullptr, buf, -1, &rc, DT_LEFT | DT_NOCLIP, D3DCOLOR_ARGB(255, 225, 245, 255));
}

void OnPrePresent(IDirect3DDevice9* device) {
    if (!device) return;

    const auto nowTp = std::chrono::steady_clock::now();
    const float dtSec = std::chrono::duration<float>(nowTp - g_lastFrameTime).count();
    g_lastFrameTime = nowTp;
    const auto nowMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(nowTp.time_since_epoch()).count());
    SE_GamepadPollFrame(nowMs);
    SE_ProfilerOnFrameEnd();
    if (dtSec > 0.0001f && dtSec < 1.0f) {
        g_smoothedFps = g_smoothedFps * 0.9f + (1.0f / dtSec) * 0.1f;
    }
    const float timeSec = std::chrono::duration<float>(nowTp - g_startTime).count();

    if (g_boundDevice != nullptr && g_boundDevice != device) {
        // L5-01: Dispatch full device-lost / device-reset cleanup across all subsystems.
        IDirect3DDevice9* prevDevice = g_boundDevice;
        OnDeviceLost(prevDevice);
        OnDeviceReset(device);
    }
    g_boundDevice = device;

    // 1. Update camera, 3D audio listener pose & retail depth availability flag
    UpdateCameraAndAudioListener();
    {
        IDirect3DTexture9* depthTex = nullptr;
        bool isIntz = false;
        g_depthSamplingAvailable.store(QueryRetailFloatZTexture(depthTex, isIntz), std::memory_order_release);
    }

    // 2. Apply pending hot-watch reloads & 2D/3D GfxImage texture swaps / unloads on the render thread
    SE_HotWatchTickOnRenderThread(device);
    ProcessPendingImageSwaps(device);

    // 3. Process pre-overlay / pre-shader clean screenshot BEFORE drawing post-shaders / UI / overlays
    ProcessPendingScreenshot(device, false);

    // 3.5. Plugin frame tick & live telemetry FPS sampling
    g_totalPresentFrames.fetch_add(1u, std::memory_order_relaxed);
    SE_DebugRecordFrameDelta(dtSec);
    SE_PluginDispatchFrameTick(dtSec);

    // 4. Zero-cost fast-path exit when no render work and no pending GPU cleanups remain.
    EnsureDevOverlayDvar();
    const bool devOverlayOn = (g_seDevOverlayDvar && g_seDevOverlayDvar->current.enabled);
    const bool pluginDrawOn = SE_PluginHasDrawCallbacks();
    const bool pendingPostShot = se::overlay::HasPendingPostShaderScreenshot();
    const bool hasOutlineComposite = g_outlineMaskDirty;
    const SeUiRenderFn uiRenderCb = g_uiRenderCb.load(std::memory_order_acquire);
    const bool uiPendingCleanup = SE_UiHasPendingCleanup();
    const bool uiActive = (uiRenderCb != nullptr && (devOverlayOn || se::ui::HasAnyActiveUi()));
    const bool assetsV3PendingCleanup = SE_AssetsV3HasPendingCleanup();
    const bool fontOverlaysOn = SE_AssetsV3HasFontOverlays();
    const bool rttActive = se::rtt::HasActiveCameras();
    const bool rttNeedsWork = SE_RttNeedsPresentWork();
    const bool geom3dActive = se::geom3d::HasAnyActiveItems();
    const bool geom3dPendingCleanup = SE_Geom3dHasPendingCleanup();
    const bool pendingPostCleanup = !g_compiledShaders.empty() || g_postRtTex != nullptr || g_postRtTexB != nullptr;
    const bool pendingOverlayTexPurge = g_pendingOverlayTexPurge.load(std::memory_order_acquire);

    const bool hasActiveDrawWork =
        se::overlay::HasAnyRenderWork() || devOverlayOn || pluginDrawOn ||
        pendingPostShot || hasOutlineComposite || uiActive || fontOverlaysOn ||
        rttActive || geom3dActive;
    const bool hasPendingCleanup =
        uiPendingCleanup || assetsV3PendingCleanup || (rttNeedsWork && !rttActive) ||
        geom3dPendingCleanup || pendingPostCleanup || pendingOverlayTexPurge;

    if (!hasActiveDrawWork && !hasPendingCleanup) {
        g_fastpathSkipFrames.fetch_add(1u, std::memory_order_relaxed);
        return;
    }

    if (pendingOverlayTexPurge && g_pendingOverlayTexPurge.exchange(false, std::memory_order_acq_rel)) {
        for (auto& kv : g_overlayTextures) {
            if (kv.second.tex) kv.second.tex->Release();
        }
        g_overlayTextures.clear();
    }

    if (!hasActiveDrawWork) {
        // Drain all pending GPU cleanups on the render thread without allocating draw objects.
        if (pendingPostCleanup) {
            RenderPostShaders(device, 0.0f, 0.0f, timeSec, dtSec);
        }
        if (rttNeedsWork) {
            SE_RttCaptureAndDrawOnPresent(device);
        }
        if (geom3dPendingCleanup) {
            SE_Geom3dRenderOnPresent(device, nullptr, 0.0f);
        }
        if (assetsV3PendingCleanup) {
            SE_AssetsV3RenderFontOverlays(device);
        }
        if (uiPendingCleanup && uiRenderCb != nullptr) {
            uiRenderCb(device);
        }
        return;
    }

    D3DVIEWPORT9 vp{};
    if (FAILED(device->GetViewport(&vp)) || vp.Width == 0u || vp.Height == 0u) {
        return;
    }
    const float vpW = static_cast<float>(vp.Width);
    const float vpH = static_cast<float>(vp.Height);

    EnsureRenderObjects(device);
    if (g_stateBlock) g_stateBlock->Capture();

    if (SUCCEEDED(device->BeginScene())) {
        RenderSilhouetteOutlineComposite(device, vpW, vpH);
        SE_Geom3dRenderOnPresent(device, nullptr, dtSec);
        RenderPostShaders(device, vpW, vpH, timeSec, dtSec);
        RenderWorldPrimitivesAndHighlights(device, se::overlay::GetCamera(), NowMs());
        RenderOverlaysAndUnlimitedHud(device, vpW, vpH);
        SE_RttCaptureAndDrawOnPresent(device);
        SE_AssetsV3RenderFontOverlays(device);
        if (pluginDrawOn) {
            SE_PluginDispatchD3D9Draw(device, vp.Width, vp.Height, timeSec, dtSec);
        }
        if (uiActive || (uiPendingCleanup && uiRenderCb != nullptr)) {
            uiRenderCb(device);
        } else if (devOverlayOn) {
            RenderDevOverlay(device);
        }
        device->EndScene();
        if (pendingPostShot) {
            ProcessPendingScreenshot(device, true);
        }
    }

    if (se::overlay::HasEntityHighlights()) {
        const std::uint32_t f = g_outlineDiag.framesWithHl.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (f == 15u) {
            std::uint32_t activeCnt = 0u;
            {
                std::lock_guard<std::mutex> lock(g_outlineListMutex);
                activeCnt = static_cast<std::uint32_t>(g_activeOutlineInsts.size());
            }
            se::log::Info(
                "render",
                "silhouette_outline active=%u surf_hits=%u mask_draws=%u composites=%u rt=%ux%u(ms=%u)",
                activeCnt,
                g_outlineDiag.surfHits.load(std::memory_order_relaxed),
                g_outlineDiag.maskDraws.load(std::memory_order_relaxed),
                g_outlineDiag.composites.load(std::memory_order_relaxed),
                g_outlineDiag.lastRtW.load(std::memory_order_relaxed),
                g_outlineDiag.lastRtH.load(std::memory_order_relaxed),
                g_outlineDiag.lastRtMs.load(std::memory_order_relaxed));
        }
    }

    if (g_stateBlock) g_stateBlock->Apply();
}

void OnDeviceLost(IDirect3DDevice9* device) {
    if (const SeUiDeviceEventFn lostCb = g_uiLostCb.load(std::memory_order_acquire)) {
        lostCb();
    }
    SE_AssetsV3OnDeviceLost();
    SE_RttOnDeviceLost();
    SE_HotWatchOnDeviceLost();
    SE_Geom3dOnDeviceLost();
    SE_PluginDispatchD3D9DeviceLost(device);
    ReleaseAllDeviceResources();
    g_boundDevice = nullptr;
}

void OnDeviceReset(IDirect3DDevice9* device) {
    if (const SeUiDeviceEventFn resetCb = g_uiResetCb.load(std::memory_order_acquire)) {
        resetCb();
    }
    SE_AssetsV3OnDeviceReset();
    SE_RttOnDeviceReset();
    SE_HotWatchOnDeviceReset();
    SE_Geom3dOnDeviceReset();
    SE_PluginDispatchD3D9DeviceReset(device);
    se::overlay::MarkAllPostShadersDirty();
    se::overlay::RecordDeviceReset();
    // Re-queue any active image swaps so they reload cleanly on the next PrePresent
    std::uint32_t requeued = 0u;
    {
        std::lock_guard<std::mutex> lock(g_swapMapMutex);
        for (const auto& kv : g_swappedImages) {
            if (!kv.second.cached_bytes.empty()) {
                se::overlay::RequestImageSwap(kv.first, kv.second.cached_bytes, "");
                ++requeued;
            }
        }
    }
    se::log::Info("render", "OnDeviceReset handled resets=%u requeued_swaps=%u",
                  static_cast<unsigned int>(se::overlay::GetDeviceResetCount()),
                  static_cast<unsigned int>(requeued));
}

// =========================================================================
// Retail Hooks (Image_Release, Stock HUD Suppression, HudElem Lifecycle)
// =========================================================================

void __cdecl hk_Image_Release(GfxImage* image) {
    if (image) {
        SE_RttOnImageRelease(image);
        SE_Geom3dOnImageRelease(image);
        std::string erasedKey;
        {
            std::lock_guard<std::mutex> lock(g_swapMapMutex);
            for (auto it = g_swappedImages.begin(); it != g_swappedImages.end(); ++it) {
                if (it->second.gfx_image == image) {
                    RestoreSwappedImageRecordLocked(it->second);
                    erasedKey = it->first;
                    // L5-15: Erase entry so stale cached_bytes are never re-queued on next vid_restart.
                    g_swappedImages.erase(it);
                    break;
                }
            }
        }
        if (!erasedKey.empty()) {
            se::overlay::MarkImageSwapProcessed(erasedKey, true);
        }
    }
    Image_Release_o(image);
}

char __cdecl hk_R_ResetDevice() {
    auto* dxDevice = *reinterpret_cast<IDirect3DDevice9* const*>(kDxDevicePtrAddr);
    se::render::NotifyDeviceLost(dxDevice);
    const char ok = R_ResetDevice_o();
    if (ok != 0) {
        auto* postDevice = *reinterpret_cast<IDirect3DDevice9* const*>(kDxDevicePtrAddr);
        se::render::NotifyDeviceReset(postDevice ? postDevice : dxDevice);
    }
    return ok;
}

int __cdecl hk_CG_OwnerDraw(
    uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7, uint32_t a8,
    uint32_t a9, uint32_t a10, uint32_t a11, uint32_t a12,
    uint32_t a13, uint32_t a14, uint32_t a15, uint32_t a16,
    uint32_t a17, uint32_t a18, uint32_t a19, uint32_t a20,
    uint32_t a21, uint32_t a22, uint32_t a23, uint32_t a24,
    uint32_t a25, uint32_t a26) {
    const std::uint32_t mask = se::overlay::GetHiddenHudMask();
    if (mask != se::overlay::kHudNone &&
        se::overlay::IsOwnerDrawHiddenByMask(static_cast<int>(a16), mask)) {
        return 0;
    }
    return CG_OwnerDraw_o(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13,
                          a14, a15, a16, a17, a18, a19, a20, a21, a22, a23, a24, a25, a26);
}

int __cdecl hk_CG_OwnerDrawGraphic(
    uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7, uint32_t a8,
    uint32_t a9, uint32_t a10, uint32_t a11, uint32_t a12,
    uint32_t a13, uint32_t a14, uint32_t a15, uint32_t a16,
    uint32_t a17) {
    const std::uint32_t mask = se::overlay::GetHiddenHudMask();
    if (mask != se::overlay::kHudNone &&
        se::overlay::IsOwnerDrawHiddenByMask(static_cast<int>(a14), mask)) {
        return 0;
    }
    return CG_OwnerDrawGraphic_o(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13,
                                 a14, a15, a16, a17);
}

int __cdecl hk_CG_DrawCrosshair(int localClientNum) {
    const std::uint32_t mask = se::overlay::GetHiddenHudMask();
    if ((mask & se::overlay::kHudCrosshair) != 0u) {
        return 0;
    }
    return CG_DrawCrosshair_o(localClientNum);
}

// CG_DrawHealth (0x00772540) is __usercall expecting cgArray in ESI; patched at its single callsite 0x00655A5A.
void __declspec(naked) hk_CG_DrawHealth() {
    __asm {
        pushfd
        cmp dword ptr [g_seHudHealthHiddenFlag], 0
        jnz skip_health
        popfd
        jmp dword ptr [kCG_DrawHealthAddr]
    skip_health:
        popfd
        ret
    }
}

void __cdecl hk_HECmd_Destroy(unsigned int entref) {
    if ((entref >> 16u) == 1u) {
        se::overlay::ClearHudUnlimitedText(static_cast<int>(entref & 0xFFFFu));
    }
    HECmd_Destroy_o(entref);
}

void __cdecl hk_HECmd_Reset(unsigned int entref) {
    if ((entref >> 16u) == 1u) {
        se::overlay::ClearHudUnlimitedText(static_cast<int>(entref & 0xFFFFu));
    }
    HECmd_Reset_o(entref);
}

char __cdecl hk_R_AddDObjToScene(DObj* obj, void* cpose, int entnum, int renderFxFlags,
                                 float* lightingOrigin, float a6, float a7, float a8,
                                 float radius, char a10, int customMat, void* a12,
                                 int a13, float a14, float a15) {
    if (se::overlay::HasEntityHighlights() && obj && cpose && entnum >= 0 && entnum < 1536) {
        se::overlay::EntityHighlight hl{};
        if (se::overlay::TryGetEntityHighlight(entnum, hl)) {
            HighlightInstance inst{};
            inst.ent_num = entnum;
            const auto* poseBytes = reinterpret_cast<const std::uint8_t*>(cpose);
            std::memcpy(inst.origin, poseBytes + 0x24u, sizeof(inst.origin));
            inst.radius = (obj->radius > 1.0f && obj->radius < 512.0f) ? obj->radius : 32.0f;
            std::memcpy(inst.color, hl.color, sizeof(inst.color));
            inst.through_walls = hl.through_walls;
            inst.width = hl.width;

            const int numModels = static_cast<int>(static_cast<unsigned char>(obj->numModels));
            if (obj->models && numModels > 0 && numModels <= DOBJ_MAX_SUBMODELS) {
                for (int mi = 0; mi < numModels; ++mi) {
                    const XModel* xm = obj->models[mi];
                    if (!xm || !xm->surfs) continue;
                    const int numSurfs = static_cast<int>(static_cast<unsigned char>(xm->numsurfs));
                    if (numSurfs <= 0 || numSurfs > 128) continue;
                    for (int si = 0; si < numSurfs; ++si) {
                        inst.surfs.push_back(&xm->surfs[si]);
                    }
                }
            }
            if (!inst.surfs.empty()) {
                std::lock_guard<std::mutex> lock(g_outlineListMutex);
                if (g_stagingOutlineInsts.size() < se::overlay::kMaxEntityHighlights) {
                    g_stagingOutlineInsts.push_back(std::move(inst));
                    g_outlineDiag.staged.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }
    }
    return R_AddDObjToScene_o(obj, cpose, entnum, renderFxFlags, lightingOrigin,
                              a6, a7, a8, radius, a10, customMat, a12, a13, a14, a15);
}

// Retail 0x03ACDF18 (spotLightSurfs[2], stride 0x2008) has exact capacity 2 (0x03ACDF18..0x03AD1F28),
// immediately followed by scene.sceneDObjVisData (0x03AD1F28), scene.sceneDObjCount (0x03AD1F2C),
// and scene.sceneDObj[] (0x03AD1F30). All three retail writers (0x0071CAC0 BModel, 0x0071CBB0 World,
// 0x0071D050 DObj) iterate 0..lightCount-1 without clamping to 2, causing slot >= 2 to zero
// scene.sceneDObjVisData (NULL memset crash at 0x0043EBC0) or corrupt scene.sceneDObj[] (0x006653C4).
// Clamp lightCount <= 2 at all three entry points.
void __declspec(naked) hk_R_EmitSpotLightBModelSurfs() {
    __asm {
        cmp dword ptr [esp + 4], 2
        jle short bmodel_ok
        mov dword ptr [esp + 4], 2
    bmodel_ok:
        jmp dword ptr [R_EmitSpotLightBModelSurfs_o]
    }
}

void __cdecl hk_R_EmitSpotLightWorldSurfs(const void* lights, int lightCount) {
    if (lightCount > 2) {
        lightCount = 2;
    }
    R_EmitSpotLightWorldSurfs_o(lights, lightCount);
}

void __cdecl hk_R_EmitSpotLightDObjSurfs(const void* lights, int lightCount) {
    if (lightCount > 2) {
        lightCount = 2;
    }
    R_EmitSpotLightDObjSurfs_o(lights, lightCount);
}

void __cdecl hk_R_RenderScene(refdef_s* refdef, int frameTime) {
    static thread_local bool t_inExtraCamSubmit = false;
    const bool isExtraCam = (refdef != nullptr &&
        reinterpret_cast<const std::uint8_t*>(refdef)[0x184E1u] != 0u);
    const bool isMainScene = (refdef && !isExtraCam && !t_inExtraCamSubmit &&
                              refdef->width >= 320u && refdef->height >= 240u);
    if (isMainScene) {
        // Submit spotlights before omni lights so spotlights occupy the lowest light slots [0..1].
        SE_Geom3dSubmitSpotLights();
        if (se::overlay::HasDynamicLights()) {
            const auto lights = se::overlay::PruneAndSnapshotDynamicLights(NowMs());
            for (const auto& l : lights) {
                float org[3] = {l.origin[0], l.origin[1], l.origin[2]};
                kR_AddOmniLightToScene(org, 0, l.radius,
                                       l.rgb[0] * l.intensity,
                                       l.rgb[1] * l.intensity,
                                       l.rgb[2] * l.intensity);
                se::overlay::RecordDynamicLightSubmit();
            }
        }
        if (const SeWorldLightsFn worldLightsCb = g_worldLightsCb.load(std::memory_order_acquire)) {
            worldLightsCb();
        }
        // Retail BlackOps.exe refdef_s::vieworg is at +0x20 (verified in se_render_v3_bridge.cpp,
        // se_audio_v3_bridge.cpp, and se_gameplay_bridge.cpp); upstream r_scene.h omits fov_y at +0x1C.
        constexpr std::size_t kRetailRefdefViewOrgOff = 0x20u;
        const auto* retailViewOrg = reinterpret_cast<const float*>(
            reinterpret_cast<const std::uint8_t*>(refdef) + kRetailRefdefViewOrgOff);
        SE_ClientEntsSubmitToScene(retailViewOrg, 0.016f);

        const bool hasHl = se::overlay::HasEntityHighlights();
        if (hasHl || g_hasActiveOutlineDraws.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lock(g_outlineListMutex);
            if (!hasHl) {
                g_stagingOutlineInsts.clear();
                g_activeOutlineInsts.clear();
                g_hasActiveOutlineDraws.store(false, std::memory_order_release);
            } else if (!g_stagingOutlineInsts.empty()) {
                g_activeOutlineInsts = std::move(g_stagingOutlineInsts);
                g_stagingOutlineInsts.clear();
                g_hasActiveOutlineDraws.store(!g_activeOutlineInsts.empty(), std::memory_order_release);
            }
        }
    }
    R_RenderScene_o(refdef, frameTime);
    if (isMainScene) {
        t_inExtraCamSubmit = true;
        SE_RttSubmitExtraCamOnMainFrame(refdef, NowMs());
        t_inExtraCamSubmit = false;
    }
}

void __cdecl hk_HECmd_SetText(unsigned int entref) {
    if ((entref >> 16u) == 1u) {
        se::overlay::ClearHudUnlimitedText(static_cast<int>(entref & 0xFFFFu));
    }
    HECmd_SetText_o(entref);
}

// =========================================================================
// Helper Argument Extractors
// =========================================================================

const std::vector<std::string> kImageExts = {".png", ".jpg", ".jpeg", ".dds", ".bmp", ".tga"};
const std::vector<std::string> kShaderExts = {".hlsl", ".fx", ".psh"};

bool IsFiniteVec3(const float v[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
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

bool ReadVec3ArgSafe(scriptInstance_t inst, unsigned int idx, float outVec[3]) {
    if (se::vm::GetNumParam(inst) <= idx ||
        se::vm::GetType(idx, inst) != se::vm::kVarVector) {
        return false;
    }
    float tmp[3]{};
    se::vm::GetVector(idx, tmp, inst);
    if (!IsFiniteVec3(tmp)) return false;
    outVec[0] = tmp[0];
    outVec[1] = tmp[1];
    outVec[2] = tmp[2];
    return true;
}

bool IsLiveServerEntity(int entNum) {
    if (entNum < 0 || entNum >= MAX_GENTITIES) return false;
    const auto* gent = reinterpret_cast<const std::uint8_t*>(&g_entities[entNum]);
    return gent[0xDDu] != 0u;
}

int ReadEntNumArgSafe(scriptInstance_t inst, unsigned int idx, bool requireLive) {
    if (se::vm::GetNumParam(inst) <= idx) return -1;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) {
        const int entNum = se::vm::GetInt(idx, inst);
        if (entNum < 0 || entNum >= MAX_GENTITIES) return -1;
        if (requireLive && inst == SCRIPTINSTANCE_SERVER && !IsLiveServerEntity(entNum)) return -1;
        return entNum;
    }
    if (t == se::vm::kVarPointer) {
        const unsigned int objId = se::vm::GetObject(idx, inst);
        if (objId == 0u || se::vm::GetObjectType(inst, objId) != se::vm::kObjTypeEntity) {
            return -1;
        }
        const auto ref = se::vm::GetEntityRef(idx, inst);
        if (ref.classnum != 0u || ref.entnum >= MAX_GENTITIES) {
            return -1;
        }
        const int entNum = static_cast<int>(ref.entnum);
        if (requireLive && inst == SCRIPTINSTANCE_SERVER && !IsLiveServerEntity(entNum)) return -1;
        return entNum;
    }
    return -1;
}

void ReadColorVecAndAlpha(scriptInstance_t inst, unsigned int vecIdx, unsigned int alphaIdx, float outRgba[4]) {
    outRgba[0] = outRgba[1] = outRgba[2] = 1.0f;
    outRgba[3] = 1.0f;
    ReadVec3ArgSafe(inst, vecIdx, outRgba);
    outRgba[3] = ReadNumArg(inst, alphaIdx, 1.0f);
}

// =========================================================================
// GSC / CSC Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LoadImage() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* assetName = ReadStringArgSafe(Inst, 0u);
    const char* relPath = ReadStringArgSafe(Inst, 1u);
    if (!assetName || !*assetName || !relPath || !*relPath) {
        se::vm::AddInt(0, Inst);
        return;
    }
    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, kImageExts, absPath, &reason)) {
        se::log::Warn("render", "SE_LoadImage rejected '%s': %s", relPath, reason.c_str());
        se::vm::AddInt(0, Inst);
        return;
    }
    std::ifstream ifs(absPath, std::ios::binary);
    if (!ifs.is_open()) {
        se::vm::AddInt(0, Inst);
        return;
    }
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(ifs)),
                                    std::istreambuf_iterator<char>());
    if (bytes.empty() || bytes.size() > se::sfs::kMaxFileBytes) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::overlay::RequestImageSwap(assetName, std::move(bytes), relPath) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UnloadImage() {
    const char* assetName = ReadStringArgSafe(Inst, 0u);
    se::vm::AddInt((assetName && *assetName && se::overlay::RequestImageUnload(assetName)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UnloadAllImages() {
    se::overlay::RequestUnloadAllImages();
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_IsImageSwapped() {
    const char* assetName = ReadStringArgSafe(Inst, 0u);
    se::vm::AddInt((assetName && *assetName && se::overlay::IsImageSwapped(assetName)) ? 1 : 0, Inst);
}

struct ImagePrefixSearch {
    std::string prefix_lower;
    std::string found;
};

void __cdecl EnumImagePrefixCallback(XAssetHeader hdr, void* userData) {
    auto* ctx = static_cast<ImagePrefixSearch*>(userData);
    if (!ctx || !ctx->found.empty() || !hdr.image || !hdr.image->name) return;
    const char* name = hdr.image->name;
    if (!*name || name[0] == '$') return;
    if (hdr.image->texture.basemap == nullptr) return;
    std::string low(name);
    std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ctx->prefix_lower.empty() || low.rfind(ctx->prefix_lower, 0u) == 0u) {
        ctx->found = name;
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_FindLoadedImage() {
    ImagePrefixSearch ctx{};
    const char* p = ReadStringArgSafe(Inst, 0u);
    if (p) {
        ctx.prefix_lower = p;
        std::transform(ctx.prefix_lower.begin(), ctx.prefix_lower.end(), ctx.prefix_lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    }
    DB_EnumXAssets(ASSET_TYPE_IMAGE, &EnumImagePrefixCallback, &ctx, false);
    se::vm::AddString(ctx.found.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LoadPostShader() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* name = ReadStringArgSafe(Inst, 0u);
    const char* relPath = ReadStringArgSafe(Inst, 1u);
    const int passOrder = ReadIntArg(Inst, 2u, 0);
    se::vm::AddInt(SE_RenderLoadPostShaderOrdered(name, relPath, passOrder) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UnloadPostShader() {
    const char* name = ReadStringArgSafe(Inst, 0u);
    const bool ok = (name && *name && se::overlay::UnloadPostShader(name));
    if (ok) {
        se::hotwatch::ClearAllShaderTextures(name);
    }
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetShaderEnabled() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* name = ReadStringArgSafe(Inst, 0u);
    const bool en = ReadIntArg(Inst, 1u, 0) != 0;
    se::vm::AddInt((name && *name && se::overlay::SetPostShaderEnabled(name, en)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetShaderParam() {
    if (se::vm::GetNumParam(Inst) < 6) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* name = ReadStringArgSafe(Inst, 0u);
    const int slot = ReadIntArg(Inst, 1u, 1);
    const float x = ReadNumArg(Inst, 2u, 0.0f);
    const float y = ReadNumArg(Inst, 3u, 0.0f);
    const float z = ReadNumArg(Inst, 4u, 0.0f);
    const float w = ReadNumArg(Inst, 5u, 0.0f);
    se::vm::AddInt((name && *name && se::overlay::SetPostShaderParam(name, slot, x, y, z, w)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetPostShaderError() {
    if (se::vm::GetNumParam(Inst) < 1) {
        se::vm::AddString("missing_arg", Inst);
        return;
    }
    const char* name = ReadStringArgSafe(Inst, 0u);
    const std::string err = (name && *name) ? se::overlay::GetPostShaderError(name) : "invalid_name";
    se::vm::AddString(err.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetRenderStats() {
    se::vm::MakeArray(Inst);
    se::vm::AddArrayKeyInt("post_shader_passes", static_cast<int>(se::overlay::GetPostShaderPassCount()), Inst);
    se::vm::AddArrayKeyInt("overlay_passes", static_cast<int>(se::overlay::GetOverlayPassCount()), Inst);
    se::vm::AddArrayKeyInt("swapped_images", static_cast<int>(se::overlay::SwappedImageCount()), Inst);
    se::vm::AddArrayKeyInt("screenshots_saved", static_cast<int>(se::overlay::GetScreenshotsSavedCount()), Inst);
    se::vm::AddArrayKeyInt("device_resets", static_cast<int>(se::overlay::GetDeviceResetCount()), Inst);
    se::vm::AddArrayKeyInt("outline_draws", static_cast<int>(se::overlay::GetOutlineDrawCount()), Inst);
    se::vm::AddArrayKeyInt("dynamic_lights", static_cast<int>(se::overlay::GetDynamicLightCount()), Inst);
    se::vm::AddArrayKeyInt("depth_sampling_available", SE_RenderIsDepthSamplingAvailable() ? 1 : 0, Inst);
    se::vm::AddArrayKeyInt("total_frames", static_cast<int>(g_totalPresentFrames.load(std::memory_order_relaxed)), Inst);
    se::vm::AddArrayKeyInt("fastpath_skips", static_cast<int>(g_fastpathSkipFrames.load(std::memory_order_relaxed)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_CaptureScreenshot() {
    SE_EnsureSandboxRootConfigured();
    const char* relPath = ReadStringArgSafe(Inst, 0u);
    if (!relPath || !*relPath) {
        se::vm::AddInt(0, Inst);
        return;
    }
    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveWritablePath(relPath, absPath, &reason)) {
        se::log::Warn("render", "SE_CaptureScreenshot rejected '%s': %s", relPath, reason.c_str());
        se::vm::AddInt(0, Inst);
        return;
    }
    std::string ext = absPath.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext != ".jpg" && ext != ".jpeg" && ext != ".png" && ext != ".bmp") {
        se::vm::AddInt(0, Inst);
        return;
    }
    const bool includePostShaders = (se::vm::GetNumParam(Inst) >= 2 && ReadIntArg(Inst, 1u, 0) != 0);
    se::vm::AddInt(se::overlay::RequestScreenshot(absPath, includePostShaders) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetScreenshotStatus() {
    const std::string st = se::overlay::GetScreenshotStatus();
    se::vm::AddString(st.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OverlayRect() {
    if (se::vm::GetNumParam(Inst) < 7) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* id = ReadStringArgSafe(Inst, 0u);
    const float x = ReadNumArg(Inst, 1u, 0.0f);
    const float y = ReadNumArg(Inst, 2u, 0.0f);
    const float w = ReadNumArg(Inst, 3u, 0.0f);
    const float h = ReadNumArg(Inst, 4u, 0.0f);
    float rgba[4]{};
    ReadColorVecAndAlpha(Inst, 5u, 6u, rgba);
    const int z = ReadIntArg(Inst, 7u, 0);
    se::vm::AddInt((id && *id && se::overlay::UpsertRect(id, x, y, w, h, rgba, z)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OverlayText() {
    if (se::vm::GetNumParam(Inst) < 7) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* id = ReadStringArgSafe(Inst, 0u);
    const char* text = ReadStringArgSafe(Inst, 1u);
    const float x = ReadNumArg(Inst, 2u, 0.0f);
    const float y = ReadNumArg(Inst, 3u, 0.0f);
    const float scale = ReadNumArg(Inst, 4u, 1.0f);
    float rgba[4]{};
    ReadColorVecAndAlpha(Inst, 5u, 6u, rgba);
    se::overlay::TextAlign align = se::overlay::TextAlign::Left;
    const char* a = ReadStringArgSafe(Inst, 7u);
    if (a) {
        if (_stricmp(a, "center") == 0) align = se::overlay::TextAlign::Center;
        else if (_stricmp(a, "right") == 0) align = se::overlay::TextAlign::Right;
    }
    const int z = ReadIntArg(Inst, 8u, 0);
    se::vm::AddInt((id && *id && text && se::overlay::UpsertText(id, text, x, y, scale, rgba, align, z)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OverlayBar() {
    if (se::vm::GetNumParam(Inst) < 9) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* id = ReadStringArgSafe(Inst, 0u);
    const float x = ReadNumArg(Inst, 1u, 0.0f);
    const float y = ReadNumArg(Inst, 2u, 0.0f);
    const float w = ReadNumArg(Inst, 3u, 0.0f);
    const float h = ReadNumArg(Inst, 4u, 0.0f);
    const float prog = ReadNumArg(Inst, 5u, 0.0f);
    float fg[4]{1, 1, 1, 1}, bg[4]{0, 0, 0, 0.5f};
    ReadColorVecAndAlpha(Inst, 6u, 8u, fg);
    ReadColorVecAndAlpha(Inst, 7u, 8u, bg);
    const int z = ReadIntArg(Inst, 9u, 0);
    se::vm::AddInt((id && *id && se::overlay::UpsertBar(id, x, y, w, h, prog, fg, bg, z)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OverlayImage() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(Inst) < 7) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* id = ReadStringArgSafe(Inst, 0u);
    const char* relPath = ReadStringArgSafe(Inst, 1u);
    const float x = ReadNumArg(Inst, 2u, 0.0f);
    const float y = ReadNumArg(Inst, 3u, 0.0f);
    const float w = ReadNumArg(Inst, 4u, 0.0f);
    const float h = ReadNumArg(Inst, 5u, 0.0f);
    const float alpha = ReadNumArg(Inst, 6u, 1.0f);
    const int z = ReadIntArg(Inst, 7u, 0);
    if (!id || !*id || !relPath || !*relPath) {
        se::vm::AddInt(0, Inst);
        return;
    }
    std::filesystem::path absPath;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, kImageExts, absPath)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::overlay::UpsertImage(id, absPath, x, y, w, h, alpha, z) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OverlaySprite() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(Inst) < 10) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* id = ReadStringArgSafe(Inst, 0u);
    const char* relPath = ReadStringArgSafe(Inst, 1u);
    const float x = ReadNumArg(Inst, 2u, 0.0f);
    const float y = ReadNumArg(Inst, 3u, 0.0f);
    const float w = ReadNumArg(Inst, 4u, 0.0f);
    const float h = ReadNumArg(Inst, 5u, 0.0f);
    const int cols = ReadIntArg(Inst, 6u, 1);
    const int rows = ReadIntArg(Inst, 7u, 1);
    const float fps = ReadNumArg(Inst, 8u, 12.0f);
    const bool loop = ReadIntArg(Inst, 9u, 1) != 0;
    const float alpha = ReadNumArg(Inst, 10u, 1.0f);
    const int z = ReadIntArg(Inst, 11u, 0);
    if (!id || !*id || !relPath || !*relPath) {
        se::vm::AddInt(0, Inst);
        return;
    }
    std::filesystem::path absPath;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, kImageExts, absPath)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::overlay::UpsertSprite(
        id, absPath, x, y, w, h, cols, rows, fps, loop, alpha, z, NowMs()) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OverlaySetUV() {
    if (se::vm::GetNumParam(Inst) < 5) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* id = ReadStringArgSafe(Inst, 0u);
    const float u0 = ReadNumArg(Inst, 1u, 0.0f);
    const float v0 = ReadNumArg(Inst, 2u, 0.0f);
    const float u1 = ReadNumArg(Inst, 3u, 1.0f);
    const float v1 = ReadNumArg(Inst, 4u, 1.0f);
    se::vm::AddInt((id && *id && se::overlay::SetOverlayUV(id, u0, v0, u1, v1)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OverlaySetVisible() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* id = ReadStringArgSafe(Inst, 0u);
    const bool vis = ReadIntArg(Inst, 1u, 1) != 0;
    se::vm::AddInt((id && *id && se::overlay::SetOverlayVisible(id, vis)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OverlayRemove() {
    const char* id = ReadStringArgSafe(Inst, 0u);
    se::vm::AddInt((id && *id && se::overlay::RemoveOverlay(id)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_OverlayClear() {
    se::overlay::ClearOverlays();
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_WorldToScreen() {
    float worldPos[3]{};
    if (!ReadVec3ArgSafe(Inst, 0u, worldPos)) {
        se::vm::AddUndefined(Inst);
        return;
    }
    // Refresh live camera snapshot if called before first Present after move
    const auto cam = se::overlay::GetCamera();
    float sx = 0.0f, sy = 0.0f, dist = 0.0f;
    const bool vis = se::overlay::WorldToScreen(cam, worldPos, sx, sy, dist);
    se::vm::MakeArray(Inst);
    se::vm::AddFloat(sx, Inst);
    se::vm::AddArray(Inst);
    se::vm::AddFloat(sy, Inst);
    se::vm::AddArray(Inst);
    se::vm::AddInt(vis ? 1 : 0, Inst);
    se::vm::AddArray(Inst);
    se::vm::AddFloat(dist, Inst);
    se::vm::AddArray(Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_WorldDrawBeam() {
    float start[3]{}, end[3]{};
    if (se::vm::GetNumParam(Inst) < 6 ||
        !ReadVec3ArgSafe(Inst, 0u, start) ||
        !ReadVec3ArgSafe(Inst, 1u, end)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float width = ReadNumArg(Inst, 2u, 2.0f);
    float rgba[4]{};
    ReadColorVecAndAlpha(Inst, 3u, 4u, rgba);
    const int durMs = ReadIntArg(Inst, 5u, 100);
    se::vm::AddInt(se::overlay::AddBeam(start, end, width, rgba, NowMs(),
        static_cast<std::uint32_t>((std::max)(16, durMs))) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_WorldDrawBillboard() {
    SE_EnsureSandboxRootConfigured();
    float pos[3]{};
    if (se::vm::GetNumParam(Inst) < 6 || !ReadVec3ArgSafe(Inst, 0u, pos)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float w = ReadNumArg(Inst, 1u, 32.0f);
    const float h = ReadNumArg(Inst, 2u, 32.0f);
    float rgba[4]{};
    ReadColorVecAndAlpha(Inst, 3u, 4u, rgba);
    const int durMs = ReadIntArg(Inst, 5u, 100);
    std::string label;
    std::filesystem::path imgPath;
    const char* s = ReadStringArgSafe(Inst, 6u);
    if (s && *s) {
        if (!se::sfs::GlobalFs().ResolveReadableAsset(s, kImageExts, imgPath)) {
            label = s;
        }
    }
    se::vm::AddInt(se::overlay::AddBillboard(pos, w, h, rgba, label, imgPath, NowMs(),
        static_cast<std::uint32_t>((std::max)(16, durMs))) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_WorldDrawBox3D() {
    float center[3]{}, mins[3]{}, maxs[3]{};
    if (se::vm::GetNumParam(Inst) < 6 ||
        !ReadVec3ArgSafe(Inst, 0u, center) ||
        !ReadVec3ArgSafe(Inst, 1u, mins) ||
        !ReadVec3ArgSafe(Inst, 2u, maxs)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float rgba[4]{};
    ReadColorVecAndAlpha(Inst, 3u, 4u, rgba);
    const int durMs = ReadIntArg(Inst, 5u, 100);
    se::vm::AddInt(se::overlay::AddBox3D(center, mins, maxs, rgba, NowMs(),
        static_cast<std::uint32_t>((std::max)(16, durMs))) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetEntityHighlight() {
    if (se::vm::GetNumParam(Inst) < 4) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int entNum = ReadEntNumArgSafe(Inst, 0u, true);
    if (entNum < 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float rgba[4]{};
    ReadColorVecAndAlpha(Inst, 1u, 2u, rgba);
    const bool throughWalls = ReadIntArg(Inst, 3u, 1) != 0;
    se::vm::AddInt(se::overlay::SetEntityHighlight(entNum, rgba, throughWalls) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Method_SetEntityHighlight(scr_entref_t entref) {
    if (entref.classnum != 0u || entref.entnum >= MAX_GENTITIES || se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    if (Inst == SCRIPTINSTANCE_SERVER && !IsLiveServerEntity(static_cast<int>(entref.entnum))) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float rgba[4]{};
    ReadColorVecAndAlpha(Inst, 0u, 1u, rgba);
    const bool throughWalls = ReadIntArg(Inst, 2u, 1) != 0;
    se::vm::AddInt(se::overlay::SetEntityHighlight(entref.entnum, rgba, throughWalls) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearEntityHighlight() {
    const int entNum = ReadEntNumArgSafe(Inst, 0u, false);
    if (entNum < 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::overlay::ClearEntityHighlight(entNum) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Method_ClearEntityHighlight(scr_entref_t entref) {
    if (entref.classnum != 0u || entref.entnum >= MAX_GENTITIES) {
        se::vm::AddInt(0, Inst);
        return;
    }
    se::vm::AddInt(se::overlay::ClearEntityHighlight(entref.entnum) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearAllEntityHighlights() {
    se::overlay::ClearAllEntityHighlights();
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetEntityOutline() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const int entNum = ReadEntNumArgSafe(Inst, 0u, true);
    if (entNum < 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float rgba[4]{1.0f, 1.0f, 1.0f, 1.0f};
    ReadColorVecAndAlpha(Inst, 1u, 2u, rgba);
    const float width = ReadNumArg(Inst, 3u, 1.0f);
    const bool throughWalls = ReadIntArg(Inst, 4u, 1) != 0;
    se::vm::AddInt(SE_RenderSetEntityOutline(entNum, rgba[0], rgba[1], rgba[2], rgba[3], width, throughWalls) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Method_SE_SetEntityOutline(scr_entref_t entref) {
    if (entref.classnum != 0u || entref.entnum >= MAX_GENTITIES || se::vm::GetNumParam(Inst) < 1) {
        se::vm::AddInt(0, Inst);
        return;
    }
    if (Inst == SCRIPTINSTANCE_SERVER && !IsLiveServerEntity(static_cast<int>(entref.entnum))) {
        se::vm::AddInt(0, Inst);
        return;
    }
    float rgba[4]{1.0f, 1.0f, 1.0f, 1.0f};
    ReadColorVecAndAlpha(Inst, 0u, 1u, rgba);
    const float width = ReadNumArg(Inst, 2u, 1.0f);
    const bool throughWalls = ReadIntArg(Inst, 3u, 1) != 0;
    se::vm::AddInt(SE_RenderSetEntityOutline(entref.entnum, rgba[0], rgba[1], rgba[2], rgba[3], width, throughWalls) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearEntityOutline() {
    const int entNum = ReadEntNumArgSafe(Inst, 0u, false);
    if (entNum < 0) {
        se::vm::AddInt(0, Inst);
        return;
    }
    SE_RenderClearEntityOutline(entNum);
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Method_SE_ClearEntityOutline(scr_entref_t entref) {
    if (entref.classnum != 0u || entref.entnum >= MAX_GENTITIES) {
        se::vm::AddInt(0, Inst);
        return;
    }
    SE_RenderClearEntityOutline(entref.entnum);
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearAllEntityOutlines() {
    SE_RenderClearAllEntityOutlines();
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_AddDynamicLight() {
    float origin[3]{}, rgb[3]{};
    if (se::vm::GetNumParam(Inst) < 3 ||
        !ReadVec3ArgSafe(Inst, 0u, origin) ||
        !ReadVec3ArgSafe(Inst, 1u, rgb)) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const float radius = ReadNumArg(Inst, 2u, 128.0f);
    const float intensity = ReadNumArg(Inst, 3u, 1.0f);
    const int durMs = ReadIntArg(Inst, 4u, 150);
    const bool ok = se::overlay::AddDynamicLight(
        origin, rgb, radius, intensity, NowMs(),
        static_cast<std::uint32_t>((std::max)(16, durMs)));
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearDynamicLights() {
    se::overlay::ClearDynamicLights();
    se::vm::AddInt(1, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetStockHudHidden() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* comp = ReadStringArgSafe(Inst, 0u);
    const bool hide = ReadIntArg(Inst, 1u, 1) != 0;
    const bool ok = (comp && *comp && se::overlay::SetStockHudHidden(comp, hide));
    RefreshHealthHiddenFlag();
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_IsStockHudHidden() {
    const char* comp = ReadStringArgSafe(Inst, 0u);
    se::vm::AddInt((comp && *comp && se::overlay::IsStockHudHidden(comp)) ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ResetStockHud() {
    se::overlay::ResetStockHud();
    RefreshHealthHiddenFlag();
    se::vm::AddInt(1, Inst);
}

void __cdecl Method_SetTextUnlimited(scr_entref_t entref) {
    if (entref.classnum != 1u || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    const char* txt = ReadStringArgSafe(SCRIPTINSTANCE_SERVER, 0u);
    if (!txt) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int idx = static_cast<int>(entref.entnum);
    if (idx < 0 || idx >= static_cast<int>(se::overlay::kMaxHudElems)) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    // Verify the HudElem slot is active (hudelem_s::type at +0x6E != HE_TYPE_FREE) before mutating.
    auto* elem = reinterpret_cast<std::uint8_t*>(kHudElemsAddr) + static_cast<std::size_t>(idx) * kHudElemStride;
    if (elem[0x6Eu] == 0u) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    // Clear stock configstring text index (+0x60) so stock HudElem doesn't double-draw
    *reinterpret_cast<std::uint16_t*>(elem + 0x60u) = 0u;
    se::vm::AddInt(se::overlay::SetHudUnlimitedText(idx, txt) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// 3D Debug Draw Builtins (Sphere + SE_Debug* aliases)
// =========================================================================

void DrawWireframeSphere(const float origin[3], float radius, const float color[4], int depthTest, int duration) {
    constexpr int kSegs = 16;
    constexpr float kTwoPi = 6.28318530717958647692f;
    for (int i = 0; i < kSegs; ++i) {
        const float a0 = (static_cast<float>(i) / kSegs) * kTwoPi;
        const float a1 = (static_cast<float>(i + 1) / kSegs) * kTwoPi;
        const float c0 = std::cos(a0) * radius, s0 = std::sin(a0) * radius;
        const float c1 = std::cos(a1) * radius, s1 = std::sin(a1) * radius;

        const float xy0[3] = {origin[0] + c0, origin[1] + s0, origin[2]};
        const float xy1[3] = {origin[0] + c1, origin[1] + s1, origin[2]};
        CL_AddDebugLine(xy0, xy1, color, depthTest, duration);

        const float xz0[3] = {origin[0] + c0, origin[1], origin[2] + s0};
        const float xz1[3] = {origin[0] + c1, origin[1], origin[2] + s1};
        CL_AddDebugLine(xz0, xz1, color, depthTest, duration);

        const float yz0[3] = {origin[0], origin[1] + c0, origin[2] + s0};
        const float yz1[3] = {origin[0], origin[1] + c1, origin[2] + s1};
        CL_AddDebugLine(yz0, yz1, color, depthTest, duration);
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_Sphere() {
    float origin[3]{};
    if (se::vm::GetNumParam(Inst) < 2 || !ReadVec3ArgSafe(Inst, 0u, origin)) return;
    const float radius = (std::max)(1.0f, (std::min)(16384.0f, ReadNumArg(Inst, 1u, 16.0f)));
    float rgba[4]{1.0f, 1.0f, 1.0f, 1.0f};
    ReadColorVecAndAlpha(Inst, 2u, 3u, rgba);
    const int depthTest = ReadIntArg(Inst, 4u, 0);
    const int duration = (std::max)(1, ReadIntArg(Inst, 5u, 1));
    DrawWireframeSphere(origin, radius, rgba, depthTest, duration);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_DebugLine() {
    float start[3]{}, end[3]{};
    if (se::vm::GetNumParam(Inst) < 2 ||
        !ReadVec3ArgSafe(Inst, 0u, start) ||
        !ReadVec3ArgSafe(Inst, 1u, end)) return;
    float rgba[4]{1.0f, 1.0f, 1.0f, 1.0f};
    ReadColorVecAndAlpha(Inst, 2u, 3u, rgba);
    const int depthTest = ReadIntArg(Inst, 4u, 0);
    const int duration = (std::max)(1, ReadIntArg(Inst, 5u, 1));
    CL_AddDebugLine(start, end, rgba, depthTest, duration);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_DebugBox() {
    float origin[3]{}, mins[3]{}, maxs[3]{};
    if (se::vm::GetNumParam(Inst) < 3 ||
        !ReadVec3ArgSafe(Inst, 0u, origin) ||
        !ReadVec3ArgSafe(Inst, 1u, mins) ||
        !ReadVec3ArgSafe(Inst, 2u, maxs)) return;
    float rgba[4]{1.0f, 1.0f, 1.0f, 1.0f};
    ReadColorVecAndAlpha(Inst, 3u, 4u, rgba);
    const int depthTest = ReadIntArg(Inst, 5u, 0);
    const int duration = (std::max)(1, ReadIntArg(Inst, 6u, 1));
    kCL_AddDebugBox(origin, mins, maxs, rgba, depthTest, duration);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_DebugPrint3D() {
    float origin[3]{};
    const char* txt = ReadStringArgSafe(Inst, 1u);
    if (se::vm::GetNumParam(Inst) < 2 || !ReadVec3ArgSafe(Inst, 0u, origin) || !txt) return;
    float rgba[4]{1.0f, 1.0f, 1.0f, 1.0f};
    ReadColorVecAndAlpha(Inst, 2u, 3u, rgba);
    const float scale = (std::max)(0.05f, (std::min)(64.0f, ReadNumArg(Inst, 4u, 1.0f)));
    const int duration = (std::max)(1, ReadIntArg(Inst, 5u, 1));
    kCL_AddDebugString(origin, rgba, scale, txt, duration);
}

} // namespace

void SE_InstallRenderHooks() {
    if (g_renderHooksInstalled) return;
    g_renderHooksInstalled = true;

    se::render::AddPrePresentCallback(&OnPrePresent);
    se::render::AddDeviceLostCallback(&OnDeviceLost);
    se::render::AddDeviceResetCallback(&OnDeviceReset);

    auto& guard = se::GlobalPatchGuard();

    static constexpr std::uint8_t kExpImageRelease[16] = {
        0x56, 0x8B, 0x74, 0x24, 0x08, 0x0F, 0xB6, 0x46,
        0x0B, 0x85, 0xC0, 0x7C, 0x0A, 0x83, 0xF8, 0x01
    };
    static constexpr std::uint8_t kExpCgOwnerDraw[16] = {
        0xA1, 0x14, 0x67, 0xFF, 0x02, 0x83, 0xEC, 0x18,
        0x80, 0x78, 0x18, 0x00, 0x0F, 0x84, 0xB3, 0x08
    };
    static constexpr std::uint8_t kExpCgOwnerDrawGraphic[16] = {
        0xA1, 0x14, 0x67, 0xFF, 0x02, 0x83, 0xEC, 0x18,
        0x80, 0x78, 0x18, 0x00, 0x0F, 0x84, 0xA5, 0x08
    };
    static constexpr std::uint8_t kExpCgDrawCrosshair[16] = {
        0x81, 0xEC, 0x88, 0x00, 0x00, 0x00, 0x55, 0x8B,
        0x2D, 0x54, 0x53, 0xFF, 0x02, 0x56, 0x8D, 0xB5
    };
    static constexpr std::uint8_t kExpCgDrawHealthCall[6] = {
        0xE8, 0xE1, 0xCA, 0x11, 0x00, 0x83
    };
    static constexpr std::uint8_t kExpHeDestroy[16] = {
        0x8B, 0x44, 0x24, 0x04, 0x8B, 0xC8, 0xC1, 0xE9,
        0x10, 0x56, 0x83, 0xF9, 0x01, 0x75, 0x1E, 0x0F
    };
    static constexpr std::uint8_t kExpHeReset[16] = {
        0x8B, 0x44, 0x24, 0x04, 0x8B, 0xC8, 0xC1, 0xE9,
        0x10, 0x83, 0xF9, 0x01, 0x75, 0x13, 0x0F, 0xB7
    };
    static constexpr std::uint8_t kExpHeSetText[16] = {
        0x8B, 0x44, 0x24, 0x04, 0x81, 0xEC, 0x00, 0x04,
        0x00, 0x00, 0x8B, 0xC8, 0x53, 0xC1, 0xE9, 0x10
    };
    static constexpr std::uint8_t kExpRResetDevice[16] = {
        0x83, 0xEC, 0x74, 0xA1, 0xD8, 0x60, 0x96, 0x03,
        0x8B, 0x15, 0x80, 0xFC, 0xB1, 0x03, 0x8B, 0x0D
    };
    static constexpr std::uint8_t kExpRRenderScene[16] = {
        0xB8, 0xE8, 0x14, 0x00, 0x00, 0xE8, 0x26, 0xD2,
        0x29, 0x00, 0x80, 0x3D, 0x41, 0xA6, 0x96, 0x03
    };
    static constexpr std::uint8_t kExpRAddDObjToScene[16] = {
        0x8B, 0x0D, 0xB8, 0xF7, 0xB1, 0x03, 0x8B, 0x54,
        0x24, 0x0C, 0xB8, 0xFF, 0xFF, 0x00, 0x00, 0x83
    };

    const bool ok1 = guard.VerifyAndDetour("Image_Release", 0x00709E10u,
        kExpImageRelease, sizeof(kExpImageRelease),
        reinterpret_cast<void*>(&hk_Image_Release), reinterpret_cast<void**>(&Image_Release_o));
    const bool ok2 = guard.VerifyAndDetour("CG_OwnerDraw", 0x004CBF70u,
        kExpCgOwnerDraw, sizeof(kExpCgOwnerDraw),
        reinterpret_cast<void*>(&hk_CG_OwnerDraw), reinterpret_cast<void**>(&CG_OwnerDraw_o));
    const bool ok2b = guard.VerifyAndDetour("CG_OwnerDrawGraphic", 0x005ACCB0u,
        kExpCgOwnerDrawGraphic, sizeof(kExpCgOwnerDrawGraphic),
        reinterpret_cast<void*>(&hk_CG_OwnerDrawGraphic), reinterpret_cast<void**>(&CG_OwnerDrawGraphic_o));
    const bool ok3 = guard.VerifyAndDetour("CG_DrawCrosshair", 0x004100F0u,
        kExpCgDrawCrosshair, sizeof(kExpCgDrawCrosshair),
        reinterpret_cast<void*>(&hk_CG_DrawCrosshair), reinterpret_cast<void**>(&CG_DrawCrosshair_o));
    const bool ok4 = guard.VerifyAndPatchCall("CG_DrawHealth_Call", 0x00655A5Au,
        kExpCgDrawHealthCall, sizeof(kExpCgDrawHealthCall),
        reinterpret_cast<const void*>(&hk_CG_DrawHealth));
    const bool ok5 = guard.VerifyAndDetour("HECmd_Destroy", 0x007DE470u,
        kExpHeDestroy, sizeof(kExpHeDestroy),
        reinterpret_cast<void*>(&hk_HECmd_Destroy), reinterpret_cast<void**>(&HECmd_Destroy_o));
    const bool ok6 = guard.VerifyAndDetour("HECmd_Reset", 0x007DE430u,
        kExpHeReset, sizeof(kExpHeReset),
        reinterpret_cast<void*>(&hk_HECmd_Reset), reinterpret_cast<void**>(&HECmd_Reset_o));
    const bool ok7 = guard.VerifyAndDetour("HECmd_SetText", 0x007DE4C0u,
        kExpHeSetText, sizeof(kExpHeSetText),
        reinterpret_cast<void*>(&hk_HECmd_SetText), reinterpret_cast<void**>(&HECmd_SetText_o));
    const bool ok8 = guard.VerifyAndDetour("R_ResetDevice", 0x006B86C0u,
        kExpRResetDevice, sizeof(kExpRResetDevice),
        reinterpret_cast<void*>(&hk_R_ResetDevice), reinterpret_cast<void**>(&R_ResetDevice_o));
    const bool ok9 = guard.VerifyAndDetour("R_RenderScene", 0x006C8CD0u,
        kExpRRenderScene, sizeof(kExpRRenderScene),
        reinterpret_cast<void*>(&hk_R_RenderScene), reinterpret_cast<void**>(&R_RenderScene_o));
    const bool ok10 = guard.VerifyAndDetour("R_AddDObjToScene", 0x006BFDF0u,
        kExpRAddDObjToScene, sizeof(kExpRAddDObjToScene),
        reinterpret_cast<void*>(&hk_R_AddDObjToScene), reinterpret_cast<void**>(&R_AddDObjToScene_o));
    static const std::uint8_t kExpREmitSpotBModel[] = {0x83, 0xEC, 0x34, 0x53, 0x8B, 0x5C, 0x24, 0x3C};
    const bool ok11a = guard.VerifyAndDetour("R_EmitSpotLightBModelSurfs", 0x0071CAC0u,
        kExpREmitSpotBModel, sizeof(kExpREmitSpotBModel),
        reinterpret_cast<void*>(&hk_R_EmitSpotLightBModelSurfs),
        &R_EmitSpotLightBModelSurfs_o);
    static const std::uint8_t kExpREmitSpotWorld[] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    const bool ok11b = guard.VerifyAndDetour("R_EmitSpotLightWorldSurfs", 0x0071CBB0u,
        kExpREmitSpotWorld, sizeof(kExpREmitSpotWorld),
        reinterpret_cast<void*>(&hk_R_EmitSpotLightWorldSurfs),
        reinterpret_cast<void**>(&R_EmitSpotLightWorldSurfs_o));
    static const std::uint8_t kExpREmitSpotDObj[] = {0x83, 0xEC, 0x1C, 0xA1, 0x2C, 0x1F, 0xAD, 0x03};
    const bool ok11 = guard.VerifyAndDetour("R_EmitSpotLightDObjSurfs", 0x0071D050u,
        kExpREmitSpotDObj, sizeof(kExpREmitSpotDObj),
        reinterpret_cast<void*>(&hk_R_EmitSpotLightDObjSurfs),
        reinterpret_cast<void**>(&R_EmitSpotLightDObjSurfs_o));

    se::log::Info("render",
        "render hooks installed img_rel=%d ownerdraw=%d ownerdraw_gfx=%d crosshair=%d health=%d he_destroy=%d he_reset=%d he_settext=%d r_reset=%d r_scene=%d r_dobj=%d r_spot_bmodel=%d r_spot_world=%d r_spot_dobj=%d",
        ok1 ? 1 : 0, ok2 ? 1 : 0, ok2b ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0, ok5 ? 1 : 0, ok6 ? 1 : 0, ok7 ? 1 : 0, ok8 ? 1 : 0, ok9 ? 1 : 0, ok10 ? 1 : 0, ok11a ? 1 : 0, ok11b ? 1 : 0, ok11 ? 1 : 0);
}

void SE_RegisterRenderBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };

    regBoth("se_loadimage",               (void*)&Builtin_SE_LoadImage<SCRIPTINSTANCE_SERVER>,               (void*)&Builtin_SE_LoadImage<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_unloadimage",             (void*)&Builtin_SE_UnloadImage<SCRIPTINSTANCE_SERVER>,             (void*)&Builtin_SE_UnloadImage<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_unloadallimages",         (void*)&Builtin_SE_UnloadAllImages<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_UnloadAllImages<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_isimageswapped",          (void*)&Builtin_SE_IsImageSwapped<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_IsImageSwapped<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_findloadedimage",         (void*)&Builtin_SE_FindLoadedImage<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_FindLoadedImage<SCRIPTINSTANCE_CLIENT>);

    regBoth("se_loadpostshader",          (void*)&Builtin_SE_LoadPostShader<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_LoadPostShader<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_unloadpostshader",        (void*)&Builtin_SE_UnloadPostShader<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_UnloadPostShader<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setshaderenabled",        (void*)&Builtin_SE_SetShaderEnabled<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_SetShaderEnabled<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setshaderparam",          (void*)&Builtin_SE_SetShaderParam<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_SetShaderParam<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getpostshadererror",      (void*)&Builtin_SE_GetPostShaderError<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_GetPostShaderError<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getrenderstats",          (void*)&Builtin_SE_GetRenderStats<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_GetRenderStats<SCRIPTINSTANCE_CLIENT>);

    regBoth("se_capturescreenshot",       (void*)&Builtin_SE_CaptureScreenshot<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_CaptureScreenshot<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getscreenshotstatus",     (void*)&Builtin_SE_GetScreenshotStatus<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_GetScreenshotStatus<SCRIPTINSTANCE_CLIENT>);

    regBoth("se_overlayrect",             (void*)&Builtin_SE_OverlayRect<SCRIPTINSTANCE_SERVER>,             (void*)&Builtin_SE_OverlayRect<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_overlaytext",             (void*)&Builtin_SE_OverlayText<SCRIPTINSTANCE_SERVER>,             (void*)&Builtin_SE_OverlayText<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_overlaybar",              (void*)&Builtin_SE_OverlayBar<SCRIPTINSTANCE_SERVER>,              (void*)&Builtin_SE_OverlayBar<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_overlayimage",            (void*)&Builtin_SE_OverlayImage<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_SE_OverlayImage<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_overlaysprite",           (void*)&Builtin_SE_OverlaySprite<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_SE_OverlaySprite<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_overlaysetuv",            (void*)&Builtin_SE_OverlaySetUV<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_SE_OverlaySetUV<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_overlaysetvisible",       (void*)&Builtin_SE_OverlaySetVisible<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_OverlaySetVisible<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_overlayremove",           (void*)&Builtin_SE_OverlayRemove<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_SE_OverlayRemove<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_overlayclear",            (void*)&Builtin_SE_OverlayClear<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_SE_OverlayClear<SCRIPTINSTANCE_CLIENT>);

    regBoth("se_worldtoscreen",           (void*)&Builtin_SE_WorldToScreen<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_SE_WorldToScreen<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_worlddrawbeam",           (void*)&Builtin_SE_WorldDrawBeam<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_SE_WorldDrawBeam<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_worlddrawbillboard",      (void*)&Builtin_SE_WorldDrawBillboard<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_WorldDrawBillboard<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_worlddrawbox3d",          (void*)&Builtin_SE_WorldDrawBox3D<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_WorldDrawBox3D<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setentityhighlight",      (void*)&Builtin_SE_SetEntityHighlight<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_SetEntityHighlight<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_clearentityhighlight",    (void*)&Builtin_SE_ClearEntityHighlight<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_ClearEntityHighlight<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_clearallentityhighlights",(void*)&Builtin_SE_ClearAllEntityHighlights<SCRIPTINSTANCE_SERVER>,(void*)&Builtin_SE_ClearAllEntityHighlights<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_setentityoutline",        (void*)&Builtin_SE_SetEntityOutline<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_SetEntityOutline<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_clearentityoutline",      (void*)&Builtin_SE_ClearEntityOutline<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_ClearEntityOutline<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_clearallentityoutlines",  (void*)&Builtin_SE_ClearAllEntityOutlines<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_ClearAllEntityOutlines<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_adddynamiclight",         (void*)&Builtin_SE_AddDynamicLight<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_AddDynamicLight<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_cleardynamiclights",      (void*)&Builtin_SE_ClearDynamicLights<SCRIPTINSTANCE_SERVER>,      (void*)&Builtin_SE_ClearDynamicLights<SCRIPTINSTANCE_CLIENT>);

    regBoth("se_setstockhudhidden",       (void*)&Builtin_SE_SetStockHudHidden<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_SetStockHudHidden<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_isstockhudhidden",        (void*)&Builtin_SE_IsStockHudHidden<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_IsStockHudHidden<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_resetstockhud",           (void*)&Builtin_SE_ResetStockHud<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_SE_ResetStockHud<SCRIPTINSTANCE_CLIENT>);

    regBoth("sphere",                     (void*)&Builtin_Sphere<SCRIPTINSTANCE_SERVER>,                     (void*)&Builtin_Sphere<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_debugline",               (void*)&Builtin_SE_DebugLine<SCRIPTINSTANCE_SERVER>,               (void*)&Builtin_SE_DebugLine<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_debugbox",                (void*)&Builtin_SE_DebugBox<SCRIPTINSTANCE_SERVER>,                (void*)&Builtin_SE_DebugBox<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_debugsphere",             (void*)&Builtin_Sphere<SCRIPTINSTANCE_SERVER>,                     (void*)&Builtin_Sphere<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_debugprint3d",            (void*)&Builtin_SE_DebugPrint3D<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_SE_DebugPrint3D<SCRIPTINSTANCE_CLIENT>);

    Register(Domain::ServerMethod, "settextunlimited",     (void*)&Method_SetTextUnlimited);
    Register(Domain::ServerMethod, "setentityhighlight",   (void*)&Method_SetEntityHighlight<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientMethod, "setentityhighlight",   (void*)&Method_SetEntityHighlight<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerMethod, "clearentityhighlight", (void*)&Method_ClearEntityHighlight<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientMethod, "clearentityhighlight", (void*)&Method_ClearEntityHighlight<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerMethod, "se_setentityoutline",  (void*)&Method_SE_SetEntityOutline<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientMethod, "se_setentityoutline",  (void*)&Method_SE_SetEntityOutline<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerMethod, "se_clearentityoutline",(void*)&Method_SE_ClearEntityOutline<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientMethod, "se_clearentityoutline",(void*)&Method_SE_ClearEntityOutline<SCRIPTINSTANCE_CLIENT>);

    se::script_reg::RegisterFeature("render_overlays");
    se::script_reg::RegisterFeature("post_shaders");
    se::script_reg::RegisterFeature("multipass_post_shaders");
    se::script_reg::RegisterFeature("depth_sampling");
    se::script_reg::RegisterFeature("flipbook_sprites");
    se::script_reg::RegisterFeature("entity_outlines");
    se::script_reg::RegisterFeature("image_swap");
    se::script_reg::RegisterFeature("stock_hud_control");
    se::script_reg::RegisterFeature("debug_draw");
}

bool SE_HasActiveOutlineDraws() {
    return g_hasActiveOutlineDraws.load(std::memory_order_acquire);
}

void SE_OnPostDrawXModelSurf(GfxCmdBufContext context, const XSurface* xsurf, bool isSkinned, bool uncached) {
    if (!g_hasActiveOutlineDraws.load(std::memory_order_acquire)) return;
    if (!xsurf || !context.source || !context.state) return;

    if (isSkinned) g_outlineDiag.postSkin.fetch_add(1u, std::memory_order_relaxed);
    else g_outlineDiag.postRigid.fetch_add(1u, std::memory_order_relaxed);

    IDirect3DDevice9* dev = context.state->prim.device;
    if (!dev) return;

    // 1. Match xsurf and world position against active highlighted entities
    // Exact retail BlackOps.exe (0x0074AAA6 / 0x0074AB41) offsets on GfxCmdBufSourceState:
    //   +0x0030 = matrices.matrix[0].m[3][0..2] (modelOrigin - eyeOffset)
    //   +0x19F0 = eyeOffset[0..2]
    const auto* srcBytes = reinterpret_cast<const std::uint8_t*>(context.source);
    const auto* realEye = reinterpret_cast<const float*>(srcBytes + 0x19F0u);
    const auto* realM3  = reinterpret_cast<const float*>(srcBytes + 0x0030u);
    float drawPos[3] = {
        realEye[0] + realM3[0],
        realEye[1] + realM3[1],
        realEye[2] + realM3[2]
    };

    bool matched = false;
    bool sawSurfMatch = false;
    float hlColor[4]{1.0f, 1.0f, 1.0f, 1.0f};
    bool throughWalls = false;
    float hlWidth = 1.0f;
    float bestDistSq = 1e30f;

    {
        std::lock_guard<std::mutex> lock(g_outlineListMutex);
        for (const auto& inst : g_activeOutlineInsts) {
            bool hasSurf = false;
            for (const XSurface* s : inst.surfs) {
                if (s == xsurf) {
                    hasSurf = true;
                    break;
                }
            }
            if (!hasSurf) continue;
            sawSurfMatch = true;

            const float deltaX = drawPos[0] - inst.origin[0];
            const float deltaY = drawPos[1] - inst.origin[1];
            const float deltaZ = drawPos[2] - inst.origin[2];
            const float distSq = deltaX * deltaX + deltaY * deltaY + deltaZ * deltaZ;
            const float maxR = isSkinned ? (std::max)(56.0f, inst.radius * 2.0f) : (std::max)(24.0f, inst.radius * 1.5f);
            if (!isSkinned) {
                if (distSq > maxR * maxR) continue;
            } else {
                // Skinned world-space vertices may have identity world matrix (drawPos ~= eyeOffset)
                const bool zeroMtx = (std::fabs(realM3[0]) < 0.01f &&
                                      std::fabs(realM3[1]) < 0.01f &&
                                      std::fabs(realM3[2]) < 0.01f);
                if (!zeroMtx && distSq > (maxR + 48.0f) * (maxR + 48.0f)) continue;
            }
            if (distSq < bestDistSq) {
                bestDistSq = distSq;
                std::memcpy(hlColor, inst.color, sizeof(hlColor));
                throughWalls = inst.through_walls;
                hlWidth = inst.width;
                matched = true;
            }
        }
    }
    if (!matched) {
        if (sawSurfMatch) g_outlineDiag.distFails.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    g_outlineDiag.surfHits.fetch_add(1u, std::memory_order_relaxed);

    // 2. Skip non-main passes (shadow maps, depth prepass, reflection probes)
    DWORD stColorWrite = 0xF;
    dev->GetRenderState(D3DRS_COLORWRITEENABLE, &stColorWrite);
    if ((stColorWrite & 0x7u) == 0u) {
        g_outlineDiag.cwSkips.fetch_add(1u, std::memory_order_relaxed);
        return;
    }

    IDirect3DSurface9* origRt = nullptr;
    IDirect3DSurface9* origDs = nullptr;
    if (FAILED(dev->GetRenderTarget(0, &origRt)) || !origRt) return;
    if (FAILED(dev->GetDepthStencilSurface(&origDs)) || !origDs) {
        origRt->Release();
        return;
    }

    D3DSURFACE_DESC rtDesc{};
    origRt->GetDesc(&rtDesc);
    D3DSURFACE_DESC dsDesc{};
    origDs->GetDesc(&dsDesc);
    IDirect3DSurface9* bb = nullptr;
    D3DSURFACE_DESC bbDesc{};
    bool isMainRt = false;
    if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
        bb->GetDesc(&bbDesc);
        bb->Release();
        g_outlineDiag.lastRtW.store(rtDesc.Width, std::memory_order_relaxed);
        g_outlineDiag.lastRtH.store(rtDesc.Height, std::memory_order_relaxed);
        g_outlineDiag.lastRtFmt.store(static_cast<std::uint32_t>(rtDesc.Format), std::memory_order_relaxed);
        g_outlineDiag.lastRtMs.store(static_cast<std::uint32_t>(dsDesc.MultiSampleType), std::memory_order_relaxed);
        g_outlineDiag.lastBbW.store(bbDesc.Width, std::memory_order_relaxed);
        g_outlineDiag.lastBbH.store(bbDesc.Height, std::memory_order_relaxed);
        isMainRt = (rtDesc.Width >= (bbDesc.Width / 2u) && rtDesc.Height >= (bbDesc.Height / 2u) &&
                    rtDesc.Format != D3DFMT_R32F && rtDesc.Format != D3DFMT_D24S8 &&
                    rtDesc.Format != D3DFMT_D24X8);
    }
    if (!isMainRt) {
        g_outlineDiag.rtSkips.fetch_add(1u, std::memory_order_relaxed);
        origDs->Release();
        origRt->Release();
        return;
    }

    if (!EnsureOutlineShaders(dev) ||
        !EnsureOutlineTargets(dev, rtDesc.Width, rtDesc.Height, dsDesc.MultiSampleType, dsDesc.MultiSampleQuality)) {
        g_outlineDiag.tgtFails.fetch_add(1u, std::memory_order_relaxed);
        origDs->Release();
        origRt->Release();
        return;
    }

    const auto* surfBytes = reinterpret_cast<const std::uint8_t*>(xsurf);
    const UINT vertCount = static_cast<UINT>(*reinterpret_cast<const std::uint16_t*>(surfBytes + 4u));
    const UINT triCount = static_cast<UINT>(*reinterpret_cast<const std::uint16_t*>(surfBytes + 6u));
    if (vertCount == 0u || triCount == 0u) {
        origDs->Release();
        origRt->Release();
        return;
    }

    IDirect3DIndexBuffer9* origIb = nullptr;
    bool swappedIb = false;
    if (uncached) {
        auto* staticIb = *reinterpret_cast<IDirect3DIndexBuffer9* const*>(surfBytes + 44u);
        if (!staticIb) {
            origDs->Release();
            origRt->Release();
            return;
        }
        dev->GetIndices(&origIb);
        dev->SetIndices(staticIb);
        swappedIb = true;
    }

    // Save touched D3D9 states cleanly
    IDirect3DPixelShader9* origPs = nullptr;
    dev->GetPixelShader(&origPs);
    float origC0[4]{};
    dev->GetPixelShaderConstantF(0, origC0, 1);

    DWORD stAlphaBlend = 0, stAlphaTest = 0, stZEnable = 0, stZWrite = 0, stZFunc = 0;
    DWORD stScissor = 0, stStencil = 0;
    dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &stAlphaBlend);
    dev->GetRenderState(D3DRS_ALPHATESTENABLE, &stAlphaTest);
    dev->GetRenderState(D3DRS_ZENABLE, &stZEnable);
    dev->GetRenderState(D3DRS_ZWRITEENABLE, &stZWrite);
    dev->GetRenderState(D3DRS_ZFUNC, &stZFunc);
    dev->GetRenderState(D3DRS_SCISSORTESTENABLE, &stScissor);
    dev->GetRenderState(D3DRS_STENCILENABLE, &stStencil);
    g_outlineDiag.lastZFunc.store(static_cast<std::uint32_t>(stZFunc), std::memory_order_relaxed);

    IDirect3DSurface9* origRt1 = nullptr;
    dev->GetRenderTarget(1, &origRt1);
    if (origRt1) {
        dev->SetRenderTarget(1, nullptr);
    }

    D3DVIEWPORT9 origVp{};
    const bool hasOrigVp = SUCCEEDED(dev->GetViewport(&origVp));

    const HRESULT hrSetRt = dev->SetRenderTarget(0, g_outlineMaskSurf);
    g_outlineDiag.lastSetRtHr.store(static_cast<std::uint32_t>(hrSetRt), std::memory_order_relaxed);
    if (SUCCEEDED(hrSetRt)) {
        if (!g_outlineMaskDirty) {
            dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0x00000000u, 1.0f, 0);
            g_outlineMaskDirty = true;
            g_activeOutlineWidth = hlWidth;
        } else if (hlWidth > g_activeOutlineWidth) {
            g_activeOutlineWidth = hlWidth;
        }
        const float maskCol[4] = {
            hlColor[0], hlColor[1], hlColor[2],
            throughWalls ? 0.50f : 1.0f
        };
        dev->SetPixelShader(g_psOutlineMask);
        dev->SetPixelShaderConstantF(0, maskCol, 1);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xFu);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        if (throughWalls) {
            dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        } else {
            const DWORD zCmp = (stZFunc == D3DCMP_GREATER || stZFunc == D3DCMP_GREATEREQUAL)
                ? D3DCMP_GREATEREQUAL : D3DCMP_LESSEQUAL;
            dev->SetRenderState(D3DRS_ZENABLE, TRUE);
            dev->SetRenderState(D3DRS_ZFUNC, zCmp);
        }

        dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, vertCount, 0, triCount);
        se::overlay::RecordOutlineDraw();
        g_outlineDiag.maskDraws.fetch_add(1u, std::memory_order_relaxed);

        dev->SetRenderTarget(0, origRt);
        if (hasOrigVp) {
            dev->SetViewport(&origVp);
        }
    } else {
        g_outlineDiag.tgtFails.fetch_add(1u, std::memory_order_relaxed);
    }

    if (origRt1) {
        dev->SetRenderTarget(1, origRt1);
        origRt1->Release();
    }

    dev->SetPixelShader(origPs);
    dev->SetPixelShaderConstantF(0, origC0, 1);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, stAlphaBlend);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, stAlphaTest);
    dev->SetRenderState(D3DRS_ZENABLE, stZEnable);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, stZWrite);
    dev->SetRenderState(D3DRS_ZFUNC, stZFunc);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, stColorWrite);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, stScissor);
    dev->SetRenderState(D3DRS_STENCILENABLE, stStencil);

    if (swappedIb) {
        dev->SetIndices(origIb);
        if (origIb) origIb->Release();
    }
    if (origPs) origPs->Release();
    origDs->Release();
    origRt->Release();
}

void SE_ShutdownRender(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER) return;
    se::overlay::ResetForMapShutdown();
    g_pendingOverlayTexPurge.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(g_outlineListMutex);
        g_stagingOutlineInsts.clear();
        g_activeOutlineInsts.clear();
        g_hasActiveOutlineDraws.store(false, std::memory_order_release);
    }
    g_outlineMaskDirty = false;
    g_activeOutlineWidth = 1.0f;
    SE_ClearTagAtomCache();
    RefreshHealthHiddenFlag();
}

// =========================================================================
// Wave 11 Exported Integration Hooks & C++ Helpers
// =========================================================================

void SE_RenderRegisterUiCallbacks(SeUiRenderFn onRender, SeUiDeviceEventFn onLost, SeUiDeviceEventFn onReset) {
    g_uiRenderCb.store(onRender, std::memory_order_release);
    g_uiLostCb.store(onLost, std::memory_order_release);
    g_uiResetCb.store(onReset, std::memory_order_release);
}

void SE_RenderRegisterWorldLightsCallback(SeWorldLightsFn onSubmitLights) {
    g_worldLightsCb.store(onSubmitLights, std::memory_order_release);
}

bool SE_RenderIsDepthSamplingAvailable() {
    if (g_depthSamplingAvailable.load(std::memory_order_acquire)) {
        return true;
    }
    IDirect3DTexture9* tex = nullptr;
    bool isIntz = false;
    const bool ok = QueryRetailFloatZTexture(tex, isIntz);
    g_depthSamplingAvailable.store(ok, std::memory_order_release);
    return ok;
}

bool SE_RenderSetEntityOutline(int entNum, float r, float g, float b, float a, float width, bool throughWalls) {
    const float rgba[4] = {r, g, b, a};
    return se::overlay::SetEntityHighlight(entNum, rgba, throughWalls, width);
}

void SE_RenderClearEntityOutline(int entNum) {
    se::overlay::ClearEntityHighlight(entNum);
}

void SE_RenderClearAllEntityOutlines() {
    se::overlay::ClearAllEntityHighlights();
}

bool SE_RenderLoadPostShaderOrdered(const char* id, const char* relPath, int passOrder) {
    SE_EnsureSandboxRootConfigured();
    if (!id || !*id || !relPath || !*relPath) {
        return false;
    }
    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, kShaderExts, absPath, &reason)) {
        se::log::Warn("render", "SE_LoadPostShader rejected '%s': %s", relPath, reason.c_str());
        return false;
    }
    std::ifstream ifs(absPath, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::string src((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (src.empty() || src.size() > 262144u) {
        return false;
    }
    return se::overlay::RegisterPostShader(id, src, relPath, passOrder);
}

std::uint64_t SE_GetTotalPresentFrames() {
    return g_totalPresentFrames.load(std::memory_order_relaxed);
}

bool SE_IsActiveGameplayForOverlays() {
    const int connState = *reinterpret_cast<const int*>(kClientConnStateAddr);
    if (connState != 10) return false; // Require CA_ACTIVE
    const std::uint32_t keyCatchers = *reinterpret_cast<const std::uint32_t*>(kClientKeyCatchersAddr);
    if ((keyCatchers & kKeyCatchUiMask) != 0u) return false; // Hide during pause/menu UI
    dvar_s* clPaused = Dvar_FindVar("cl_paused");
    if (clPaused && clPaused->current.integer != 0) return false;
    return true;
}

void SE_RenderRestoreSwappedImageIfOwned(GfxImage* image) {
    if (!image) return;
    std::string evictedKey;
    {
        std::lock_guard<std::mutex> lock(g_swapMapMutex);
        for (auto it = g_swappedImages.begin(); it != g_swappedImages.end(); ++it) {
            if (it->second.gfx_image == image) {
                RestoreSwappedImageRecordLocked(it->second);
                evictedKey = it->first;
                g_swappedImages.erase(it);
                break;
            }
        }
    }
    if (!evictedKey.empty()) {
        se::overlay::MarkImageSwapProcessed(evictedKey, true);
    }
}
