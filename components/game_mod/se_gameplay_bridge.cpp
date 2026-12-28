#include "stdafx.h"
#include "se_gameplay_bridge.hpp"
#include "se_prof_snap_bridge.hpp"
#include "../se_core/se_profiler.hpp"
#include "se_gameplay_v3_bridge.hpp"
#include "se_events.hpp"
#include "se_plugin_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_stdlib_bridge.hpp"

#include "../se_core/se_event_registry.hpp"
#include "../se_core/se_gameplay_state.hpp"
#include "../se_core/se_input_state.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_overlay_state.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_plugin_host.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// =========================================================================
// Verified Retail BlackOps.exe Addresses (0x00400000)
// =========================================================================

using PmoveSingle_t = int(__cdecl*)(void* pm);
using PM_playerTrace_t = int(__cdecl*)(void* pm, void* results, const float* start,
                                       const float* mins, const float* maxs, const float* end,
                                       int passEntityNum, int contentMask);
using BG_WeaponFireRecoil_t = float*(__cdecl*)(playerState_s* ps, float* vVelocity, float* kickAVel);
using BG_GetSpreadForWeapon_t = float*(__cdecl*)(playerState_s* ps, WeaponDef* weapDef,
                                                 float* minSpread, float* maxSpread);
using PM_GetSprintLeft_t = int(__cdecl*)(playerState_s* ps);
using CG_CalcViewValues_t = void(__cdecl*)(int localClientNum);
using CG_CalcFov_t = void(__cdecl*)(int localClientNum, float fov_x);
using CG_AddPlayerWeapon_t = int(__cdecl*)(int localClientNum, float* gunOrientation,
                                           playerState_s* ps, void* cent, int drawGun);
using Actor_Think_t = std::uintptr_t(__cdecl*)(gentity_s* ent);

using AnglesToAxis_t = void(__cdecl*)(const float* angles, float (*axis)[3]);
using AxisToAngles_t = void(__cdecl*)(const float (*axis)[3], float* angles);
using DB_FindXAssetHeader_t = XAssetHeader(__cdecl*)(XAssetType type, const char* name, bool errorIfMissing, int waitTime);
using DObjGetBoneIndex_t = int(__cdecl*)(DObj* obj, unsigned short name, unsigned char* index, int modelIndex);
using DObjSetHidePartBits_t = void(__cdecl*)(DObj* obj, const unsigned int* partBits);
using CG_DObjGetWorldTagMatrix_t = int(__cdecl*)(void* cpose, DObj* obj, unsigned short tagName,
                                                 float (*outAxis)[3], float* outPos);
using DObjCreate_t = int(__cdecl*)(const void* dobjModels, std::size_t numModels, void* tree,
                                   void* outDobj, short entnum, char ignoreCollision,
                                   char isPlayer, char localClientNum);
using DObjFree_t = void(__cdecl*)(void* dobj);
using R_AddDObjToScene_t = char(__cdecl*)(DObj* obj, void* cpose, int entnum, int renderFxFlags,
                                          float* lightingOrigin, float a6, float a7, float a8,
                                          float radius, char a10, int customMat, void* a12,
                                          int a13, float a14, float a15);
using Com_GetServerDObj_t = DObj*(__cdecl*)(int entnum);
using G_GetEntAnimTree_t = void*(__cdecl*)(gentity_s* ent);
using Scr_AddPathnode_t = void(__cdecl*)(pathnode_t* node, int inst);
using Scr_GetPathnode_t = pathnode_t*(__cdecl*)(unsigned int paramIdx, int inst);
using Path_ConnectNodes_t = int(__cdecl*)(pathnode_t* fromNode, pathnode_t* toNode);
using Path_DisconnectNodes_t = int(__cdecl*)(pathnode_t* fromNode, pathnode_t* toNode);

const auto kPM_playerTrace          = reinterpret_cast<PM_playerTrace_t>(0x00445210u);
const auto kCG_CalcFov              = reinterpret_cast<CG_CalcFov_t>(0x0060BC30u);
const auto kAnglesToAxis            = reinterpret_cast<AnglesToAxis_t>(0x00442990u);
const auto kAxisToAngles            = reinterpret_cast<AxisToAngles_t>(0x004B5300u);
const auto kDB_FindXAssetHeader     = reinterpret_cast<DB_FindXAssetHeader_t>(0x00699370u);
const auto kDObjGetBoneIndex        = reinterpret_cast<DObjGetBoneIndex_t>(0x005F8A90u);
const auto kDObjSetHidePartBits     = reinterpret_cast<DObjSetHidePartBits_t>(0x005AE010u);
const auto kCG_DObjGetWorldTagMat   = reinterpret_cast<CG_DObjGetWorldTagMatrix_t>(0x004BB2E0u);
const auto kDObjCreate              = reinterpret_cast<DObjCreate_t>(0x00433870u);
const auto kDObjFree                = reinterpret_cast<DObjFree_t>(0x004F39B0u);
const auto kR_AddDObjToScene        = reinterpret_cast<R_AddDObjToScene_t>(0x006BFDF0u);
const auto kCom_GetServerDObj       = reinterpret_cast<Com_GetServerDObj_t>(0x0047E340u);
const auto kG_GetEntAnimTree        = reinterpret_cast<G_GetEntAnimTree_t>(0x00603120u);
const auto kScr_AddPathnode         = reinterpret_cast<Scr_AddPathnode_t>(0x0062C140u);
const auto kScr_GetPathnode         = reinterpret_cast<Scr_GetPathnode_t>(0x0042D010u);
const auto kPath_ConnectNodes       = reinterpret_cast<Path_ConnectNodes_t>(0x00679F50u);
const auto kPath_DisconnectNodes    = reinterpret_cast<Path_DisconnectNodes_t>(0x0050E8A0u);

constexpr std::uintptr_t kCgArrayPtrAddr       = 0x02FF5354u;
constexpr std::uintptr_t kViewModelInfoPtrAddr = 0x00C1C6D8u;
constexpr std::uintptr_t kLevelTimeAddr        = 0x01C04890u;
constexpr std::uintptr_t kGAiDvarPtrAddr       = 0x01B4C780u;
constexpr std::uintptr_t kBgGravityDvarPtrAddr = 0x00BCAEFCu;
constexpr std::uintptr_t kXAnimInfoPoolAddr    = 0x02770FD8u;

constexpr std::size_t kCgRefdefViewOrgOff      = 0x8C120u;
constexpr std::size_t kCgRefdefViewAxisOff     = 0x8C134u;
constexpr std::size_t kCgRefdefViewAnglesOff   = 0xA4620u;
constexpr std::size_t kCgViewModelPoseOff      = 0xC5E04u;
constexpr std::size_t kPoseOriginOff           = 0x24u;
constexpr std::size_t kPoseAnglesOff           = 0x30u;

PmoveSingle_t           PmoveSingle_o           = nullptr;
BG_WeaponFireRecoil_t   BG_WeaponFireRecoil_o   = nullptr;
BG_GetSpreadForWeapon_t BG_GetSpreadForWeapon_o = nullptr;
PM_GetSprintLeft_t      PM_GetSprintLeft_o      = nullptr;
CG_CalcViewValues_t     CG_CalcViewValues_o     = nullptr;
CG_AddPlayerWeapon_t    CG_AddPlayerWeapon_o    = nullptr;
Actor_Think_t           Actor_Think_o           = nullptr;

bool g_gameplayHooksInstalled = false;

std::uint64_t NowSteadyMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::string ToLowerAscii(const char* s) {
    if (!s) return {};
    std::string out;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
        out.push_back(static_cast<char>(std::tolower(*p)));
    }
    return out;
}

int SafeFloatToInt(float v, int fallback = 0, int minVal = INT_MIN, int maxVal = INT_MAX) {
    if (!std::isfinite(v)) return fallback;
    const double d = static_cast<double>(v);
    if (d <= static_cast<double>(minVal)) return minVal;
    if (d >= static_cast<double>(maxVal)) return maxVal;
    return static_cast<int>(d);
}

std::uint32_t SafeFloatToUInt32(float v, std::uint32_t fallback = 0u, std::uint32_t maxVal = 600000u) {
    if (!std::isfinite(v) || v <= 0.0f) return fallback;
    const double d = static_cast<double>(v);
    if (d >= static_cast<double>(maxVal)) return maxVal;
    return static_cast<std::uint32_t>(d);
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

bool TryGetIntParam(unsigned int idx, scriptInstance_t inst, int& outVal) {
    if (se::vm::GetNumParam(inst) <= idx) return false;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) {
        outVal = se::vm::GetInt(idx, inst);
        return true;
    }
    if (t == se::vm::kVarFloat) {
        const float f = se::vm::GetFloat(idx, inst);
        if (!std::isfinite(f)) return false;
        outVal = SafeFloatToInt(f, 0);
        return true;
    }
    return false;
}

bool TryGetVectorParam(unsigned int idx, scriptInstance_t inst, float outVec[3]) {
    if (se::vm::GetNumParam(inst) <= idx) return false;
    if (se::vm::GetType(idx, inst) != se::vm::kVarVector) return false;
    se::vm::GetVector(idx, outVec, inst);
    return std::isfinite(outVec[0]) && std::isfinite(outVec[1]) && std::isfinite(outVec[2]);
}

bool IsArrayOrStructObject(scriptInstance_t inst, unsigned int objId) {
    if (objId == 0u) return false;
    const unsigned int objType = se::vm::GetObjectType(inst, objId);
    return objType == se::vm::kObjTypeArray || objType == se::vm::kObjTypeStruct ||
           objType == se::vm::kObjTypeObject;
}

float GetParamNumber(unsigned int idx, scriptInstance_t inst, float fallback = 0.0f) {
    float v = fallback;
    return TryGetFiniteFloatParam(idx, inst, v) ? v : fallback;
}

gentity_s* ResolveEntityRef(scr_entref_t entref) {
    if (entref.classnum != 0u || entref.entnum >= MAX_GENTITIES) return nullptr;
    gentity_s* ent = &g_entities[entref.entnum];
    if (reinterpret_cast<const std::uint8_t*>(ent)[0xDDu] == 0u) return nullptr;
    return ent;
}

// =========================================================================
// Small Quaternion & Matrix Helpers
// =========================================================================

void EulerDegToQuat(float pitchDeg, float yawDeg, float rollDeg, float q[4]) {
    constexpr float kDegToRad = 0.017453292519943295f;
    const float hp = pitchDeg * kDegToRad * 0.5f;
    const float hy = yawDeg * kDegToRad * 0.5f;
    const float hr = rollDeg * kDegToRad * 0.5f;
    const float cp = std::cos(hp), sp = std::sin(hp);
    const float cy = std::cos(hy), sy = std::sin(hy);
    const float cr = std::cos(hr), sr = std::sin(hr);
    // Quake/CoD convention: yaw(Z) * pitch(Y) * roll(X)
    q[0] = sr * cp * cy - cr * sp * sy;
    q[1] = cr * sp * cy + sr * cp * sy;
    q[2] = cr * cp * sy - sr * sp * cy;
    q[3] = cr * cp * cy + sr * sp * sy;
}

void QuatMultiply(const float a[4], const float b[4], float out[4]) {
    const float x = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    const float y = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    const float z = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    const float w = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
    const float len = std::sqrt(x * x + y * y + z * z + w * w);
    const float inv = (len > 1e-6f) ? (1.0f / len) : 1.0f;
    out[0] = x * inv;
    out[1] = y * inv;
    out[2] = z * inv;
    out[3] = w * inv;
}

void MatrixMultiply3x3(const float a[3][3], const float b[3][3], float out[3][3]) {
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            out[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
        }
    }
}

// =========================================================================
// Global WeaponDef Auto-Reverting Editor Table
// =========================================================================

enum class WeapFieldKind : std::uint8_t {
    Int32,
    Float32,
    Bool8
};

struct WeapFieldSpec {
    const char* name;
    bool inVariant;     // true = WeaponVariantDef, false = WeaponDef
    std::size_t offset;
    WeapFieldKind kind;
};

static constexpr WeapFieldSpec kWeapFields[] = {
    {"clipsize",            true,  0x20u,  WeapFieldKind::Int32},
    {"reloadtime",          true,  0x24u,  WeapFieldKind::Int32},
    {"reloademptytime",     true,  0x28u,  WeapFieldKind::Int32},
    {"adstransintime",      true,  0x34u,  WeapFieldKind::Int32},
    {"adstransouttime",     true,  0x38u,  WeapFieldKind::Int32},
    {"adszoomfov1",         true,  0x64u,  WeapFieldKind::Float32},
    {"adszoomfov2",         true,  0x68u,  WeapFieldKind::Float32},
    {"adszoomfov3",         true,  0x6Cu,  WeapFieldKind::Float32},
    {"penetratetype",       false, 0x24u,  WeapFieldKind::Int32},
    {"sprintscale",         false, 0x22Cu, WeapFieldKind::Float32},
    {"startammo",           false, 0x33Cu, WeapFieldKind::Int32},
    {"maxammo",             false, 0x344u, WeapFieldKind::Int32},
    {"shotcount",           false, 0x348u, WeapFieldKind::Int32},
    {"unlimitedammo",       false, 0x358u, WeapFieldKind::Bool8},
    {"damage",              false, 0x35Cu, WeapFieldKind::Int32},
    {"firetime",            false, 0x3ACu, WeapFieldKind::Int32},
    {"droptime",            false, 0x3F8u, WeapFieldKind::Int32},
    {"quickdroptime",       false, 0x404u, WeapFieldKind::Int32},
    {"quickraisetime",      false, 0x408u, WeapFieldKind::Int32},
    {"sprintintime",        false, 0x418u, WeapFieldKind::Int32},
    {"sprintouttime",       false, 0x420u, WeapFieldKind::Int32},
    {"movespeedscale",      false, 0x4A8u, WeapFieldKind::Float32},
    {"adsmovespeedscale",   false, 0x4ACu, WeapFieldKind::Float32},
    {"hipspreadstandmin",   false, 0x4CCu, WeapFieldKind::Float32},
    {"hipspreadduckedmin",  false, 0x4D0u, WeapFieldKind::Float32},
    {"hipspreadpronemin",   false, 0x4D4u, WeapFieldKind::Float32},
    {"hipspreadstandmax",   false, 0x4D8u, WeapFieldKind::Float32},
    {"bulletimpactexplode", false, 0x62Du, WeapFieldKind::Bool8},
    {"adsspread",           false, 0x6C8u, WeapFieldKind::Float32},
    {"mindamage",           false, 0x7A0u, WeapFieldKind::Int32},
    {"maxdamagerange",      false, 0x7A8u, WeapFieldKind::Float32},
    {"mindamagerange",      false, 0x7ACu, WeapFieldKind::Float32},
};

const WeapFieldSpec* FindWeapField(const char* name) {
    if (!name) return nullptr;
    const std::string low = ToLowerAscii(name);
    for (const auto& f : kWeapFields) {
        if (low == f.name) return &f;
    }
    return nullptr;
}

struct SavedWeapFieldBackup {
    std::uint32_t weaponIndex = 0u;
    void* addr = nullptr;
    WeapFieldKind kind = WeapFieldKind::Int32;
    std::uint32_t origBits = 0u;
};

std::mutex g_weapBackupMutex;
std::vector<SavedWeapFieldBackup> g_weapBackups;

void RecordWeapBackupIfNeeded(std::uint32_t weapIdx, void* addr, WeapFieldKind kind) {
    std::lock_guard<std::mutex> lock(g_weapBackupMutex);
    for (const auto& b : g_weapBackups) {
        if (b.addr == addr) return;
    }
    SavedWeapFieldBackup b{};
    b.weaponIndex = weapIdx;
    b.addr = addr;
    b.kind = kind;
    if (kind == WeapFieldKind::Bool8) {
        b.origBits = *reinterpret_cast<const std::uint8_t*>(addr);
    } else {
        std::memcpy(&b.origBits, addr, 4u);
    }
    g_weapBackups.push_back(b);
}

void RevertWeapBackupsForWeapon(std::uint32_t weaponIndex) {
    std::lock_guard<std::mutex> lock(g_weapBackupMutex);
    for (auto it = g_weapBackups.begin(); it != g_weapBackups.end();) {
        if (weaponIndex == 0u || it->weaponIndex == weaponIndex) {
            if (it->addr) {
                if (it->kind == WeapFieldKind::Bool8) {
                    *reinterpret_cast<std::uint8_t*>(it->addr) = static_cast<std::uint8_t>(it->origBits & 0xFFu);
                } else {
                    std::memcpy(it->addr, &it->origBits, 4u);
                }
            }
            it = g_weapBackups.erase(it);
        } else {
            ++it;
        }
    }
}

// =========================================================================
// Local Viewmodel Camo Swap & Dynamic Attachment DObj Cache
// =========================================================================

std::mutex g_vmRenderMutex;
std::string g_activeCamoImageName;
std::string g_activeCamoAbsPath;

struct CachedAttachDObj {
    XModel* model = nullptr;
    alignas(16) std::uint8_t dobjBuf[128]{};
    alignas(16) std::uint8_t poseBuf[0x60]{};
    bool created = false;
};

std::unordered_map<std::string, CachedAttachDObj> g_attachDobjs;

struct DObjModel_s {
    XModel* model;
    std::uint16_t boneName;
    bool ignoreCollision;
    std::uint8_t pad;
};
static_assert(sizeof(DObjModel_s) == 8, "DObjModel_s must be 8 bytes");

void FreeAllAttachmentDObjs() {
    std::lock_guard<std::mutex> lock(g_vmRenderMutex);
    for (auto& kv : g_attachDobjs) {
        if (kv.second.created) {
            kDObjFree(kv.second.dobjBuf);
            kv.second.created = false;
            kv.second.model = nullptr;
        }
    }
    g_attachDobjs.clear();
}

void ClearActiveCamoSwap() {
    std::lock_guard<std::mutex> lock(g_vmRenderMutex);
    if (!g_activeCamoImageName.empty()) {
        se::overlay::RequestImageUnload(g_activeCamoImageName);
        g_activeCamoImageName.clear();
        g_activeCamoAbsPath.clear();
    }
}

std::string FindWeaponPrimaryDiffuseImageName(unsigned int weaponIndex) {
    if (weaponIndex == 0u || weaponIndex >= BG_GetNumWeapons()) return {};
    WeaponDef* wd = BG_GetWeaponDef(weaponIndex);
    if (!wd) return {};
    auto** gunModels = *reinterpret_cast<XModel***>(reinterpret_cast<std::uint8_t*>(wd) + 0x04u);
    if (!gunModels || !gunModels[0]) return {};
    XModel* vm = gunModels[0];
    if (!vm->materialHandles || vm->numsurfs <= 0) return {};

    std::string fallback;
    const int numSurfs = static_cast<int>(static_cast<unsigned char>(vm->numsurfs));
    for (int i = 0; i < numSurfs && i < 64; ++i) {
        Material* mat = vm->materialHandles[i];
        if (!mat || !mat->textureTable) continue;
        const std::string matLow = ToLowerAscii(mat->info.name);
        if (matLow.find("hand") != std::string::npos ||
            matLow.find("sleeve") != std::string::npos ||
            matLow.find("glove") != std::string::npos ||
            matLow.find("reticle") != std::string::npos ||
            matLow.find("scope") != std::string::npos ||
            matLow.find("glass") != std::string::npos ||
            matLow.find("lens") != std::string::npos) {
            continue;
        }
        const int texCount = static_cast<int>(static_cast<unsigned char>(mat->textureCount));
        for (int t = 0; t < texCount && t < 32; ++t) {
            const auto& td = mat->textureTable[t];
            if (td.semantic != TS_COLOR_MAP || !td.u.image || !td.u.image->name || !td.u.image->name[0]) {
                continue;
            }
            const std::string imgName = td.u.image->name;
            const std::string imgLow = ToLowerAscii(imgName.c_str());
            if (imgLow.find("hand") != std::string::npos ||
                imgLow.find("sleeve") != std::string::npos ||
                imgLow.find("glove") != std::string::npos) {
                continue;
            }
            if (imgLow.find("camo") != std::string::npos || imgLow.find("_c") != std::string::npos) {
                return imgName;
            }
            if (fallback.empty()) {
                fallback = imgName;
            }
        }
    }
    return fallback;
}

bool ReadImageFileBytes(const std::filesystem::path& absPath, std::vector<std::uint8_t>& outBytes) {
    outBytes.clear();
    std::ifstream ifs(absPath, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    const auto sz = ifs.tellg();
    if (sz <= 0 || static_cast<std::uint64_t>(sz) > se::sfs::kMaxFileBytes) return false;
    outBytes.resize(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(outBytes.data()), sz));
}

void SyncLocalWeaponCamo(int clientNum, unsigned int weaponIndex) {
    const std::string relPath = se::gameplay::GetPlayerWeaponCamo(clientNum, weaponIndex);
    if (relPath.empty()) {
        ClearActiveCamoSwap();
        return;
    }

    SE_EnsureSandboxRootConfigured();
    std::filesystem::path absPath;
    if (!se::sfs::ResolveReadableModAsset(se::sfs::GlobalFs().GetRoot(), relPath,
                                          {".png", ".jpg", ".jpeg", ".dds", ".bmp", ".tga"}, absPath)) {
        return;
    }
    const std::string absStr = absPath.string();
    const std::string imgName = FindWeaponPrimaryDiffuseImageName(weaponIndex);
    if (imgName.empty()) return;

    std::lock_guard<std::mutex> lock(g_vmRenderMutex);
    if (g_activeCamoImageName == imgName && g_activeCamoAbsPath == absStr) {
        return;
    }
    std::vector<std::uint8_t> bytes;
    if (!ReadImageFileBytes(absPath, bytes)) return;
    if (!g_activeCamoImageName.empty() && g_activeCamoImageName != imgName) {
        se::overlay::RequestImageUnload(g_activeCamoImageName);
    }
    se::overlay::RequestImageSwap(imgName, std::move(bytes), relPath);
    g_activeCamoImageName = imgName;
    g_activeCamoAbsPath = absStr;
}

// =========================================================================
// Hook 1: PmoveSingle (0x007640F0) - Client-Predicted Movement & Mantle
// =========================================================================

bool TryInitiateDynamicMantle(void* pm, playerState_s* ps,
                              const se::gameplay::MovePhysicsProfile& prof,
                              se::gameplay::PlayerMoveRuntime& rt,
                              int serverTimeMs) {
    auto* pmBytes = reinterpret_cast<std::uint8_t*>(pm);
    auto* psBytes = reinterpret_cast<std::uint8_t*>(ps);
    const int tracemask = *reinterpret_cast<const int*>(pmBytes + 0x6Cu);
    const float* origin = reinterpret_cast<const float*>(psBytes + 0x24u);
    const float* viewangles = reinterpret_cast<const float*>(psBytes + 0x180u);

    constexpr float kDegToRad = 0.017453292519943295f;
    const float yawRad = viewangles[1] * kDegToRad;
    const float fwdX = std::cos(yawRad);
    const float fwdY = std::sin(yawRad);

    // 1. Forward wall trace at chest height
    const float mins[3] = {-12.0f, -12.0f, 0.0f};
    const float maxs[3] = {12.0f, 12.0f, 36.0f};
    const float startFwd[3] = {origin[0], origin[1], origin[2] + prof.mantleMinHeight};
    const float endFwd[3] = {origin[0] + fwdX * prof.mantleRange,
                             origin[1] + fwdY * prof.mantleRange,
                             origin[2] + prof.mantleMinHeight};
    std::uint8_t wallTrace[64]{};
    kPM_playerTrace(pm, wallTrace, startFwd, mins, maxs, endFwd,
                    static_cast<unsigned char>(ps->clientNum), tracemask);
    const float wallFrac = *reinterpret_cast<const float*>(wallTrace + 0x10u);
    const bool wallStartSolid = (wallTrace[0x2Bu] != 0u);
    if (wallStartSolid || wallFrac >= 0.99f) {
        return false;
    }

    // Check normal is roughly vertical wall (|normal.z| < 0.5)
    const float wallNormalZ = *reinterpret_cast<const float*>(wallTrace + 0x08u);
    if (std::fabs(wallNormalZ) > 0.5f) {
        return false;
    }

    // 2. Downward trace from above the ledge ahead of the wall hit point
    const float stepForward = wallFrac * prof.mantleRange + 22.0f;
    const float ledgeTopStart[3] = {
        origin[0] + fwdX * stepForward,
        origin[1] + fwdY * stepForward,
        origin[2] + prof.mantleMaxHeight + 8.0f
    };
    const float ledgeTopEnd[3] = {
        ledgeTopStart[0],
        ledgeTopStart[1],
        origin[2] + prof.mantleMinHeight
    };
    std::uint8_t topTrace[64]{};
    const float standMins[3] = {-15.0f, -15.0f, 0.0f};
    const float standMaxs[3] = {15.0f, 15.0f, 70.0f};
    kPM_playerTrace(pm, topTrace, ledgeTopStart, standMins, standMaxs, ledgeTopEnd,
                    static_cast<unsigned char>(ps->clientNum), tracemask);
    const float topFrac = *reinterpret_cast<const float*>(topTrace + 0x10u);
    const bool topStartSolid = (topTrace[0x2Bu] != 0u) || (topTrace[0x2Au] != 0u);
    const float topNormalZ = *reinterpret_cast<const float*>(topTrace + 0x08u);
    if (topStartSolid || topFrac >= 0.99f || topNormalZ < 0.7f) {
        return false;
    }

    const float ledgeZ = ledgeTopStart[2] + (ledgeTopEnd[2] - ledgeTopStart[2]) * topFrac;
    const float climbHeight = ledgeZ - origin[2];
    if (climbHeight < prof.mantleMinHeight || climbHeight > prof.mantleMaxHeight) {
        return false;
    }

    rt.mantling = true;
    rt.mantleStart = {origin[0], origin[1], origin[2]};
    rt.mantleEnd = {ledgeTopStart[0], ledgeTopStart[1], ledgeZ + 1.0f};
    rt.mantleApex = {origin[0] + fwdX * (stepForward * 0.35f),
                     origin[1] + fwdY * (stepForward * 0.35f),
                     ledgeZ + 8.0f};
    rt.mantleStartTimeMs = serverTimeMs;
    const float dist = std::sqrt(
        (rt.mantleEnd[0] - rt.mantleStart[0]) * (rt.mantleEnd[0] - rt.mantleStart[0]) +
        (rt.mantleEnd[1] - rt.mantleStart[1]) * (rt.mantleEnd[1] - rt.mantleStart[1]) +
        (rt.mantleEnd[2] - rt.mantleStart[2]) * (rt.mantleEnd[2] - rt.mantleStart[2]));
    const float speed = (prof.mantleSpeed > 30.0f) ? prof.mantleSpeed : 220.0f;
    rt.mantleDurationMs = SafeFloatToInt((dist / speed) * 1000.0f, 300, 120, 1200);
    return true;
}

int __cdecl hk_PmoveSingle(void* pm) {
    const bool hasPluginPmovePre = se::plugins::HasCallbacks(se::plugins::CallbackKind::PmovePre);
    const bool hasPluginPmovePost = se::plugins::HasCallbacks(se::plugins::CallbackKind::PmovePost);

    // Zero-overhead fast path when no movement/perk/weapon/plugin overrides exist
    if (!pm || (!se::gameplay::HasActiveMoveMods() &&
                !se::gameplay::HasAnyActiveCustomPerks() &&
                !se::gameplay::HasAnyPlayerWeaponMods() &&
                !hasPluginPmovePre && !hasPluginPmovePost)) {
        const int r = PmoveSingle_o(pm);
        if (pm) SE_PmoveV2OnPmoveSingle(pm);
        return r;
    }

    auto* pmBytes = reinterpret_cast<std::uint8_t*>(pm);
    playerState_s* ps = *reinterpret_cast<playerState_s**>(pmBytes + 0x00u);
    if (!ps || ps->pm_type != 0) {
        return PmoveSingle_o(pm);
    }

    const int clientNum = static_cast<unsigned char>(ps->clientNum);
    const bool isClient = (pmBytes[0x24Cu] == 0u);

    if (hasPluginPmovePre) {
        SE_PluginDispatchPmovePre(pm, ps, clientNum, isClient ? 1 : 0);
    }

    const auto prof = se::gameplay::GetEffectiveMoveProfile(clientNum);
    const auto perkMods = se::gameplay::GetCombinedCustomPerkModifiers(clientNum);
    const auto weapMod = se::gameplay::GetPlayerWeaponMod(clientNum, ps->weapon);

    const float combinedSpeedScale = (prof.enabled ? prof.moveSpeedScale : 1.0f) *
                                     perkMods.moveSpeedScale *
                                     (weapMod.active ? weapMod.moveSpeedScale : 1.0f);

    if (!prof.enabled && std::fabs(combinedSpeedScale - 1.0f) < 0.001f) {
        const int r = PmoveSingle_o(pm);
        SE_PmoveV2OnPmoveSingle(pm);
        if (hasPluginPmovePost) {
            SE_PluginDispatchPmovePost(pm, ps, clientNum, isClient ? 1 : 0);
        }
        return r;
    }

    auto* psBytes = reinterpret_cast<std::uint8_t*>(ps);
    const int cmdServerTime = *reinterpret_cast<const int*>(pmBytes + 0x04u);
    const int oldCommandTime = ps->commandTime;
    int msec = cmdServerTime - oldCommandTime;
    if (msec < 1) msec = 1;
    if (msec > 200) msec = 200;
    const float frametime = static_cast<float>(msec) * 0.001f;

    auto* cmdButtons0 = reinterpret_cast<std::uint32_t*>(pmBytes + 0x08u);
    auto* oldButtons0 = reinterpret_cast<std::uint32_t*>(pmBytes + 0x3Cu);
    const std::int8_t fwdMove = *reinterpret_cast<const std::int8_t*>(pmBytes + 0x1Fu);
    const std::int8_t rightMove = *reinterpret_cast<const std::int8_t*>(pmBytes + 0x20u);

    // Retail BO1 usercmd_s.buttons[0] uses big-endian bit positions (0x80000000 >> bit),
    // verified in CL_CmdButtons (0x00881240) and ButtonMaskBuilder (0x0062BDF0):
    // bit 10 = Jump (0x00200000), bit 9 = Crouch (0x00400000).
    constexpr std::uint32_t kCmdBtnJump = 0x00200000u;
    constexpr std::uint32_t kCmdBtnCrouch = 0x00400000u;

    const bool jumpHeld = ((*cmdButtons0 & kCmdBtnJump) != 0u);
    const bool crouchHeld = ((ps->pm_flags & 0x2) != 0) || ((*cmdButtons0 & kCmdBtnCrouch) != 0u);
    const bool onGroundPre = (ps->groundEntityNum != 1023);

    if (!isClient) {
        se::gameplay::RecordPmoveActiveTick();
    }

    auto rt = se::gameplay::GetPlayerMoveRuntime(clientNum, isClient);
    float* origin = reinterpret_cast<float*>(psBytes + 0x24u);
    float* vel = reinterpret_cast<float*>(psBytes + 0x30u);

    // Dynamic raycast ledge-mantling active trajectory
    if (prof.enabled && prof.dynamicMantle && rt.mantling) {
        bool finished = false;
        const auto startPos = rt.mantleStart;
        const auto endPos = rt.mantleEnd;
        se::gameplay::StepDynamicMantleLerp(rt, cmdServerTime, origin, vel, finished);
        ps->commandTime = cmdServerTime;
        se::gameplay::SetPlayerMoveRuntime(clientNum, isClient, rt);
        if (finished && !isClient && clientNum >= 0 && clientNum < MAX_GENTITIES) {
            se::gameplay::RecordMantleEnd();
            SE_NotifyMantleEvent(&g_entities[clientNum], false, startPos.data(), endPos.data());
        }
        return 0;
    }

    // Try initiating dynamic mantle when airborne or jumping near a climbable ledge
    if (prof.enabled && prof.dynamicMantle && jumpHeld && fwdMove > 16 &&
        (ps->pm_flags & 0xC) == 0 && !onGroundPre) {
        if (TryInitiateDynamicMantle(pm, ps, prof, rt, cmdServerTime)) {
            const auto startPos = rt.mantleStart;
            const auto endPos = rt.mantleEnd;
            se::gameplay::SetPlayerMoveRuntime(clientNum, isClient, rt);
            if (!isClient && clientNum >= 0 && clientNum < MAX_GENTITIES) {
                se::gameplay::RecordMantleStart();
                SE_NotifyMantleEvent(&g_entities[clientNum], true, startPos.data(), endPos.data());
            }
            ps->commandTime = cmdServerTime;
            return 0;
        }
    }

    // Auto-bhop: allow holding jump across landing without release
    if (prof.enabled && prof.autoBhop && onGroundPre && jumpHeld) {
        *oldButtons0 &= ~kCmdBtnJump;
        ps->pm_flags &= ~0x4000;
    }

    // Jump slowdown disable: clear jump timer flag before WalkMove
    if (prof.enabled && prof.jumpSlowdownDisable) {
        ps->pm_flags &= ~0x4000;
    }

    // Double-jump while airborne
    if (prof.enabled && prof.doubleJumpMax > 0) {
        if (se::gameplay::TryTriggerDoubleJump(rt, prof, onGroundPre, jumpHeld, vel) && !isClient) {
            se::gameplay::RecordDoubleJumpTrigger();
        }
    }

    // Crouch-slide boost on ground
    if (prof.enabled && prof.crouchSlideEnabled) {
        const bool wasSliding = rt.sliding;
        const float yawRad = (*reinterpret_cast<const float*>(psBytes + 0x184u)) * 0.017453292519943295f;
        const float fwdXY[2] = {std::cos(yawRad), std::sin(yawRad)};
        se::gameplay::UpdateCrouchSlide(rt, prof, cmdServerTime, onGroundPre, crouchHeld, fwdXY, vel);
        if (!wasSliding && rt.sliding && !isClient) {
            se::gameplay::RecordCrouchSlideTrigger();
        }
    }

    const float prevVel[3] = {vel[0], vel[1], vel[2]};
    const int ret = PmoveSingle_o(pm);

    const bool onGroundPost = (ps->groundEntityNum != 1023);
    if (onGroundPost) {
        rt.airJumpsUsed = 0;
    }

    // Post-step Quake/Source air acceleration & surf
    if (prof.enabled && !onGroundPost && (prof.airAccel > 0.0f || prof.surfEnabled)) {
        const float yawRad = (*reinterpret_cast<const float*>(psBytes + 0x184u)) * 0.017453292519943295f;
        const float fwdX = std::cos(yawRad), fwdY = std::sin(yawRad);
        const float rightX = fwdY, rightY = -fwdX;
        float wishDir[3] = {
            fwdX * static_cast<float>(fwdMove) + rightX * static_cast<float>(rightMove),
            fwdY * static_cast<float>(fwdMove) + rightY * static_cast<float>(rightMove),
            0.0f
        };
        const float wishLen = std::sqrt(wishDir[0] * wishDir[0] + wishDir[1] * wishDir[1]);
        if (wishLen > 1.0f) {
            wishDir[0] /= wishLen;
            wishDir[1] /= wishLen;
            const float effectiveAirAccel = (prof.airAccel > 0.0f) ? prof.airAccel : (prof.surfEnabled ? 100.0f : 0.0f);
            se::gameplay::ApplySourceAirAccelerate(vel, wishDir, 250.0f, prof.airSpeedCap, effectiveAirAccel, frametime);
            if (!isClient) {
                se::gameplay::RecordAirAccelTick();
            }
        }
    }

    // Post-step custom gravity scale or 3D gravity vector
    if (prof.enabled && !onGroundPost && (prof.hasGravityVec || std::fabs(prof.gravityScale - 1.0f) > 0.001f)) {
        const dvar_s* gravDvar = *reinterpret_cast<dvar_s* const*>(kBgGravityDvarPtrAddr);
        const float stockGrav = (gravDvar && gravDvar->current.value > 0.0f) ? gravDvar->current.value : 800.0f;
        if (prof.hasGravityVec) {
            vel[0] += prof.gravityVec[0] * frametime;
            vel[1] += prof.gravityVec[1] * frametime;
            vel[2] += (prof.gravityVec[2] + stockGrav) * frametime;
        } else {
            vel[2] += stockGrav * (1.0f - prof.gravityScale) * frametime;
        }
    }

    // Post-step reduced friction during crouch-slide or custom groundFrictionScale
    if (prof.enabled && onGroundPost) {
        const float fricScale = rt.sliding ? prof.slideFrictionScale : prof.groundFrictionScale;
        if (fricScale < 0.999f) {
            const float prevSpd = std::sqrt(prevVel[0] * prevVel[0] + prevVel[1] * prevVel[1]);
            const float curSpd = std::sqrt(vel[0] * vel[0] + vel[1] * vel[1]);
            if (prevSpd > 10.0f && curSpd < prevSpd) {
                const float lost = prevSpd - curSpd;
                const float targetSpd = prevSpd - lost * fricScale;
                const float ratio = (curSpd > 0.1f) ? (targetSpd / curSpd) : 1.0f;
                vel[0] *= ratio;
                vel[1] *= ratio;
            }
        }
    }

    // Combined horizontal move speed scale (global/player physics + custom perks + per-player weapon)
    if (onGroundPost && std::fabs(combinedSpeedScale - 1.0f) > 0.001f && (fwdMove != 0 || rightMove != 0)) {
        const float curSpd = std::sqrt(vel[0] * vel[0] + vel[1] * vel[1]);
        const float maxAllowed = 190.0f * combinedSpeedScale * 2.0f;
        if (curSpd > 1.0f && curSpd < maxAllowed) {
            const float blend = 1.0f + (combinedSpeedScale - 1.0f) * (std::min)(1.0f, frametime * 12.0f);
            vel[0] *= blend;
            vel[1] *= blend;
        }
    }

    se::gameplay::SetPlayerMoveRuntime(clientNum, isClient, rt);
    SE_PmoveV2OnPmoveSingle(pm);
    if (hasPluginPmovePost) {
        SE_PluginDispatchPmovePost(pm, ps, clientNum, isClient ? 1 : 0);
    }
    return ret;
}

// =========================================================================
// Hook 2: BG_WeaponFireRecoil (0x005676C0)
// =========================================================================

float* __cdecl hk_BG_WeaponFireRecoil(playerState_s* ps, float* vVelocity, float* kickAVel) {
    if (!ps || !vVelocity || !kickAVel ||
        (!se::gameplay::HasAnySprayPatterns() &&
         !se::gameplay::HasAnyBallisticsMods() &&
         !se::gameplay::HasAnyPlayerWeaponMods())) {
        return BG_WeaponFireRecoil_o(ps, vVelocity, kickAVel);
    }

    const int clientNum = static_cast<unsigned char>(ps->clientNum);
    const unsigned int weapIdx = ps->weapon;
    const auto ball = se::gameplay::GetWeaponBallistics(weapIdx);
    const auto pmod = se::gameplay::GetPlayerWeaponMod(clientNum, weapIdx);
    const float recoilScale = (ball.active ? ball.recoilScale : 1.0f) *
                              (pmod.active ? pmod.recoilScale : 1.0f);

    const auto* cg = *reinterpret_cast<const std::uint8_t* const*>(kCgArrayPtrAddr);
    const auto psAddr = reinterpret_cast<std::uintptr_t>(ps);
    const bool isClient = (cg != nullptr &&
                           psAddr >= reinterpret_cast<std::uintptr_t>(cg) &&
                           psAddr < reinterpret_cast<std::uintptr_t>(cg) + 0x100000u);

    float sprayPitch = 0.0f;
    float sprayYaw = 0.0f;
    if (se::gameplay::SampleSprayOffset(clientNum, weapIdx, NowSteadyMs(), sprayPitch, sprayYaw, isClient)) {
        const float p = sprayPitch * recoilScale;
        const float y = sprayYaw * recoilScale;
        vVelocity[0] += p;
        vVelocity[1] += y;
        kickAVel[0] = -p;
        kickAVel[1] = y;
        kickAVel[2] = y * -0.5f;
        se::gameplay::RecordRecoilSprayShot(p, y);
        return vVelocity;
    }

    if (std::fabs(recoilScale - 1.0f) > 0.001f) {
        const float oldV0 = vVelocity[0];
        const float oldV1 = vVelocity[1];
        float* res = BG_WeaponFireRecoil_o(ps, vVelocity, kickAVel);
        const float dp = (vVelocity[0] - oldV0) * recoilScale;
        const float dy = (vVelocity[1] - oldV1) * recoilScale;
        vVelocity[0] = oldV0 + dp;
        vVelocity[1] = oldV1 + dy;
        kickAVel[0] *= recoilScale;
        kickAVel[1] *= recoilScale;
        kickAVel[2] *= recoilScale;
        se::gameplay::RecordRecoilScaledShot(dp, dy);
        return res;
    }

    return BG_WeaponFireRecoil_o(ps, vVelocity, kickAVel);
}

// =========================================================================
// Hook 3: BG_GetSpreadForWeapon (0x00406CB0)
// =========================================================================

float* __cdecl hk_BG_GetSpreadForWeapon(playerState_s* ps, WeaponDef* weapDef,
                                        float* minSpread, float* maxSpread) {
    float* res = BG_GetSpreadForWeapon_o(ps, weapDef, minSpread, maxSpread);
    if (!ps || !minSpread || !maxSpread) return res;
    if (!se::gameplay::HasAnyBallisticsMods() &&
        !se::gameplay::HasAnyPlayerWeaponMods() &&
        !se::gameplay::HasAnyActiveCustomPerks()) {
        return res;
    }

    const int clientNum = static_cast<unsigned char>(ps->clientNum);
    const unsigned int weapIdx = ps->weapon;
    const auto ball = se::gameplay::GetWeaponBallistics(weapIdx);
    const auto pmod = se::gameplay::GetPlayerWeaponMod(clientNum, weapIdx);
    const auto perkMods = se::gameplay::GetCombinedCustomPerkModifiers(clientNum);

    const float adsFrac = *reinterpret_cast<const float*>(reinterpret_cast<const std::uint8_t*>(ps) + 0x168u);
    float scale = perkMods.spreadScale;
    if (pmod.active) scale *= pmod.spreadScale;
    if (ball.active) {
        scale *= ball.spreadScale;
        const float stanceSpread = ball.hipSpreadScale + (ball.adsSpreadScale - ball.hipSpreadScale) * adsFrac;
        scale *= stanceSpread;
    }
    if (std::fabs(scale - 1.0f) > 0.001f) {
        *minSpread *= scale;
        *maxSpread *= scale;
        se::gameplay::RecordSpreadScaledCall(*minSpread, *maxSpread);
    }
    return res;
}

// =========================================================================
// Hook 4: PM_GetSprintLeft (0x0067FDC0)
// =========================================================================

int __cdecl hk_PM_GetSprintLeft(playerState_s* ps) {
    const int base = PM_GetSprintLeft_o(ps);
    if (!ps || !se::gameplay::HasAnyActiveCustomPerks()) return base;
    const int clientNum = static_cast<unsigned char>(ps->clientNum);
    const auto mods = se::gameplay::GetCombinedCustomPerkModifiers(clientNum);
    if (std::fabs(mods.sprintScale - 1.0f) < 0.001f) return base;
    return SafeFloatToInt(static_cast<float>(base) * mods.sprintScale, base, 0, 0x3FFF);
}

// =========================================================================
// Hook 5: CG_CalcViewValues (0x00793FB0) - Frame-Rate Native Camera Rig
// =========================================================================

void __cdecl hk_CG_CalcViewValues(int localClientNum) {
    CG_CalcViewValues_o(localClientNum);
    const bool camActive = se::gameplay::IsCameraRigActive();
    const bool plugCam = se::plugins::HasCallbacks(se::plugins::CallbackKind::CalcView);
    const bool freecamActive = se::profiler::IsFreecamEnabled();
    if (!camActive && !plugCam && !freecamActive) return;

    auto* cg = *reinterpret_cast<std::uint8_t**>(kCgArrayPtrAddr);
    if (!cg) return;

    auto* viewAngles = reinterpret_cast<float*>(cg + kCgRefdefViewAnglesOff);
    auto* viewOrg    = reinterpret_cast<float*>(cg + kCgRefdefViewOrgOff);
    auto* viewAxis   = reinterpret_cast<float(*)[3]>(cg + kCgRefdefViewAxisOff);

    if (freecamActive) {
        static std::uint64_t s_lastFcMs = 0u;
        const std::uint64_t nowMs = NowSteadyMs();
        const float dtSec = (s_lastFcMs > 0u && nowMs > s_lastFcMs)
            ? static_cast<float>(nowMs - s_lastFcMs) * 0.001f
            : 0.016f;
        s_lastFcMs = nowMs;
        float fcFov = 0.0f;
        if (SE_FreecamApplyToCalcView(viewOrg, viewAngles, fcFov, dtSec)) {
            kAnglesToAxis(viewAngles, viewAxis);
            if (fcFov > 0.0f) {
                kCG_CalcFov(localClientNum, fcFov);
            }
        }
    }

    if (camActive) {
        const auto cam = se::gameplay::SampleCamera(NowSteadyMs());
        if (cam.active) {
            if (cam.anglesOffset[0] != 0.0f || cam.anglesOffset[1] != 0.0f || cam.anglesOffset[2] != 0.0f) {
                viewAngles[0] += cam.anglesOffset[0];
                viewAngles[1] += cam.anglesOffset[1];
                viewAngles[2] += cam.anglesOffset[2];
                kAnglesToAxis(viewAngles, viewAxis);
            }

            if (cam.offset[0] != 0.0f || cam.offset[1] != 0.0f || cam.offset[2] != 0.0f) {
                if (cam.offsetLocal) {
                    viewOrg[0] += viewAxis[0][0] * cam.offset[0] + viewAxis[1][0] * cam.offset[1] + viewAxis[2][0] * cam.offset[2];
                    viewOrg[1] += viewAxis[0][1] * cam.offset[0] + viewAxis[1][1] * cam.offset[1] + viewAxis[2][1] * cam.offset[2];
                    viewOrg[2] += viewAxis[0][2] * cam.offset[0] + viewAxis[1][2] * cam.offset[1] + viewAxis[2][2] * cam.offset[2];
                } else {
                    viewOrg[0] += cam.offset[0];
                    viewOrg[1] += cam.offset[1];
                    viewOrg[2] += cam.offset[2];
                }
            }

            if (cam.fov > 0.0f) {
                kCG_CalcFov(localClientNum, cam.fov);
            }
            se::gameplay::RecordCalcViewOverrideFrame();
        }
    }

    if (plugCam) {
        const float origAng[3] = {viewAngles[0], viewAngles[1], viewAngles[2]};
        float fovOverride = 0.0f;
        SE_PluginDispatchCalcView(localClientNum, viewOrg, viewAngles, &fovOverride);
        if (viewAngles[0] != origAng[0] || viewAngles[1] != origAng[1] || viewAngles[2] != origAng[2]) {
            kAnglesToAxis(viewAngles, viewAxis);
        }
        if (fovOverride > 0.0f) {
            kCG_CalcFov(localClientNum, fovOverride);
        }
    }
}

// =========================================================================
// Hook 6: CG_AddPlayerWeapon (0x0050B6F0) - Viewmodel Rig, Parts, Attachments, Camo
// =========================================================================

int __cdecl hk_CG_AddPlayerWeapon(int localClientNum, float* gunOrientation,
                                  playerState_s* ps, void* cent, int drawGun) {
    const bool vmActive = se::gameplay::IsViewmodelRigActive();
    const bool camoActive = se::gameplay::HasAnyWeaponCamos();
    const bool plugVm = se::plugins::HasCallbacks(se::plugins::CallbackKind::CalcViewmodel);
    if (!vmActive && !camoActive && !plugVm) {
        return CG_AddPlayerWeapon_o(localClientNum, gunOrientation, ps, cent, drawGun);
    }

    const bool isFirstPerson = (ps != nullptr && gunOrientation != nullptr);
    if (isFirstPerson && plugVm) {
        SE_PluginDispatchCalcViewmodel(localClientNum, gunOrientation, ps);
    }
    auto* cg = *reinterpret_cast<std::uint8_t**>(kCgArrayPtrAddr);

    if (isFirstPerson && camoActive) {
        SyncLocalWeaponCamo(static_cast<unsigned char>(ps->clientNum), ps->weapon);
    }

    se::gameplay::ViewmodelSample vm{};
    if (isFirstPerson && vmActive) {
        vm = se::gameplay::SampleViewmodel(NowSteadyMs());
    }

    if (isFirstPerson && vm.active && cg != nullptr) {
        const auto* viewOrg  = reinterpret_cast<const float*>(cg + kCgRefdefViewOrgOff);
        const auto* viewAxis = reinterpret_cast<const float(*)[3]>(cg + kCgRefdefViewAxisOff);

        // Scale weapon bob delta from refdef.vieworg
        if (std::fabs(vm.bobScale - 1.0f) > 0.001f) {
            gunOrientation[4] = viewOrg[0] + (gunOrientation[4] - viewOrg[0]) * vm.bobScale;
            gunOrientation[5] = viewOrg[1] + (gunOrientation[5] - viewOrg[1]) * vm.bobScale;
            gunOrientation[6] = viewOrg[2] + (gunOrientation[6] - viewOrg[2]) * vm.bobScale;
        }

        // Apply viewmodel offset (+ subtle depth pull when viewmodel FOV differs from 65)
        float fwdOffset = vm.offset[0];
        if (vm.fov > 0.0f) {
            fwdOffset += (vm.fov - 65.0f) * 0.08f;
        }
        if (fwdOffset != 0.0f || vm.offset[1] != 0.0f || vm.offset[2] != 0.0f) {
            gunOrientation[4] += viewAxis[0][0] * fwdOffset + viewAxis[1][0] * vm.offset[1] + viewAxis[2][0] * vm.offset[2];
            gunOrientation[5] += viewAxis[0][1] * fwdOffset + viewAxis[1][1] * vm.offset[1] + viewAxis[2][1] * vm.offset[2];
            gunOrientation[6] += viewAxis[0][2] * fwdOffset + viewAxis[1][2] * vm.offset[1] + viewAxis[2][2] * vm.offset[2];
        }

        // Apply viewmodel angle offset onto quaternion gunOrientation[0..3]
        if (vm.angles[0] != 0.0f || vm.angles[1] != 0.0f || vm.angles[2] != 0.0f) {
            float dq[4]{};
            float outQ[4]{};
            EulerDegToQuat(vm.angles[0], vm.angles[1], vm.angles[2], dq);
            QuatMultiply(gunOrientation, dq, outQ);
            gunOrientation[0] = outQ[0];
            gunOrientation[1] = outQ[1];
            gunOrientation[2] = outQ[2];
            gunOrientation[3] = outQ[3];
        }

        // Apply hide/show parts on ViewModelInfo->obj DObj
        auto* vmInfo = *reinterpret_cast<std::uint8_t**>(kViewModelInfoPtrAddr);
        DObj* vmDobj = vmInfo ? *reinterpret_cast<DObj**>(vmInfo) : nullptr;
        if (vmDobj) {
            unsigned int partBits[5]{};
            std::memcpy(partBits, vmInfo + 0x10u, sizeof(partBits));
            for (const auto& tag : vm.hiddenParts) {
                const unsigned int sl = se::vm::SL_GetString(tag.c_str(), 0u, SCRIPTINSTANCE_SERVER);
                if (sl != 0u) {
                    unsigned char boneIdx = 0xFEu;
                    if (kDObjGetBoneIndex(vmDobj, static_cast<unsigned short>(sl), &boneIdx, -1) != 0 &&
                        boneIdx < 160u) {
                        partBits[boneIdx >> 5] |= (0x80000000u >> (boneIdx & 31u));
                    }
                    se::vm::SL_RemoveRefToString(SCRIPTINSTANCE_SERVER, sl);
                }
            }
            kDObjSetHidePartBits(vmDobj, partBits);
        }
    }

    const int res = CG_AddPlayerWeapon_o(localClientNum, gunOrientation, ps, cent, drawGun);

    // Submit dynamic viewmodel attachments (Gunsmith optics, suppressors, charms)
    if (isFirstPerson && drawGun != 0 && vm.active && !vm.attachments.empty() && cg != nullptr && cent != nullptr) {
        auto* vmInfo = *reinterpret_cast<std::uint8_t**>(kViewModelInfoPtrAddr);
        DObj* vmDobj = vmInfo ? *reinterpret_cast<DObj**>(vmInfo) : nullptr;
        if (vmDobj) {
            void* vmPose = cg + kCgViewModelPoseOff;
            float lightingOrigin[3] = {
                *reinterpret_cast<const float*>(reinterpret_cast<const std::uint8_t*>(ps) + 0x24u),
                *reinterpret_cast<const float*>(reinterpret_cast<const std::uint8_t*>(ps) + 0x28u),
                *reinterpret_cast<const float*>(reinterpret_cast<const std::uint8_t*>(ps) + 0x2Cu) +
                    *reinterpret_cast<const float*>(reinterpret_cast<const std::uint8_t*>(ps) + 0x190u)
            };
            const float centRadius = *reinterpret_cast<const float*>(reinterpret_cast<const std::uint8_t*>(cent) + 28u);

            const std::uint32_t rawMaxSceneEnts = *reinterpret_cast<const std::uint32_t*>(0x0396A484u);
            const std::uint32_t maxSceneEnts = (rawMaxSceneEnts > 4096u) ? 4096u : rawMaxSceneEnts;
            const auto* dobjIdxMap = *reinterpret_cast<const std::uint16_t* const*>(0x03B1F7B8u);
            const auto* modelIdxMap = *reinterpret_cast<const std::uint16_t* const*>(0x03B1F7B4u);
            std::uint32_t nextScanSlot = (maxSceneEnts > 1024u) ? (maxSceneEnts - 1u) : 0u;

            std::lock_guard<std::mutex> lock(g_vmRenderMutex);
            for (const auto& att : vm.attachments) {
                if (!dobjIdxMap || !modelIdxMap || nextScanSlot < 1024u) break;
                int freeEntNum = -1;
                while (nextScanSlot >= 1024u) {
                    const std::uint32_t cand = nextScanSlot--;
                    if (dobjIdxMap[cand] == 0xFFFFu && modelIdxMap[cand] == 0xFFFFu) {
                        freeEntNum = static_cast<int>(cand);
                        break;
                    }
                    if (cand == 1024u) break;
                }
                if (freeEntNum < 0) break;

                XModel* xm = static_cast<XModel*>(kDB_FindXAssetHeader(ASSET_TYPE_XMODEL, att.modelName.c_str(), false, 0).data);
                if (!xm || xm->bad) continue;

                auto& cached = g_attachDobjs[att.modelName];
                if (!cached.created || cached.model != xm) {
                    if (cached.created) {
                        kDObjFree(cached.dobjBuf);
                        cached.created = false;
                    }
                    DObjModel_s dm{xm, 0u, false, 0u};
                    std::memset(cached.dobjBuf, 0, sizeof(cached.dobjBuf));
                    kDObjCreate(&dm, 1u, nullptr, cached.dobjBuf, static_cast<short>(freeEntNum), 0, 0, static_cast<char>(localClientNum));
                    cached.model = xm;
                    cached.created = true;
                }

                float tagAxis[3][3]{};
                float tagPos[3]{};
                bool gotTag = false;
                if (!att.tagName.empty()) {
                    const unsigned int sl = se::vm::SL_GetString(att.tagName.c_str(), 0u, SCRIPTINSTANCE_SERVER);
                    if (sl != 0u) {
                        gotTag = (kCG_DObjGetWorldTagMat(vmPose, vmDobj, static_cast<unsigned short>(sl), tagAxis, tagPos) != 0);
                        se::vm::SL_RemoveRefToString(SCRIPTINSTANCE_SERVER, sl);
                    }
                }
                if (!gotTag) {
                    const auto* vmAxis = reinterpret_cast<const float(*)[3]>(cg + 0xA9D14u); // v5 + 173893*4
                    std::memcpy(tagAxis, vmAxis, sizeof(tagAxis));
                    tagPos[0] = gunOrientation[4];
                    tagPos[1] = gunOrientation[5];
                    tagPos[2] = gunOrientation[6];
                }

                float finalPos[3] = {
                    tagPos[0] + tagAxis[0][0] * att.offset[0] + tagAxis[1][0] * att.offset[1] + tagAxis[2][0] * att.offset[2],
                    tagPos[1] + tagAxis[0][1] * att.offset[0] + tagAxis[1][1] * att.offset[1] + tagAxis[2][1] * att.offset[2],
                    tagPos[2] + tagAxis[0][2] * att.offset[0] + tagAxis[1][2] * att.offset[1] + tagAxis[2][2] * att.offset[2]
                };

                float finalAxis[3][3]{};
                if (att.angles[0] != 0.0f || att.angles[1] != 0.0f || att.angles[2] != 0.0f) {
                    float localAxis[3][3]{};
                    kAnglesToAxis(att.angles.data(), localAxis);
                    MatrixMultiply3x3(localAxis, tagAxis, finalAxis);
                } else {
                    std::memcpy(finalAxis, tagAxis, sizeof(finalAxis));
                }

                float finalAngles[3]{};
                kAxisToAngles(finalAxis, finalAngles);

                std::memcpy(cached.poseBuf, vmPose, sizeof(cached.poseBuf));
                std::memcpy(cached.poseBuf + kPoseOriginOff, finalPos, sizeof(finalPos));
                std::memcpy(cached.poseBuf + kPoseAnglesOff, finalAngles, sizeof(finalAngles));

                kR_AddDObjToScene(reinterpret_cast<DObj*>(cached.dobjBuf), cached.poseBuf, freeEntNum,
                                  0x400003, lightingOrigin, 0.0f, 0.0f, 0.0f,
                                  centRadius, -1, -1, nullptr, 0, 0.0f, 1.0f);
            }
        }
    }

    return res;
}

// =========================================================================
// Hook 7: Actor_Think (0x0049E280) - Per-Actor Brain Freeze
// =========================================================================

std::uintptr_t __cdecl hk_Actor_Think(gentity_s* entity) {
    if (entity && se::gameplay::FrozenActorCount() > 0u) {
        const auto addr = reinterpret_cast<std::uintptr_t>(entity);
        const auto base = reinterpret_cast<std::uintptr_t>(&g_entities[0]);
        if (addr >= base && ((addr - base) % sizeof(gentity_s)) == 0u) {
            const auto entnum = static_cast<int>((addr - base) / sizeof(gentity_s));
            if (entnum >= 0 && entnum < MAX_GENTITIES && se::gameplay::IsActorFrozen(entnum)) {
                // Exact retail g_ai=false branch: re-arm nextthink +50ms and return g_ai dvar
                const std::uint32_t now = *reinterpret_cast<const std::uint32_t*>(kLevelTimeAddr);
                *reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::uint8_t*>(entity) + 0x180u) = now + 50u;
                return *reinterpret_cast<const std::uintptr_t*>(kGAiDvarPtrAddr);
            }
        }
    }
    return Actor_Think_o(entity);
}

// =========================================================================
// GSC / CSC Builtins: Movement Physics
// =========================================================================

void __cdecl GScr_SE_SetMovePhysics() {
    const char* prop = nullptr;
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2u ||
        !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, prop)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const std::string low = ToLowerAscii(prop);
    if (low == "gravityvec" || low == "gravity_vec") {
        float v[3]{};
        if (TryGetVectorParam(1, SCRIPTINSTANCE_SERVER, v)) {
            se::vm::AddBool(se::gameplay::SetGlobalMoveGravityVec(v[0], v[1], v[2]), SCRIPTINSTANCE_SERVER);
            return;
        }
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    float val = 0.0f;
    if (!TryGetFiniteFloatParam(1, SCRIPTINSTANCE_SERVER, val)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(se::gameplay::SetGlobalMoveProp(prop, val), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_GetMovePhysics() {
    const char* prop = nullptr;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, prop)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    bool valid = false;
    const float val = se::gameplay::GetGlobalMoveProp(prop, &valid);
    if (!valid) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddFloat(val, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_ResetMovePhysics() {
    se::gameplay::ResetMovePhysics();
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SE_SetPlayerMovePhysics(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const char* prop = nullptr;
    if (!ent || !ent->client || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2u ||
        !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, prop)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int cid = static_cast<unsigned char>(ent->client->ps.clientNum);
    const std::string low = ToLowerAscii(prop);
    if (low == "gravityvec" || low == "gravity_vec") {
        float v[3]{};
        if (TryGetVectorParam(1, SCRIPTINSTANCE_SERVER, v)) {
            se::vm::AddBool(se::gameplay::SetPlayerMoveGravityVec(cid, v[0], v[1], v[2]), SCRIPTINSTANCE_SERVER);
            return;
        }
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    float val = 0.0f;
    if (!TryGetFiniteFloatParam(1, SCRIPTINSTANCE_SERVER, val)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(se::gameplay::SetPlayerMoveProp(cid, prop, val), SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SE_ClearPlayerMovePhysics(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::gameplay::ClearPlayerMoveProps(static_cast<unsigned char>(ent->client->ps.clientNum));
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

template <se::events::EventType EvType>
void __cdecl GScr_SE_OnMantleEvent() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1u ||
        se::vm::GetType(0, SCRIPTINSTANCE_SERVER) != se::vm::kVarFunction) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    const unsigned int fn = se::vm::GetFunc(0, SCRIPTINSTANCE_SERVER);
    if (fn == 0u) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    const auto id = se::events::AddListener(EvType, static_cast<int>(SCRIPTINSTANCE_SERVER), fn);
    se::vm::AddInt(static_cast<int>(id), SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// GSC Builtins: Spray Patterns, Ballistics, Global Weapon Props, Per-Player Mods, Camo, Dual-Wield
// =========================================================================

void __cdecl GScr_SE_SetWeaponSprayPattern() {
    const unsigned int argc = se::vm::GetNumParam(SCRIPTINSTANCE_SERVER);
    const char* weapName = nullptr;
    if (argc < 2u || !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int weapIdx = BG_FindWeaponIndexForName(weapName);
    if (weapIdx <= 0) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    if (se::vm::GetType(1, SCRIPTINSTANCE_SERVER) != se::vm::kVarPointer) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const unsigned int arrId = se::vm::GetObject(1, SCRIPTINSTANCE_SERVER);
    if (!IsArrayOrStructObject(SCRIPTINSTANCE_SERVER, arrId)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    std::vector<se::vm::ChildVarEntry> children;
    if (!se::vm::ReadArrayOrStructChildren(SCRIPTINSTANCE_SERVER, arrId, children)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    std::sort(children.begin(), children.end(), [](const auto& a, const auto& b) {
        return a.intKey < b.intKey;
    });
    std::vector<std::pair<float, float>> offsets;
    for (const auto& ch : children) {
        if (ch.valueType == se::vm::kVarVector && ch.u.vectorValue != nullptr &&
            std::isfinite(ch.u.vectorValue[0]) && std::isfinite(ch.u.vectorValue[1])) {
            offsets.emplace_back(ch.u.vectorValue[0], ch.u.vectorValue[1]);
        }
    }
    const float recovery = (argc >= 3u) ? GetParamNumber(2, SCRIPTINSTANCE_SERVER, 8.0f) : 8.0f;
    const bool loopLast = (argc >= 4u) ? (GetParamNumber(3, SCRIPTINSTANCE_SERVER, 0.0f) != 0.0f) : false;
    se::vm::AddBool(se::gameplay::SetWeaponSprayPattern(static_cast<std::uint32_t>(weapIdx), offsets, recovery, loopLast),
                    SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_ClearWeaponSprayPattern() {
    const char* weapName = nullptr;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int weapIdx = BG_FindWeaponIndexForName(weapName);
    if (weapIdx > 0) {
        se::gameplay::ClearWeaponSprayPattern(static_cast<std::uint32_t>(weapIdx));
    }
    se::vm::AddBool(weapIdx > 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_SetWeaponBallistics() {
    const char* weapName = nullptr;
    const char* prop = nullptr;
    float val = 0.0f;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName) ||
        !TryGetStringParam(1, SCRIPTINSTANCE_SERVER, prop) ||
        !TryGetFiniteFloatParam(2, SCRIPTINSTANCE_SERVER, val)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int weapIdx = BG_FindWeaponIndexForName(weapName);
    if (weapIdx <= 0) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(se::gameplay::SetWeaponBallisticsProp(static_cast<std::uint32_t>(weapIdx), prop, val),
                    SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_ClearWeaponBallistics() {
    const char* weapName = nullptr;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int weapIdx = BG_FindWeaponIndexForName(weapName);
    if (weapIdx > 0) {
        se::gameplay::ClearWeaponBallistics(static_cast<std::uint32_t>(weapIdx));
    }
    se::vm::AddBool(weapIdx > 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_GetWeaponProp() {
    const char* weapName = nullptr;
    const char* propName = nullptr;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName) ||
        !TryGetStringParam(1, SCRIPTINSTANCE_SERVER, propName)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    const int weapIdx = BG_FindWeaponIndexForName(weapName);
    const WeapFieldSpec* spec = FindWeapField(propName);
    if (weapIdx <= 0 || !spec) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    WeaponVariantDef* wvd = BG_GetWeaponVariantDef(static_cast<unsigned int>(weapIdx));
    if (!wvd || !wvd->weapDef) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    auto* base = spec->inVariant ? reinterpret_cast<std::uint8_t*>(wvd) : reinterpret_cast<std::uint8_t*>(wvd->weapDef);
    void* ptr = base + spec->offset;
    switch (spec->kind) {
    case WeapFieldKind::Int32:   se::vm::AddInt(*reinterpret_cast<const int*>(ptr), SCRIPTINSTANCE_SERVER); break;
    case WeapFieldKind::Float32: se::vm::AddFloat(*reinterpret_cast<const float*>(ptr), SCRIPTINSTANCE_SERVER); break;
    case WeapFieldKind::Bool8:   se::vm::AddBool(*reinterpret_cast<const std::uint8_t*>(ptr) != 0u, SCRIPTINSTANCE_SERVER); break;
    }
}

void __cdecl GScr_SE_SetWeaponProp() {
    const char* weapName = nullptr;
    const char* propName = nullptr;
    float val = 0.0f;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName) ||
        !TryGetStringParam(1, SCRIPTINSTANCE_SERVER, propName) ||
        !TryGetFiniteFloatParam(2, SCRIPTINSTANCE_SERVER, val)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int weapIdx = BG_FindWeaponIndexForName(weapName);
    const WeapFieldSpec* spec = FindWeapField(propName);
    if (weapIdx <= 0 || !spec) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    WeaponVariantDef* wvd = BG_GetWeaponVariantDef(static_cast<unsigned int>(weapIdx));
    if (!wvd || !wvd->weapDef) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    auto* base = spec->inVariant ? reinterpret_cast<std::uint8_t*>(wvd) : reinterpret_cast<std::uint8_t*>(wvd->weapDef);
    void* ptr = base + spec->offset;
    RecordWeapBackupIfNeeded(static_cast<std::uint32_t>(weapIdx), ptr, spec->kind);
    switch (spec->kind) {
    case WeapFieldKind::Int32:
        *reinterpret_cast<int*>(ptr) = SafeFloatToInt(val, 0, -1000000, 1000000);
        break;
    case WeapFieldKind::Float32: {
        const float clamped = (std::max)(-1e6f, (std::min)(1e6f, val));
        *reinterpret_cast<float*>(ptr) = clamped;
        break;
    }
    case WeapFieldKind::Bool8:
        *reinterpret_cast<std::uint8_t*>(ptr) = (val != 0.0f) ? 1u : 0u;
        break;
    }
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_ResetWeaponDef() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) >= 1u && se::vm::IsDefined(0, SCRIPTINSTANCE_SERVER)) {
        const char* weapName = nullptr;
        if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName)) {
            se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
            return;
        }
        const int weapIdx = BG_FindWeaponIndexForName(weapName);
        if (weapIdx > 0) {
            RevertWeapBackupsForWeapon(static_cast<std::uint32_t>(weapIdx));
            se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
            return;
        }
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    RevertWeapBackupsForWeapon(0u);
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SE_SetPlayerWeaponMod(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const unsigned int argc = se::vm::GetNumParam(SCRIPTINSTANCE_SERVER);
    const char* weapName = nullptr;
    if (!ent || !ent->client || argc < 2u ||
        !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int cid = static_cast<unsigned char>(ent->client->ps.clientNum);
    const int weapIdx = BG_FindWeaponIndexForName(weapName);
    if (weapIdx <= 0) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    if (argc >= 3u) {
        const char* prop = nullptr;
        float val = 1.0f;
        if (!TryGetStringParam(1, SCRIPTINSTANCE_SERVER, prop) ||
            !TryGetFiniteFloatParam(2, SCRIPTINSTANCE_SERVER, val)) {
            se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
            return;
        }
        se::vm::AddBool(se::gameplay::SetPlayerWeaponModProp(cid, static_cast<std::uint32_t>(weapIdx), prop, val),
                        SCRIPTINSTANCE_SERVER);
        return;
    }
    // 2-arg form: (weaponName, associativeArrayOrStruct)
    if (se::vm::GetType(1, SCRIPTINSTANCE_SERVER) == se::vm::kVarPointer) {
        const unsigned int objId = se::vm::GetObject(1, SCRIPTINSTANCE_SERVER);
        if (IsArrayOrStructObject(SCRIPTINSTANCE_SERVER, objId)) {
            std::vector<se::vm::ChildVarEntry> children;
            if (se::vm::ReadArrayOrStructChildren(SCRIPTINSTANCE_SERVER, objId, children)) {
                bool anyOk = false;
                for (const auto& ch : children) {
                    if (!ch.isStringKey) continue;
                    float val = 1.0f;
                    if (ch.valueType == se::vm::kVarFloat) {
                        if (!std::isfinite(ch.u.floatValue)) continue;
                        val = ch.u.floatValue;
                    } else if (ch.valueType == se::vm::kVarInteger) {
                        val = static_cast<float>(ch.u.intValue);
                    } else {
                        continue;
                    }
                    if (se::gameplay::SetPlayerWeaponModProp(cid, static_cast<std::uint32_t>(weapIdx), ch.stringKey, val)) {
                        anyOk = true;
                    }
                }
                se::vm::AddBool(anyOk, SCRIPTINSTANCE_SERVER);
                return;
            }
        }
    }
    se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SE_GetPlayerWeaponMod(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const char* weapName = nullptr;
    const char* prop = nullptr;
    if (!ent || !ent->client ||
        !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName) ||
        !TryGetStringParam(1, SCRIPTINSTANCE_SERVER, prop)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    const int cid = static_cast<unsigned char>(ent->client->ps.clientNum);
    const int weapIdx = BG_FindWeaponIndexForName(weapName);
    if (weapIdx <= 0) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    bool valid = false;
    const float v = se::gameplay::GetPlayerWeaponModProp(cid, static_cast<std::uint32_t>(weapIdx), prop, &valid);
    if (!valid) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddFloat(v, SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SE_ClearPlayerWeaponMod(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int cid = static_cast<unsigned char>(ent->client->ps.clientNum);
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) >= 1u && se::vm::IsDefined(0, SCRIPTINSTANCE_SERVER)) {
        const char* weapName = nullptr;
        if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName)) {
            se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
            return;
        }
        const int weapIdx = BG_FindWeaponIndexForName(weapName);
        if (weapIdx > 0) se::gameplay::ClearPlayerWeaponMod(cid, static_cast<std::uint32_t>(weapIdx));
    } else {
        se::gameplay::ClearAllPlayerWeaponMods(cid);
    }
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SE_SetWeaponCamo(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const char* weapName = nullptr;
    const char* relPath = nullptr;
    if (!ent || !ent->client ||
        !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName) ||
        !TryGetStringParam(1, SCRIPTINSTANCE_SERVER, relPath) || !relPath[0]) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int cid = static_cast<unsigned char>(ent->client->ps.clientNum);
    const int weapIdx = BG_FindWeaponIndexForName(weapName);
    if (weapIdx <= 0) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    SE_EnsureSandboxRootConfigured();
    std::filesystem::path absPath;
    if (!se::sfs::ResolveReadableModAsset(se::sfs::GlobalFs().GetRoot(), relPath,
                                          {".png", ".jpg", ".jpeg", ".dds", ".bmp", ".tga"}, absPath)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const bool ok = se::gameplay::SetPlayerWeaponCamo(cid, static_cast<std::uint32_t>(weapIdx), relPath);
    se::vm::AddBool(ok, SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SE_GetWeaponCamo(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const char* weapName = nullptr;
    if (!ent || !ent->client || !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName)) {
        se::vm::AddString("", SCRIPTINSTANCE_SERVER);
        return;
    }
    const int cid = static_cast<unsigned char>(ent->client->ps.clientNum);
    const int weapIdx = BG_FindWeaponIndexForName(weapName);
    if (weapIdx <= 0) {
        se::vm::AddString("", SCRIPTINSTANCE_SERVER);
        return;
    }
    const std::string p = se::gameplay::GetPlayerWeaponCamo(cid, static_cast<std::uint32_t>(weapIdx));
    se::vm::AddString(p.c_str(), SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SE_ClearWeaponCamo(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int cid = static_cast<unsigned char>(ent->client->ps.clientNum);
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) >= 1u && se::vm::IsDefined(0, SCRIPTINSTANCE_SERVER)) {
        const char* weapName = nullptr;
        if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName)) {
            se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
            return;
        }
        const int weapIdx = BG_FindWeaponIndexForName(weapName);
        if (weapIdx > 0) se::gameplay::ClearPlayerWeaponCamo(cid, static_cast<std::uint32_t>(weapIdx));
    } else {
        se::gameplay::ClearAllPlayerWeaponCamos(cid);
    }
    ClearActiveCamoSwap();
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

bool ParseHandLeft(unsigned int paramIdx) {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) <= paramIdx) return false;
    const int t = se::vm::GetType(paramIdx, SCRIPTINSTANCE_SERVER);
    if (IsStringType(t)) {
        const std::string low = ToLowerAscii(se::vm::GetString(paramIdx, SCRIPTINSTANCE_SERVER));
        return (low == "left" || low == "l" || low == "1" || low == "lh");
    }
    if (t == se::vm::kVarInteger) {
        return se::vm::GetInt(paramIdx, SCRIPTINSTANCE_SERVER) != 0;
    }
    if (t == se::vm::kVarFloat) {
        const float f = se::vm::GetFloat(paramIdx, SCRIPTINSTANCE_SERVER);
        return std::isfinite(f) && f != 0.0f;
    }
    return false;
}

unsigned int ResolveHandWeaponIndex(unsigned int baseIdx, bool leftHand) {
    if (baseIdx == 0u || baseIdx >= BG_GetNumWeapons()) return 0u;
    if (!leftHand) return baseIdx;
    WeaponDef* wd = BG_GetWeaponDef(baseIdx);
    if (wd && wd->bDualWield && wd->dualWieldWeaponIndex > 0u && wd->dualWieldWeaponIndex < BG_GetNumWeapons()) {
        return wd->dualWieldWeaponIndex;
    }
    return 0u;
}

void __cdecl PlayerCmd_GetWeaponClipAmmoHand(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const char* weapName = nullptr;
    if (!ent || !ent->client || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2u ||
        !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName)) {
        se::vm::AddInt(-1, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int baseIdx = BG_FindWeaponIndexForName(weapName);
    if (baseIdx <= 0) {
        se::vm::AddInt(-1, SCRIPTINSTANCE_SERVER);
        return;
    }
    const bool leftHand = ParseHandLeft(1u);
    const unsigned int targetIdx = ResolveHandWeaponIndex(static_cast<unsigned int>(baseIdx), leftHand);
    if (targetIdx == 0u) {
        se::vm::AddInt(-1, SCRIPTINSTANCE_SERVER);
        return;
    }
    WeaponVariantDef* wvd = BG_GetWeaponVariantDef(targetIdx);
    if (!wvd || wvd->iClipIndex < 0) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    AmmoClip* clip = BG_GetAmmoClip(&ent->client->ps, wvd->iClipIndex);
    se::vm::AddInt(clip ? clip->count : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_SetWeaponClipAmmoHand(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const char* weapName = nullptr;
    int count = 0;
    if (!ent || !ent->client || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 3u ||
        !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, weapName) ||
        !TryGetIntParam(2, SCRIPTINSTANCE_SERVER, count)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int baseIdx = BG_FindWeaponIndexForName(weapName);
    if (baseIdx <= 0) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const bool leftHand = ParseHandLeft(1u);
    if (count < 0) count = 0;
    const unsigned int targetIdx = ResolveHandWeaponIndex(static_cast<unsigned int>(baseIdx), leftHand);
    if (targetIdx == 0u) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    WeaponVariantDef* wvd = BG_GetWeaponVariantDef(targetIdx);
    if (!wvd || wvd->iClipIndex < 0) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    AmmoClip* clip = BG_AddAmmoClip(&ent->client->ps, wvd->iClipIndex);
    if (!clip) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    clip->count = count;
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// GSC & CSC Builtins: Camera & Viewmodel Rig + Dynamic Attachments
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetCameraOffset() {
    if (se::vm::GetNumParam(Inst) < 1u) return;
    float v[3]{};
    if (se::vm::GetType(0, Inst) == se::vm::kVarVector) {
        if (!TryGetVectorParam(0, Inst, v)) return;
        const bool local = (se::vm::GetNumParam(Inst) >= 2u) ? (GetParamNumber(1, Inst, 1.0f) != 0.0f) : true;
        se::gameplay::SetCameraOffset(v[0], v[1], v[2], local);
    } else if (se::vm::GetNumParam(Inst) >= 3u) {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        if (!TryGetFiniteFloatParam(0, Inst, x) ||
            !TryGetFiniteFloatParam(1, Inst, y) ||
            !TryGetFiniteFloatParam(2, Inst, z)) return;
        const bool local = (se::vm::GetNumParam(Inst) >= 4u) ? (GetParamNumber(3, Inst, 1.0f) != 0.0f) : true;
        se::gameplay::SetCameraOffset(x, y, z, local);
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetCameraAnglesOffset() {
    if (se::vm::GetNumParam(Inst) < 1u) return;
    float v[3]{};
    if (se::vm::GetType(0, Inst) == se::vm::kVarVector) {
        if (!TryGetVectorParam(0, Inst, v)) return;
        se::gameplay::SetCameraAnglesOffset(v[0], v[1], v[2]);
    } else if (se::vm::GetNumParam(Inst) >= 3u) {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        if (!TryGetFiniteFloatParam(0, Inst, x) ||
            !TryGetFiniteFloatParam(1, Inst, y) ||
            !TryGetFiniteFloatParam(2, Inst, z)) return;
        se::gameplay::SetCameraAnglesOffset(x, y, z);
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetCameraRoll() {
    float v = 0.0f;
    if (!TryGetFiniteFloatParam(0, Inst, v)) return;
    se::gameplay::SetCameraRoll(v);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetCameraFOV() {
    float v = 0.0f;
    if (!TryGetFiniteFloatParam(0, Inst, v)) return;
    se::gameplay::SetCameraFOV(v);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LerpCamera() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 5u) return;
    float off[3]{}, ang[3]{};
    const float* pOff = nullptr;
    const float* pAng = nullptr;
    if (TryGetVectorParam(0, Inst, off)) {
        pOff = off;
    }
    if (TryGetVectorParam(1, Inst, ang)) {
        pAng = ang;
    }
    const float roll = GetParamNumber(2, Inst, 0.0f);
    const float fov = GetParamNumber(3, Inst, 0.0f);
    const std::uint32_t durMs = SafeFloatToUInt32(GetParamNumber(4, Inst, 0.0f), 0u, 600000u);
    const char* easingStr = nullptr;
    const auto easing = (argc >= 6u && TryGetStringParam(5, Inst, easingStr))
        ? se::gameplay::ParseEasingMode(easingStr)
        : se::gameplay::EasingMode::SmoothStep;
    se::gameplay::LerpCamera(pOff, pAng, roll, fov, durMs, easing, NowSteadyMs());
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ResetCamera() {
    se::gameplay::ResetCamera();
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetViewmodelOffset() {
    if (se::vm::GetNumParam(Inst) < 1u) return;
    float v[3]{};
    if (se::vm::GetType(0, Inst) == se::vm::kVarVector) {
        if (!TryGetVectorParam(0, Inst, v)) return;
        se::gameplay::SetViewmodelOffset(v[0], v[1], v[2]);
    } else if (se::vm::GetNumParam(Inst) >= 3u) {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        if (!TryGetFiniteFloatParam(0, Inst, x) ||
            !TryGetFiniteFloatParam(1, Inst, y) ||
            !TryGetFiniteFloatParam(2, Inst, z)) return;
        se::gameplay::SetViewmodelOffset(x, y, z);
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetViewmodelAngles() {
    if (se::vm::GetNumParam(Inst) < 1u) return;
    float v[3]{};
    if (se::vm::GetType(0, Inst) == se::vm::kVarVector) {
        if (!TryGetVectorParam(0, Inst, v)) return;
        se::gameplay::SetViewmodelAngles(v[0], v[1], v[2]);
    } else if (se::vm::GetNumParam(Inst) >= 3u) {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        if (!TryGetFiniteFloatParam(0, Inst, x) ||
            !TryGetFiniteFloatParam(1, Inst, y) ||
            !TryGetFiniteFloatParam(2, Inst, z)) return;
        se::gameplay::SetViewmodelAngles(x, y, z);
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetViewmodelFOV() {
    float v = 0.0f;
    if (!TryGetFiniteFloatParam(0, Inst, v)) return;
    se::gameplay::SetViewmodelFOV(v);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetViewmodelBobScale() {
    float v = 1.0f;
    if (!TryGetFiniteFloatParam(0, Inst, v)) return;
    se::gameplay::SetViewmodelBobScale(v);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_LerpViewmodel() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 4u) return;
    float off[3]{}, ang[3]{};
    const float* pOff = nullptr;
    const float* pAng = nullptr;
    if (TryGetVectorParam(0, Inst, off)) {
        pOff = off;
    }
    if (TryGetVectorParam(1, Inst, ang)) {
        pAng = ang;
    }
    const float fov = GetParamNumber(2, Inst, 0.0f);
    const std::uint32_t durMs = SafeFloatToUInt32(GetParamNumber(3, Inst, 0.0f), 0u, 600000u);
    const char* easingStr = nullptr;
    const auto easing = (argc >= 5u && TryGetStringParam(4, Inst, easingStr))
        ? se::gameplay::ParseEasingMode(easingStr)
        : se::gameplay::EasingMode::SmoothStep;
    se::gameplay::LerpViewmodel(pOff, pAng, fov, durMs, easing, NowSteadyMs());
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ResetViewmodel() {
    se::gameplay::ResetViewmodel();
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ViewmodelHidePart() {
    const char* tag = nullptr;
    if (!TryGetStringParam(0, Inst, tag)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::vm::AddBool(se::gameplay::HideViewmodelPart(tag), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ViewmodelShowPart() {
    const char* tag = nullptr;
    if (!TryGetStringParam(0, Inst, tag)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::vm::AddBool(se::gameplay::ShowViewmodelPart(tag), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ViewmodelAttachModel() {
    const unsigned int argc = se::vm::GetNumParam(Inst);
    const char* model = nullptr;
    const char* tag = nullptr;
    if (argc < 2u || !TryGetStringParam(0, Inst, model) || !TryGetStringParam(1, Inst, tag)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    float off[3]{0.0f, 0.0f, 0.0f};
    float ang[3]{0.0f, 0.0f, 0.0f};
    if (argc >= 3u && se::vm::IsDefined(2, Inst)) {
        if (!TryGetVectorParam(2, Inst, off)) {
            se::vm::AddBool(false, Inst);
            return;
        }
    }
    if (argc >= 4u && se::vm::IsDefined(3, Inst)) {
        if (!TryGetVectorParam(3, Inst, ang)) {
            se::vm::AddBool(false, Inst);
            return;
        }
    }
    se::vm::AddBool(se::gameplay::AttachViewmodelModel(model, tag, off, ang), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ViewmodelDetachModel() {
    const char* target = nullptr;
    if (!TryGetStringParam(0, Inst, target)) {
        se::vm::AddBool(false, Inst);
        return;
    }
    se::vm::AddBool(se::gameplay::DetachViewmodelModel(target), Inst);
}

void __cdecl PlayerCmd_SE_ViewmodelHidePart(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    Builtin_SE_ViewmodelHidePart<SCRIPTINSTANCE_SERVER>();
}

void __cdecl PlayerCmd_SE_ViewmodelShowPart(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    Builtin_SE_ViewmodelShowPart<SCRIPTINSTANCE_SERVER>();
}

void __cdecl PlayerCmd_SE_ViewmodelAttachModel(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    Builtin_SE_ViewmodelAttachModel<SCRIPTINSTANCE_SERVER>();
}

void __cdecl PlayerCmd_SE_ViewmodelDetachModel(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    Builtin_SE_ViewmodelDetachModel<SCRIPTINSTANCE_SERVER>();
}

// =========================================================================
// GSC Builtins: Unlimited Custom Perks
// =========================================================================

void __cdecl GScr_SE_RegisterPerk() {
    const unsigned int argc = se::vm::GetNumParam(SCRIPTINSTANCE_SERVER);
    const char* name = nullptr;
    if (argc < 1u || !TryGetStringParam(0, SCRIPTINSTANCE_SERVER, name) || !name || !name[0]) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    if (!se::gameplay::RegisterCustomPerk(name)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    if (argc >= 3u) {
        const char* prop = nullptr;
        float val = 1.0f;
        if (!TryGetStringParam(1, SCRIPTINSTANCE_SERVER, prop) ||
            !TryGetFiniteFloatParam(2, SCRIPTINSTANCE_SERVER, val)) {
            se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
            return;
        }
        se::vm::AddBool(se::gameplay::SetCustomPerkModifier(name, prop, val), SCRIPTINSTANCE_SERVER);
        return;
    }
    if (argc == 2u && se::vm::GetType(1, SCRIPTINSTANCE_SERVER) == se::vm::kVarPointer) {
        const unsigned int objId = se::vm::GetObject(1, SCRIPTINSTANCE_SERVER);
        if (IsArrayOrStructObject(SCRIPTINSTANCE_SERVER, objId)) {
            std::vector<se::vm::ChildVarEntry> children;
            if (se::vm::ReadArrayOrStructChildren(SCRIPTINSTANCE_SERVER, objId, children)) {
                for (const auto& ch : children) {
                    if (!ch.isStringKey) continue;
                    float val = 1.0f;
                    if (ch.valueType == se::vm::kVarFloat) {
                        if (!std::isfinite(ch.u.floatValue)) continue;
                        val = ch.u.floatValue;
                    } else if (ch.valueType == se::vm::kVarInteger) {
                        val = static_cast<float>(ch.u.intValue);
                    } else {
                        continue;
                    }
                    se::gameplay::SetCustomPerkModifier(name, ch.stringKey, val);
                }
            }
        }
    }
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_SetPerkModifier() {
    const char* name = nullptr;
    const char* prop = nullptr;
    float val = 1.0f;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, name) ||
        !TryGetStringParam(1, SCRIPTINSTANCE_SERVER, prop) ||
        !TryGetFiniteFloatParam(2, SCRIPTINSTANCE_SERVER, val)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(se::gameplay::SetCustomPerkModifier(name, prop, val), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_GetPerkModifier() {
    const char* name = nullptr;
    const char* prop = nullptr;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, name) ||
        !TryGetStringParam(1, SCRIPTINSTANCE_SERVER, prop)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    bool valid = false;
    const float val = se::gameplay::GetCustomPerkModifier(name, prop, &valid);
    if (!valid) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddFloat(val, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_IsCustomPerkRegistered() {
    const char* name = nullptr;
    if (!TryGetStringParam(0, SCRIPTINSTANCE_SERVER, name)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(se::gameplay::IsCustomPerkRegistered(name), SCRIPTINSTANCE_SERVER);
}

void __cdecl PlayerCmd_GetPerks(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    if (!ent || !ent->client) return;

    for (unsigned int i = 0u; i < PERK_COUNT; ++i) {
        if (BG_HasPerk(ent->client->ps.perks, i)) {
            const char* nm = BG_GetPerkNameForIndex(i);
            if (nm && nm[0] && nm[0] != '<') {
                se::vm::AddString(nm, SCRIPTINSTANCE_SERVER);
                se::vm::AddArray(SCRIPTINSTANCE_SERVER);
            }
        }
    }
    const auto custom = se::gameplay::GetPlayerCustomPerks(static_cast<unsigned char>(ent->client->ps.clientNum));
    for (const auto& nm : custom) {
        se::vm::AddString(nm.c_str(), SCRIPTINSTANCE_SERVER);
        se::vm::AddArray(SCRIPTINSTANCE_SERVER);
    }
}

// =========================================================================
// GSC Methods & Builtins: Actor / AI / XAnim / Entity / Player / PathNode
// =========================================================================

std::uint8_t* GetActorPtr(gentity_s* ent) {
    if (!ent) return nullptr;
    return *reinterpret_cast<std::uint8_t**>(reinterpret_cast<std::uint8_t*>(ent) + 0x140u);
}

std::uint8_t* GetSentientPtr(gentity_s* ent) {
    if (!ent) return nullptr;
    return *reinterpret_cast<std::uint8_t**>(reinterpret_cast<std::uint8_t*>(ent) + 0x144u);
}

const char* AnimModeToName(int mode) {
    switch (mode) {
    case 0: return "none";
    case 1: return "normal";
    case 2: return "gravity";
    case 3: return "nogravity";
    case 4: return "zonly_physics";
    case 5: return "noclip";
    case 6: return "angle_deltas";
    case 7: return "angle_deltas_noclip";
    case 8: return "pos_deltas";
    default: return "unknown";
    }
}

void __cdecl ActorCmd_GetAnimState(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    std::uint8_t* actor = GetActorPtr(ent);
    if (!actor) {
        se::vm::AddString("", SCRIPTINSTANCE_SERVER);
        return;
    }
    const std::uint16_t poseSl = *reinterpret_cast<const std::uint16_t*>(actor + 0xD06u);
    if (poseSl != 0u) {
        const char* pose = se::vm::SL_ConvertToString(poseSl, SCRIPTINSTANCE_SERVER);
        if (pose && pose[0]) {
            se::vm::AddString(pose, SCRIPTINSTANCE_SERVER);
            return;
        }
    }
    const int eAnimMode = *reinterpret_cast<const int*>(actor + 0xDE4u);
    se::vm::AddString(AnimModeToName(eAnimMode), SCRIPTINSTANCE_SERVER);
}

void __cdecl ActorCmd_GetMoveMode(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    std::uint8_t* actor = GetActorPtr(ent);
    if (!actor) {
        se::vm::AddString("", SCRIPTINSTANCE_SERVER);
        return;
    }
    const std::uint8_t mm = actor[0xDDCu];
    static constexpr const char* kModes[4] = {"stop", "stop_soon", "walk", "run"};
    se::vm::AddString(mm < 4u ? kModes[mm] : "unknown", SCRIPTINSTANCE_SERVER);
}

void __cdecl ActorCmd_SetMoveMode(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    std::uint8_t* actor = GetActorPtr(ent);
    if (!actor || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1u) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    std::uint8_t val = 0xFFu;
    const int t0 = se::vm::GetType(0, SCRIPTINSTANCE_SERVER);
    if (IsStringType(t0)) {
        const std::string low = ToLowerAscii(se::vm::GetString(0, SCRIPTINSTANCE_SERVER));
        if (low == "stop") val = 0u;
        else if (low == "stop_soon") val = 1u;
        else if (low == "walk") val = 2u;
        else if (low == "run") val = 3u;
    } else if (t0 == se::vm::kVarInteger) {
        const int iv = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
        if (iv >= 0 && iv <= 3) val = static_cast<std::uint8_t>(iv);
    }
    if (val > 3u) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    actor[0xDDCu] = val;
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

struct ActiveLeafAnim {
    std::string name;
    float time = 0.0f;
    float weight = -1.0f;
};

void WalkXAnimInfoTree(const std::uint8_t* anims, std::uint32_t animSize,
                       std::uint16_t infoIdx, int depth, ActiveLeafAnim& best) {
    if (infoIdx == 0u || infoIdx >= 4096u || depth > 32) return;
    const auto* info = reinterpret_cast<const std::uint8_t*>(kXAnimInfoPoolAddr) + static_cast<std::size_t>(infoIdx) * 0x40u;
    const std::uint16_t children = *reinterpret_cast<const std::uint16_t*>(info + 0x0Cu);
    const std::uint16_t animIndex = *reinterpret_cast<const std::uint16_t*>(info + 0x10u);
    const float curTime = *reinterpret_cast<const float*>(info + 0x18u);
    const float curWeight = *reinterpret_cast<const float*>(info + 0x2Cu);

    if (children == 0u && animIndex < animSize && curWeight > best.weight) {
        const auto* entry = anims + 0x18u + static_cast<std::size_t>(animIndex) * 16u;
        const std::uint16_t entryChildren = *reinterpret_cast<const std::uint16_t*>(entry + 2u);
        if (entryChildren == 0u) {
            const char* nm = nullptr;
            const auto* parts = *reinterpret_cast<const char* const* const*>(entry + 12u);
            if (parts && *parts && (*parts)[0]) {
                nm = *parts;
            } else {
                const auto* debugNames = *reinterpret_cast<const char* const* const*>(anims + 0x10u);
                if (debugNames && debugNames[animIndex] && debugNames[animIndex][0]) {
                    nm = debugNames[animIndex];
                }
            }
            if (nm) {
                best.name = nm;
                best.time = curTime;
                best.weight = curWeight;
            }
        }
    }

    // Recurse children
    std::uint16_t child = children;
    int guard = 0;
    while (child != 0u && child < 4096u && guard++ < 64) {
        WalkXAnimInfoTree(anims, animSize, child, depth + 1, best);
        const auto* cinfo = reinterpret_cast<const std::uint8_t*>(kXAnimInfoPoolAddr) + static_cast<std::size_t>(child) * 0x40u;
        child = *reinterpret_cast<const std::uint16_t*>(cinfo + 0x0Au);
    }
}

ActiveLeafAnim FindActiveEntityAnim(gentity_s* ent) {
    ActiveLeafAnim best{};
    if (!ent) return best;
    const auto* tree = reinterpret_cast<const std::uint8_t*>(kG_GetEntAnimTree(ent));
    if (!tree) return best;
    const auto* anims = *reinterpret_cast<const std::uint8_t* const*>(tree + 0x00u);
    const std::uint16_t rootChild = *reinterpret_cast<const std::uint16_t*>(tree + 0x04u);
    if (!anims || rootChild == 0u) return best;
    const std::uint32_t animSize = *reinterpret_cast<const std::uint32_t*>(anims + 0x04u);
    if (animSize == 0u || animSize > 16384u) return best;
    WalkXAnimInfoTree(anims, animSize, rootChild, 0, best);
    return best;
}

void __cdecl ActorCmd_GetCurrentAnim(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const auto leaf = FindActiveEntityAnim(ent);
    se::vm::AddString(leaf.name.c_str(), SCRIPTINSTANCE_SERVER);
}

void __cdecl ActorCmd_SE_GetAnimTime(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    const auto leaf = FindActiveEntityAnim(ent);
    se::vm::AddFloat(leaf.weight >= 0.0f ? leaf.time : 0.0f, SCRIPTINSTANCE_SERVER);
}

void __cdecl ActorCmd_SetActorFrozen(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    float rawFrozen = 0.0f;
    if (!ent || !GetActorPtr(ent) || !TryGetFiniteFloatParam(0, SCRIPTINSTANCE_SERVER, rawFrozen)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const bool frozen = (rawFrozen != 0.0f);
    se::vm::AddBool(se::gameplay::SetActorFrozen(entref.entnum, frozen), SCRIPTINSTANCE_SERVER);
}

void __cdecl ActorCmd_IsActorFrozen(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !GetActorPtr(ent)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(se::gameplay::IsActorFrozen(entref.entnum), SCRIPTINSTANCE_SERVER);
}

void __cdecl ActorCmd_GetClaimedNode(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    std::uint8_t* sentient = GetSentientPtr(ent);
    if (!sentient) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    pathnode_t* node = *reinterpret_cast<pathnode_t**>(sentient + 0x5Cu);
    if (!node) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    kScr_AddPathnode(node, static_cast<int>(SCRIPTINSTANCE_SERVER));
}

void __cdecl ActorCmd_GetPathGoalPos(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    std::uint8_t* actor = GetActorPtr(ent);
    if (!actor) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    const auto* pathGoal = reinterpret_cast<const float*>(actor + 0x1948u);
    se::vm::AddVector(pathGoal, SCRIPTINSTANCE_SERVER);
}

void __cdecl EntCmd_GetTagNames(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    if (!ent) return;

    DObj* dobj = kCom_GetServerDObj(ent->s.number);
    if (!dobj) return;

    std::unordered_set<std::string> seen;
    const int numModels = DObjGetNumModels(dobj);
    for (int m = 0; m < numModels && m < DOBJ_MAX_SUBMODELS; ++m) {
        XModel* xm = DObjGetModel(dobj, m);
        if (!xm || !xm->boneNames) continue;
        const int numBones = static_cast<int>(static_cast<unsigned char>(xm->numBones));
        for (int b = 0; b < numBones && b < 256; ++b) {
            const unsigned int sl = xm->boneNames[b];
            if (sl == 0u) continue;
            const char* nm = se::vm::SL_ConvertToString(sl, SCRIPTINSTANCE_SERVER);
            if (!nm || !nm[0]) continue;
            if (seen.insert(nm).second) {
                se::vm::AddString(nm, SCRIPTINSTANCE_SERVER);
                se::vm::AddArray(SCRIPTINSTANCE_SERVER);
            }
        }
    }
}

void __cdecl EntCmd_GetBoundingBox(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    if (!ent) return;

    const auto* eb = reinterpret_cast<const std::uint8_t*>(ent);
    const auto* mins = reinterpret_cast<const float*>(eb + 0xE8u);
    const auto* maxs = reinterpret_cast<const float*>(eb + 0xF4u);
    const auto* org  = reinterpret_cast<const float*>(eb + 0x11Cu);
    const float absmin[3] = {org[0] + mins[0], org[1] + mins[1], org[2] + mins[2]};
    const float absmax[3] = {org[0] + maxs[0], org[1] + maxs[1], org[2] + maxs[2]};

    auto addKeyVec = [](const char* key, const float v[3]) {
        const unsigned int sl = se::vm::SL_GetString(key, 0u, SCRIPTINSTANCE_SERVER);
        se::vm::AddVector(v, SCRIPTINSTANCE_SERVER);
        se::vm::AddArrayStringIndexed(sl, SCRIPTINSTANCE_SERVER);
        se::vm::SL_RemoveRefToString(SCRIPTINSTANCE_SERVER, sl);
    };
    addKeyVec("mins", mins);
    addKeyVec("maxs", maxs);
    addKeyVec("absmin", absmin);
    addKeyVec("absmax", absmax);
}

void __cdecl PlayerCmd_GetInputDevice(scr_entref_t entref) {
    gentity_s* ent = ResolveEntityRef(entref);
    if (!ent || !ent->client) {
        se::vm::AddString("keyboard_mouse", SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddString(se::input::GetLastInputDevice(), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_GetAllPathNodes() {
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    const unsigned int count = g_path.actualNodeCount;
    const unsigned int safeCount = (count <= PATH_MAX_NODES) ? count : PATH_MAX_NODES;
    for (unsigned int i = 0u; i < safeCount; ++i) {
        se::vm::AddEntityNum(static_cast<int>(i), 2u, SCRIPTINSTANCE_SERVER, 0u);
        se::vm::AddArray(SCRIPTINSTANCE_SERVER);
    }
}

bool ValidatePathNodePtr(pathnode_t* node) {
    if (!node || !gameWorldCurrent || !gameWorldCurrent->path.nodes) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(gameWorldCurrent->path.nodes);
    const auto addr = reinterpret_cast<std::uintptr_t>(node);
    const unsigned int count = g_path.actualNodeCount;
    if (count == 0u || count > PATH_MAX_NODES) return false;
    if (addr < base || ((addr - base) % sizeof(pathnode_t)) != 0u) return false;
    const auto idx = static_cast<unsigned int>((addr - base) / sizeof(pathnode_t));
    return idx < count;
}

pathnode_t* ResolvePathNodeParam(unsigned int idx) {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) <= idx) return nullptr;
    if (se::vm::GetType(idx, SCRIPTINSTANCE_SERVER) != se::vm::kVarPointer) return nullptr;
    const unsigned int objId = se::vm::GetObject(idx, SCRIPTINSTANCE_SERVER);
    if (objId == 0u || se::vm::GetObjectType(SCRIPTINSTANCE_SERVER, objId) != se::vm::kObjTypeEntity) {
        return nullptr;
    }
    const scr_entref_t ref = se::vm::GetEntityRef(idx, SCRIPTINSTANCE_SERVER);
    if (ref.classnum != 2u) return nullptr;
    const unsigned int count = g_path.actualNodeCount;
    if (!gameWorldCurrent || !gameWorldCurrent->path.nodes || count == 0u || count > PATH_MAX_NODES || ref.entnum >= count) {
        return nullptr;
    }
    pathnode_t* node = kScr_GetPathnode(idx, static_cast<int>(SCRIPTINSTANCE_SERVER));
    return ValidatePathNodePtr(node) ? node : nullptr;
}

void __cdecl GScr_SE_ConnectPathNodes() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2u) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    pathnode_t* a = ResolvePathNodeParam(0u);
    pathnode_t* b = ResolvePathNodeParam(1u);
    if (!a || !b || a == b) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    kPath_ConnectNodes(a, b);
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DisconnectPathNodes() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2u) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    pathnode_t* a = ResolvePathNodeParam(0u);
    pathnode_t* b = ResolvePathNodeParam(1u);
    if (!a || !b || a == b) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    kPath_DisconnectNodes(a, b);
    se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetGameplayStats() {
    const auto t = se::gameplay::GetGameplayTelemetry();
    auto addKeyFloat = [](const char* key, float v) {
        const unsigned int sl = se::vm::SL_GetString(key, 0u, Inst);
        se::vm::AddFloat(v, Inst);
        se::vm::AddArrayStringIndexed(sl, Inst);
        se::vm::SL_RemoveRefToString(Inst, sl);
    };
    se::vm::MakeArray(Inst);
    se::vm::AddArrayKeyInt("pmove_active_ticks", static_cast<int>(t.pmoveActiveTicks), Inst);
    se::vm::AddArrayKeyInt("double_jump_triggers", static_cast<int>(t.doubleJumpTriggers), Inst);
    se::vm::AddArrayKeyInt("crouch_slide_triggers", static_cast<int>(t.crouchSlideTriggers), Inst);
    se::vm::AddArrayKeyInt("air_accel_ticks", static_cast<int>(t.airAccelTicks), Inst);
    se::vm::AddArrayKeyInt("mantle_starts", static_cast<int>(t.mantleStarts), Inst);
    se::vm::AddArrayKeyInt("mantle_ends", static_cast<int>(t.mantleEnds), Inst);
    se::vm::AddArrayKeyInt("recoil_spray_shots", static_cast<int>(t.recoilSprayShots), Inst);
    se::vm::AddArrayKeyInt("recoil_scaled_shots", static_cast<int>(t.recoilScaledShots), Inst);
    addKeyFloat("last_recoil_pitch", t.lastRecoilPitch);
    addKeyFloat("last_recoil_yaw", t.lastRecoilYaw);
    se::vm::AddArrayKeyInt("spread_scaled_calls", static_cast<int>(t.spreadScaledCalls), Inst);
    addKeyFloat("last_spread_min", t.lastSpreadMin);
    addKeyFloat("last_spread_max", t.lastSpreadMax);
    se::vm::AddArrayKeyInt("bullet_scaled_shots", static_cast<int>(t.bulletScaledShots), Inst);
    addKeyFloat("last_bullet_dmg_scale", t.lastBulletDamageScale);
    se::vm::AddArrayKeyInt("calcview_override_frames", static_cast<int>(t.calcViewOverrideFrames), Inst);
}

} // namespace

// =========================================================================
// Public Bridge Entry Points
// =========================================================================

void SE_InstallGameplayHooks() {
    if (g_gameplayHooksInstalled) return;
    g_gameplayHooksInstalled = true;

    auto& guard = se::GlobalPatchGuard();

    static constexpr std::uint8_t kExpPmoveSingle[9]   = {0x81, 0xEC, 0x98, 0x00, 0x00, 0x00, 0x0F, 0x57, 0xC0};
    static constexpr std::uint8_t kExpRecoil[9]        = {0x83, 0xEC, 0x10, 0x53, 0x55, 0x8B, 0x6C, 0x24, 0x1C};
    static constexpr std::uint8_t kExpSpread[9]        = {0x8B, 0x44, 0x24, 0x08, 0x53, 0x8B, 0x5C, 0x24, 0x08};
    static constexpr std::uint8_t kExpSprintLeft[6]    = {0x51, 0x56, 0x8B, 0x74, 0x24, 0x0C};
    static constexpr std::uint8_t kExpCalcView[9]      = {0x51, 0xF3, 0x0F, 0x10, 0x05, 0x94, 0xE3, 0xA4, 0x00};
    static constexpr std::uint8_t kExpAddWeapon[8]     = {0x83, 0xEC, 0x1C, 0x53, 0x8B, 0x5C, 0x24, 0x30};
    static constexpr std::uint8_t kExpActorThink[8]    = {0xA1, 0x80, 0xC7, 0xB4, 0x01, 0x83, 0xEC, 0x08};

    const bool ok1 = guard.VerifyAndDetour("PmoveSingle", 0x007640F0u, kExpPmoveSingle, sizeof(kExpPmoveSingle),
        reinterpret_cast<void*>(&hk_PmoveSingle), reinterpret_cast<void**>(&PmoveSingle_o));
    const bool ok2 = guard.VerifyAndDetour("BG_WeaponFireRecoil", 0x005676C0u, kExpRecoil, sizeof(kExpRecoil),
        reinterpret_cast<void*>(&hk_BG_WeaponFireRecoil), reinterpret_cast<void**>(&BG_WeaponFireRecoil_o));
    const bool ok3 = guard.VerifyAndDetour("BG_GetSpreadForWeapon", 0x00406CB0u, kExpSpread, sizeof(kExpSpread),
        reinterpret_cast<void*>(&hk_BG_GetSpreadForWeapon), reinterpret_cast<void**>(&BG_GetSpreadForWeapon_o));
    const bool ok4 = guard.VerifyAndDetour("PM_GetSprintLeft", 0x0067FDC0u, kExpSprintLeft, sizeof(kExpSprintLeft),
        reinterpret_cast<void*>(&hk_PM_GetSprintLeft), reinterpret_cast<void**>(&PM_GetSprintLeft_o));
    const bool ok5 = guard.VerifyAndDetour("CG_CalcViewValues", 0x00793FB0u, kExpCalcView, sizeof(kExpCalcView),
        reinterpret_cast<void*>(&hk_CG_CalcViewValues), reinterpret_cast<void**>(&CG_CalcViewValues_o));
    const bool ok6 = guard.VerifyAndDetour("CG_AddPlayerWeapon", 0x0050B6F0u, kExpAddWeapon, sizeof(kExpAddWeapon),
        reinterpret_cast<void*>(&hk_CG_AddPlayerWeapon), reinterpret_cast<void**>(&CG_AddPlayerWeapon_o));
    const bool ok7 = guard.VerifyAndDetour("Actor_Think", 0x0049E280u, kExpActorThink, sizeof(kExpActorThink),
        reinterpret_cast<void*>(&hk_Actor_Think), reinterpret_cast<void**>(&Actor_Think_o));

    se::log::Info("gameplay",
        "hooks installed pmove=%d recoil=%d spread=%d sprint=%d calcview=%d addweap=%d actorthink=%d",
        ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0, ok5 ? 1 : 0, ok6 ? 1 : 0, ok7 ? 1 : 0);
}

void SE_RegisterGameplayBuiltins() {
    using namespace se::script_reg;

    RegisterFeature("movement_physics");
    RegisterFeature("recoil_ballistics");
    RegisterFeature("per_player_weapons");
    RegisterFeature("camera_rig");
    RegisterFeature("viewmodel_rig");
    RegisterFeature("custom_perks");
    RegisterFeature("actor_xanim_pathnode");

    auto regBothFunc = [](const char* name, void* srv, void* cli) {
        Register(Domain::ServerFunc, name, srv);
        Register(Domain::ClientFunc, name, cli);
    };

    // 1. Movement Physics & Dynamic Mantle
    Register(Domain::ServerFunc, "se_setmovephysics",        (void*)&GScr_SE_SetMovePhysics);
    Register(Domain::ServerFunc, "se_getmovephysics",        (void*)&GScr_SE_GetMovePhysics);
    Register(Domain::ServerFunc, "se_resetmovephysics",      (void*)&GScr_SE_ResetMovePhysics);
    Register(Domain::ServerFunc, "se_onmantlestart",         (void*)&GScr_SE_OnMantleEvent<se::events::EventType::MantleStart>);
    Register(Domain::ServerFunc, "se_onmantleend",           (void*)&GScr_SE_OnMantleEvent<se::events::EventType::MantleEnd>);
    Register(Domain::ServerMethod, "se_setplayermovephysics",   (void*)&PlayerCmd_SE_SetPlayerMovePhysics);
    Register(Domain::ServerMethod, "se_clearplayermovephysics", (void*)&PlayerCmd_SE_ClearPlayerMovePhysics);

    // 2. Recoil Spray, Ballistics, Global Weapon Props, Per-Player Weapon Mods & Camo, Dual-Wield Ammo
    Register(Domain::ServerFunc, "se_setweaponspraypattern",   (void*)&GScr_SE_SetWeaponSprayPattern);
    Register(Domain::ServerFunc, "se_clearweaponspraypattern", (void*)&GScr_SE_ClearWeaponSprayPattern);
    Register(Domain::ServerFunc, "se_setweaponballistics",     (void*)&GScr_SE_SetWeaponBallistics);
    Register(Domain::ServerFunc, "se_clearweaponballistics",   (void*)&GScr_SE_ClearWeaponBallistics);
    Register(Domain::ServerFunc, "se_getweaponprop",           (void*)&GScr_SE_GetWeaponProp);
    Register(Domain::ServerFunc, "se_setweaponprop",           (void*)&GScr_SE_SetWeaponProp);
    Register(Domain::ServerFunc, "se_resetweapondef",          (void*)&GScr_SE_ResetWeaponDef);

    Register(Domain::ServerMethod, "se_setplayerweaponmod",    (void*)&PlayerCmd_SE_SetPlayerWeaponMod);
    Register(Domain::ServerMethod, "se_getplayerweaponmod",    (void*)&PlayerCmd_SE_GetPlayerWeaponMod);
    Register(Domain::ServerMethod, "se_clearplayerweaponmod",  (void*)&PlayerCmd_SE_ClearPlayerWeaponMod);
    Register(Domain::ServerMethod, "se_setweaponcamo",         (void*)&PlayerCmd_SE_SetWeaponCamo);
    Register(Domain::ServerMethod, "se_getweaponcamo",         (void*)&PlayerCmd_SE_GetWeaponCamo);
    Register(Domain::ServerMethod, "se_clearweaponcamo",       (void*)&PlayerCmd_SE_ClearWeaponCamo);
    Register(Domain::ServerMethod, "getweaponclipammohand",    (void*)&PlayerCmd_GetWeaponClipAmmoHand);
    Register(Domain::ServerMethod, "setweaponclipammohand",    (void*)&PlayerCmd_SetWeaponClipAmmoHand);

    // 3. Camera & Viewmodel Rig + Dynamic Attachments (Server + Client)
    regBothFunc("se_setcameraoffset",       (void*)&Builtin_SE_SetCameraOffset<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_SetCameraOffset<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_setcameraanglesoffset", (void*)&Builtin_SE_SetCameraAnglesOffset<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_SetCameraAnglesOffset<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_setcameraroll",         (void*)&Builtin_SE_SetCameraRoll<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_SetCameraRoll<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_setcamerafov",          (void*)&Builtin_SE_SetCameraFOV<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_SetCameraFOV<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_lerpcamera",            (void*)&Builtin_SE_LerpCamera<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_SE_LerpCamera<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_resetcamera",           (void*)&Builtin_SE_ResetCamera<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_SE_ResetCamera<SCRIPTINSTANCE_CLIENT>);

    regBothFunc("se_setviewmodeloffset",    (void*)&Builtin_SE_SetViewmodelOffset<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_SetViewmodelOffset<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_setviewmodelangles",    (void*)&Builtin_SE_SetViewmodelAngles<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_SetViewmodelAngles<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_setviewmodelfov",       (void*)&Builtin_SE_SetViewmodelFOV<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_SetViewmodelFOV<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_setviewmodelbobscale",  (void*)&Builtin_SE_SetViewmodelBobScale<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_SetViewmodelBobScale<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_lerpviewmodel",         (void*)&Builtin_SE_LerpViewmodel<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_LerpViewmodel<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_resetviewmodel",        (void*)&Builtin_SE_ResetViewmodel<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_ResetViewmodel<SCRIPTINSTANCE_CLIENT>);

    regBothFunc("se_viewmodelhidepart",     (void*)&Builtin_SE_ViewmodelHidePart<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_ViewmodelHidePart<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_viewmodelshowpart",     (void*)&Builtin_SE_ViewmodelShowPart<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_SE_ViewmodelShowPart<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_viewmodelattachmodel",  (void*)&Builtin_SE_ViewmodelAttachModel<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_ViewmodelAttachModel<SCRIPTINSTANCE_CLIENT>);
    regBothFunc("se_viewmodeldetachmodel",  (void*)&Builtin_SE_ViewmodelDetachModel<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_ViewmodelDetachModel<SCRIPTINSTANCE_CLIENT>);

    Register(Domain::ServerMethod, "se_viewmodelhidepart",     (void*)&PlayerCmd_SE_ViewmodelHidePart);
    Register(Domain::ServerMethod, "se_viewmodelshowpart",     (void*)&PlayerCmd_SE_ViewmodelShowPart);
    Register(Domain::ServerMethod, "se_viewmodelattachmodel",  (void*)&PlayerCmd_SE_ViewmodelAttachModel);
    Register(Domain::ServerMethod, "se_viewmodeldetachmodel",  (void*)&PlayerCmd_SE_ViewmodelDetachModel);

    // 4. Custom Perks
    Register(Domain::ServerFunc,   "se_registerperk",           (void*)&GScr_SE_RegisterPerk);
    Register(Domain::ServerFunc,   "se_setperkmodifier",        (void*)&GScr_SE_SetPerkModifier);
    Register(Domain::ServerFunc,   "se_getperkmodifier",        (void*)&GScr_SE_GetPerkModifier);
    Register(Domain::ServerFunc,   "se_iscustomperkregistered", (void*)&GScr_SE_IsCustomPerkRegistered);
    Register(Domain::ServerMethod, "getperks",                  (void*)&PlayerCmd_GetPerks);

    // 5. Actor / AI / XAnim / Entity / Player / PathNode
    Register(Domain::ServerMethod, "getanimstate",              (void*)&ActorCmd_GetAnimState);
    Register(Domain::ServerMethod, "getmovemode",               (void*)&ActorCmd_GetMoveMode);
    Register(Domain::ServerMethod, "setmovemode",               (void*)&ActorCmd_SetMoveMode);
    Register(Domain::ServerMethod, "getcurrentanim",            (void*)&ActorCmd_GetCurrentAnim);
    Register(Domain::ServerMethod, "se_getanimtime",            (void*)&ActorCmd_SE_GetAnimTime);
    Register(Domain::ServerMethod, "setactorfrozen",            (void*)&ActorCmd_SetActorFrozen);
    Register(Domain::ServerMethod, "isactorfrozen",             (void*)&ActorCmd_IsActorFrozen);
    Register(Domain::ServerMethod, "getclaimednode",            (void*)&ActorCmd_GetClaimedNode);
    Register(Domain::ServerMethod, "getpathgoalpos",            (void*)&ActorCmd_GetPathGoalPos);
    Register(Domain::ServerMethod, "gettagnames",               (void*)&EntCmd_GetTagNames);
    Register(Domain::ServerMethod, "getboundingbox",            (void*)&EntCmd_GetBoundingBox);
    Register(Domain::ServerMethod, "getinputdevice",            (void*)&PlayerCmd_GetInputDevice);

    Register(Domain::ServerFunc,   "se_getallpathnodes",        (void*)&GScr_SE_GetAllPathNodes);
    Register(Domain::ServerFunc,   "se_connectpathnodes",       (void*)&GScr_SE_ConnectPathNodes);
    Register(Domain::ServerFunc,   "se_disconnectpathnodes",    (void*)&GScr_SE_DisconnectPathNodes);
    regBothFunc("se_getgameplaystats",
                (void*)&Builtin_SE_GetGameplayStats<SCRIPTINSTANCE_SERVER>,
                (void*)&Builtin_SE_GetGameplayStats<SCRIPTINSTANCE_CLIENT>);
}

void SE_RevertGlobalWeaponDefEdits() {
    RevertWeapBackupsForWeapon(0u);
}

void SE_ShutdownGameplay(scriptInstance_t inst) {
    if (inst == SCRIPTINSTANCE_SERVER) {
        FreeAllAttachmentDObjs();
        ClearActiveCamoSwap();
        SE_RevertGlobalWeaponDefEdits();
        se::gameplay::ResetForMapShutdown();
        se::log::Info("gameplay", "shutdown_cleanup reset_all=1");
    }
}
