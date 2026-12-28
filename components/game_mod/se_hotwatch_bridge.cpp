#include "stdafx.h"
#include "se_geom3d_bridge.hpp"
#include "se_hotwatch_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_stdlib_bridge.hpp"

#include "../se_core/se_audio_engine.hpp"
#include "../se_core/se_hotwatch.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_overlay_state.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

constexpr std::size_t kMaxCachedSamplerTextures = 64u;
constexpr std::size_t kMaxPostShaderSourceBytes = 262144u;

const std::vector<std::string> kSamplerImageExts = {
    ".png", ".jpg", ".jpeg", ".dds"
};
const std::vector<std::string> kWatchShaderExts = {
    ".hlsl", ".fx", ".psh", ".vsh", ".shader"
};
const std::vector<std::string> kWatchImageExts = {
    ".png", ".jpg", ".jpeg", ".dds", ".tga", ".bmp"
};
const std::vector<std::string> kWatchAudioExts = {
    ".wav", ".ogg", ".mp3", ".flac", ".aac", ".wma"
};
const std::vector<std::string> kWatchAllExts = {
    ".hlsl", ".fx", ".psh", ".vsh", ".shader",
    ".png", ".jpg", ".jpeg", ".dds", ".tga", ".bmp",
    ".wav", ".ogg", ".mp3", ".flac", ".aac", ".wma"
};

struct CachedSamplerTexture {
    IDirect3DTexture9* tex = nullptr;
    UINT width = 0u;
    UINT height = 0u;
    std::uint64_t failed_gen = 0u;
    bool load_failed = false;
};

dvar_s* g_seHotWatchDvar = nullptr;

std::mutex g_cbMutex;
SeHotWatchCallbacks g_callbacks{};

// Render-thread owned D3D9 sampler texture cache (keyed by lowercase normalized relPath).
std::mutex g_samplerCacheMutex;
IDirect3DDevice9* g_boundDevice = nullptr;
std::unordered_map<std::string, CachedSamplerTexture> g_samplerTexCache;
std::atomic<bool> g_pendingTexPurge{false};
std::atomic<std::uint32_t> g_boundSamplerSlotMask{0u};

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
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

void EnsureHotWatchDvar() {
    if (!g_seHotWatchDvar) {
        g_seHotWatchDvar = Dvar_FindVar("se_hotwatch");
        if (!g_seHotWatchDvar) {
            g_seHotWatchDvar = Dvar_RegisterBool(
                "se_hotwatch", false, DVAR_EXTERNAL,
                "Enable LinkerMod-SE live Win32 file-watcher asset hot-reload (0/1)");
        }
    }
}

bool IsHotWatchDvarEnabled() {
    EnsureHotWatchDvar();
    return (g_seHotWatchDvar != nullptr) && g_seHotWatchDvar->current.enabled;
}

void SyncHotWatchEnabledFromDvar() {
    const bool dvarOn = IsHotWatchDvarEnabled();
    if (dvarOn != se::hotwatch::IsEnabled()) {
        se::hotwatch::SetEnabled(dvarOn);
        se::log::Info("hotwatch", "se_hotwatch toggled -> %d (watches=%zu)",
                      dvarOn ? 1 : 0, se::hotwatch::ActiveWatchCount());
    }
}

void ReleaseAllSamplerTexturesLocked() {
    for (auto& kv : g_samplerTexCache) {
        if (kv.second.tex) {
            kv.second.tex->Release();
            kv.second.tex = nullptr;
        }
    }
    g_samplerTexCache.clear();
}

void ReleaseAllSamplerTexturesOnRenderThread() {
    std::lock_guard<std::mutex> lock(g_samplerCacheMutex);
    ReleaseAllSamplerTexturesLocked();
}

void InvalidateSamplerTextureOnRenderThread(std::string_view normalizedRelPath) {
    const std::string key = ToLowerAscii(normalizedRelPath);
    std::lock_guard<std::mutex> lock(g_samplerCacheMutex);
    auto it = g_samplerTexCache.find(key);
    if (it != g_samplerTexCache.end()) {
        if (it->second.tex) {
            it->second.tex->Release();
            it->second.tex = nullptr;
        }
        g_samplerTexCache.erase(it);
    }
}

IDirect3DTexture9* GetOrCreateSamplerTextureOnRenderThread(
    IDirect3DDevice9* dev,
    const se::hotwatch::ShaderTextureBinding& binding) {
    if (!dev || binding.normalized_rel_path.empty()) return nullptr;

    const std::string key = ToLowerAscii(binding.normalized_rel_path);
    {
        std::lock_guard<std::mutex> lock(g_samplerCacheMutex);
        if (g_boundDevice != dev) {
            ReleaseAllSamplerTexturesLocked();
            g_boundDevice = dev;
        }

        auto it = g_samplerTexCache.find(key);
        if (it != g_samplerTexCache.end()) {
            if (it->second.tex) {
                return it->second.tex;
            }
            if (it->second.load_failed && it->second.failed_gen == binding.generation) {
                return nullptr;
            }
        }
    }

    SE_EnsureSandboxRootConfigured();
    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(
            binding.normalized_rel_path, kSamplerImageExts, absPath, &reason)) {
        se::log::Warn("hotwatch", "sampler texture '%s' resolve failed: %s",
                      binding.normalized_rel_path.c_str(), reason.c_str());
        std::lock_guard<std::mutex> lock(g_samplerCacheMutex);
        g_samplerTexCache[key] = CachedSamplerTexture{nullptr, 0u, 0u, binding.generation, true};
        return nullptr;
    }

    std::ifstream ifs(absPath, std::ios::binary);
    if (!ifs.is_open()) {
        std::lock_guard<std::mutex> lock(g_samplerCacheMutex);
        g_samplerTexCache[key] = CachedSamplerTexture{nullptr, 0u, 0u, binding.generation, true};
        return nullptr;
    }
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(ifs)),
                                    std::istreambuf_iterator<char>());
    if (bytes.empty() || bytes.size() > se::sfs::kMaxFileBytes) {
        std::lock_guard<std::mutex> lock(g_samplerCacheMutex);
        g_samplerTexCache[key] = CachedSamplerTexture{nullptr, 0u, 0u, binding.generation, true};
        return nullptr;
    }

    const DWORD usage = IsD3D9ExAvailable() ? D3DUSAGE_DYNAMIC : 0u;
    const D3DPOOL pool = IsD3D9ExAvailable() ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED;
    D3DXIMAGE_INFO info{};
    IDirect3DTexture9* tex = nullptr;
    const HRESULT hr = D3DXCreateTextureFromFileInMemoryEx(
        dev, bytes.data(), static_cast<UINT>(bytes.size()),
        D3DX_DEFAULT_NONPOW2, D3DX_DEFAULT_NONPOW2, 1,
        usage, D3DFMT_A8R8G8B8, pool,
        D3DX_FILTER_LINEAR, D3DX_FILTER_NONE, 0, &info, nullptr, &tex);
    if (FAILED(hr) || !tex) {
        se::log::Warn("hotwatch", "D3DXCreateTextureFromFileInMemoryEx failed for '%s' hr=0x%08X",
                      binding.normalized_rel_path.c_str(), static_cast<unsigned int>(hr));
        std::lock_guard<std::mutex> lock(g_samplerCacheMutex);
        g_samplerTexCache[key] = CachedSamplerTexture{nullptr, 0u, 0u, binding.generation, true};
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(g_samplerCacheMutex);
    if (g_boundDevice != dev) {
        tex->Release();
        return nullptr;
    }
    auto existing = g_samplerTexCache.find(key);
    if (existing != g_samplerTexCache.end()) {
        if (existing->second.tex) {
            existing->second.tex->Release();
        }
        existing->second = CachedSamplerTexture{tex, info.Width, info.Height, 0u, false};
        return tex;
    }
    if (g_samplerTexCache.size() >= kMaxCachedSamplerTextures) {
        auto victim = g_samplerTexCache.begin();
        if (victim->second.tex) {
            victim->second.tex->Release();
        }
        g_samplerTexCache.erase(victim);
    }
    g_samplerTexCache[key] = CachedSamplerTexture{tex, info.Width, info.Height, 0u, false};
    return tex;
}

bool DefaultReloadPostShader(const se::hotwatch::DirtyAssetEvent& ev) {
    std::ifstream ifs(ev.abs_path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::string src((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (src.empty() || src.size() > kMaxPostShaderSourceBytes) {
        return false;
    }

    // Preserve existing pass order, enabled state, and params across hot-reload.
    int passOrder = 0;
    bool wasEnabled = false;
    bool hadExisting = false;
    std::array<std::array<float, 4>, 16> savedParams{};
    const std::string targetLower = ToLowerAscii(ev.target_id);
    const auto existing = se::overlay::SnapshotPostShaders();
    for (const auto& s : existing) {
        if (s.name == targetLower) {
            passOrder = s.pass_order;
            wasEnabled = s.enabled;
            savedParams = s.params;
            hadExisting = true;
            break;
        }
    }

    if (!se::overlay::RegisterPostShader(ev.target_id, src, ev.normalized_rel_path, passOrder)) {
        return false;
    }
    if (hadExisting) {
        for (int slot = 1; slot <= 15; ++slot) {
            const auto& p = savedParams[static_cast<std::size_t>(slot)];
            se::overlay::SetPostShaderParam(ev.target_id, slot, p[0], p[1], p[2], p[3]);
        }
        se::overlay::SetPostShaderEnabled(ev.target_id, wasEnabled);
    }
    return true;
}

bool DefaultReloadImage(const se::hotwatch::DirtyAssetEvent& ev) {
    // Evict any cached shader sampler texture so it reloads on the next draw.
    const bool wasSamplerTex = se::hotwatch::IsRelPathBoundAsShaderTexture(ev.normalized_rel_path);
    InvalidateSamplerTextureOnRenderThread(ev.normalized_rel_path);

    // L5-02: Route animated-image targets to se::geom3d reload instead of static RequestImageSwap.
    bool matchedAnimated = false;
    const bool animOk = SE_Geom3dReloadAnimatedImage(
        ev.target_id.c_str(), ev.normalized_rel_path.c_str(), ev.abs_path, &matchedAnimated);
    if (matchedAnimated) {
        return animOk;
    }

    if (se::overlay::IsImageSwapped(ev.target_id)) {
        std::ifstream ifs(ev.abs_path, std::ios::binary);
        if (!ifs.is_open()) {
            return false;
        }
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(ifs)),
                                        std::istreambuf_iterator<char>());
        if (bytes.empty() || bytes.size() > se::sfs::kMaxFileBytes) {
            return false;
        }
        return se::overlay::RequestImageSwap(ev.target_id, std::move(bytes), ev.normalized_rel_path);
    }

    if (wasSamplerTex) {
        // Verify file is readable before reporting reload success.
        std::ifstream ifs(ev.abs_path, std::ios::binary);
        return ifs.is_open() && ifs.peek() != std::ifstream::traits_type::eof();
    }

    // Fallback: attempt image swap if target_id looks like a loaded GfxImage name.
    std::ifstream ifs(ev.abs_path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(ifs)),
                                    std::istreambuf_iterator<char>());
    if (bytes.empty() || bytes.size() > se::sfs::kMaxFileBytes) {
        return false;
    }
    return se::overlay::RequestImageSwap(ev.target_id, std::move(bytes), ev.normalized_rel_path);
}

bool DefaultReloadAudio(const se::hotwatch::DirtyAssetEvent& ev) {
    se::audio::DecodedPcm pcm{};
    std::string err;
    if (!se::audio::DecodeAudioFile(ev.abs_path, pcm, err)) {
        se::log::Warn("hotwatch", "audio reload decode failed for '%s': %s",
                      ev.normalized_rel_path.c_str(), err.c_str());
        return false;
    }
    return true;
}

bool PathStartsWithCaseInsensitive(const std::filesystem::path& child,
                                   const std::filesystem::path& parent) {
    auto cIt = child.begin();
    auto pIt = parent.begin();
    for (; pIt != parent.end(); ++pIt, ++cIt) {
        if (cIt == child.end()) return false;
        if (ToLowerAscii(cIt->string()) != ToLowerAscii(pIt->string())) {
            return false;
        }
    }
    return true;
}

// =========================================================================
// GSC & CSC Builtins
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_SetShaderTexture() {
    SE_EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(Inst) < 3) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* shaderId = ReadStringArgSafe(Inst, 0u);
    const int slot = ReadIntArg(Inst, 1u, -1);
    const char* sourceSpec = ReadStringArgSafe(Inst, 2u);
    if (!shaderId || !*shaderId || !sourceSpec || !*sourceSpec) {
        se::vm::AddInt(0, Inst);
        return;
    }

    se::hotwatch::TextureSourceKind kind = se::hotwatch::TextureSourceKind::None;
    std::string normRel;
    std::string rtCamId;
    std::string reason;
    if (!se::hotwatch::ValidateShaderTextureSource(sourceSpec, kind, normRel, rtCamId, &reason)) {
        se::log::Warn("hotwatch", "SE_SetShaderTexture rejected '%s': %s", sourceSpec, reason.c_str());
        se::vm::AddInt(0, Inst);
        return;
    }

    if (kind == se::hotwatch::TextureSourceKind::File) {
        std::filesystem::path absPath;
        if (!se::sfs::GlobalFs().ResolveReadableAsset(normRel, kSamplerImageExts, absPath, &reason)) {
            se::log::Warn("hotwatch", "SE_SetShaderTexture asset not found '%s': %s",
                          normRel.c_str(), reason.c_str());
            se::vm::AddInt(0, Inst);
            return;
        }
    }

    const bool ok = se::hotwatch::SetShaderTexture(shaderId, slot, sourceSpec, &reason);
    if (!ok) {
        se::log::Warn("hotwatch", "SE_SetShaderTexture failed shader='%s' slot=%d: %s",
                      shaderId, slot, reason.c_str());
    }
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_ClearShaderTexture() {
    if (se::vm::GetNumParam(Inst) < 2) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* shaderId = ReadStringArgSafe(Inst, 0u);
    const int slot = ReadIntArg(Inst, 1u, -1);
    const bool ok = (shaderId && *shaderId) && se::hotwatch::ClearShaderTexture(shaderId, slot);
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_WatchAsset() {
    SE_EnsureSandboxRootConfigured();
    SyncHotWatchEnabledFromDvar();

    const unsigned int argc = se::vm::GetNumParam(Inst);
    if (argc < 1) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* relPath = ReadStringArgSafe(Inst, 0u);
    if (!relPath || !*relPath) {
        se::vm::AddInt(0, Inst);
        return;
    }

    se::hotwatch::AssetKind kind = se::hotwatch::AssetKind::Auto;
    if (argc >= 2) {
        const char* kindStr = ReadStringArgSafe(Inst, 1u);
        if (kindStr && *kindStr && !se::hotwatch::ParseAssetKind(kindStr, kind)) {
            se::log::Warn("hotwatch", "SE_WatchAsset invalid kind '%s'", kindStr);
            se::vm::AddInt(0, Inst);
            return;
        }
    }

    std::string targetId;
    if (argc >= 3) {
        const char* tid = ReadStringArgSafe(Inst, 2u);
        if (tid) targetId = tid;
    }

    const std::vector<std::string>* allowedExts = &kWatchAllExts;
    if (kind == se::hotwatch::AssetKind::Shader) allowedExts = &kWatchShaderExts;
    else if (kind == se::hotwatch::AssetKind::Image) allowedExts = &kWatchImageExts;
    else if (kind == se::hotwatch::AssetKind::Audio) allowedExts = &kWatchAudioExts;

    std::filesystem::path absPath;
    std::string reason;
    if (!se::sfs::GlobalFs().ResolveReadableAsset(relPath, *allowedExts, absPath, &reason)) {
        se::log::Warn("hotwatch", "SE_WatchAsset rejected '%s': %s", relPath, reason.c_str());
        se::vm::AddInt(0, Inst);
        return;
    }

    const std::filesystem::path userdataRoot = se::sfs::GlobalFs().GetRoot();
    std::error_code ec;
    std::filesystem::path canonUserdata = std::filesystem::weakly_canonical(userdataRoot, ec);
    if (ec || canonUserdata.empty()) canonUserdata = userdataRoot.lexically_normal();

    std::filesystem::path watchRoot = canonUserdata;
    if (!PathStartsWithCaseInsensitive(absPath, canonUserdata)) {
        watchRoot = userdataRoot.parent_path();
    }

    const bool ok = se::hotwatch::WatchAsset(watchRoot, relPath, kind, targetId, &reason);
    if (!ok) {
        se::log::Warn("hotwatch", "SE_WatchAsset failed for '%s': %s", relPath, reason.c_str());
    } else {
        se::log::Info("hotwatch", "watching '%s' (kind=%s, target='%s', active=%d)",
                      relPath,
                      se::hotwatch::AssetKindName(kind == se::hotwatch::AssetKind::Auto
                          ? se::hotwatch::InferAssetKindFromPath(relPath) : kind),
                      targetId.c_str(),
                      se::hotwatch::IsActive() ? 1 : 0);
    }
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_UnwatchAsset() {
    if (se::vm::GetNumParam(Inst) < 1) {
        se::vm::AddInt(0, Inst);
        return;
    }
    const char* relPath = ReadStringArgSafe(Inst, 0u);
    const bool ok = (relPath && *relPath) && se::hotwatch::UnwatchAsset(relPath);
    se::vm::AddInt(ok ? 1 : 0, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetHotWatchStats() {
    SyncHotWatchEnabledFromDvar();
    const auto stats = se::hotwatch::GetStats();
    se::vm::MakeArray(Inst);
    se::vm::AddArrayKeyInt("enabled", stats.enabled ? 1 : 0, Inst);
    se::vm::AddArrayKeyInt("watches", static_cast<int>(stats.watches), Inst);
    se::vm::AddArrayKeyInt("reloads", static_cast<int>(stats.reloads), Inst);
    se::vm::AddArrayKeyInt("errors", static_cast<int>(stats.errors), Inst);
}

} // namespace

void SE_RegisterHotWatchDvars() {
    EnsureHotWatchDvar();
}

void SE_RegisterHotWatchBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };

    regBoth("se_setshadertexture",   (void*)&Builtin_SE_SetShaderTexture<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_SetShaderTexture<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_clearshadertexture", (void*)&Builtin_SE_ClearShaderTexture<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_ClearShaderTexture<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_watchasset",         (void*)&Builtin_SE_WatchAsset<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_WatchAsset<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_unwatchasset",       (void*)&Builtin_SE_UnwatchAsset<SCRIPTINSTANCE_SERVER>,       (void*)&Builtin_SE_UnwatchAsset<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_gethotwatchstats",   (void*)&Builtin_SE_GetHotWatchStats<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_GetHotWatchStats<SCRIPTINSTANCE_CLIENT>);

    se::script_reg::RegisterFeature("hlsl_custom_samplers");
    se::script_reg::RegisterFeature("asset_hotwatch");
}

void SE_HotWatchSetCallbacks(const SeHotWatchCallbacks& callbacks) {
    std::lock_guard<std::mutex> lock(g_cbMutex);
    g_callbacks = callbacks;
}

void SE_HotWatchTickOnRenderThread(IDirect3DDevice9* dev) {
    if (g_pendingTexPurge.load(std::memory_order_acquire)) {
        if (g_pendingTexPurge.exchange(false, std::memory_order_acq_rel)) {
            ReleaseAllSamplerTexturesOnRenderThread();
        }
    }

    if (dev) {
        std::lock_guard<std::mutex> lock(g_samplerCacheMutex);
        if (g_boundDevice != dev) {
            ReleaseAllSamplerTexturesLocked();
            g_boundDevice = dev;
        }
    }

    SyncHotWatchEnabledFromDvar();

    // Lock-free atomic fast-path skip when inactive (zero overhead on vanilla/legacy mods).
    if (!se::hotwatch::IsActive()) {
        return;
    }

    std::vector<se::hotwatch::DirtyAssetEvent> dirtyEvents;
    const std::size_t count = se::hotwatch::PollDirtyAssets(se::hotwatch::NowSteadyMs(), dirtyEvents);
    if (count == 0u) {
        return;
    }

    SeHotWatchCallbacks cbs{};
    {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        cbs = g_callbacks;
    }

    for (const auto& ev : dirtyEvents) {
        const std::string absStr = ev.abs_path.string();
        bool ok = false;
        switch (ev.kind) {
            case se::hotwatch::AssetKind::Shader:
                if (cbs.on_reload_shader) {
                    ok = cbs.on_reload_shader(ev.target_id.c_str(),
                                              ev.normalized_rel_path.c_str(),
                                              absStr.c_str());
                } else {
                    ok = DefaultReloadPostShader(ev);
                }
                break;

            case se::hotwatch::AssetKind::Image:
                InvalidateSamplerTextureOnRenderThread(ev.normalized_rel_path);
                if (cbs.on_reload_image) {
                    ok = cbs.on_reload_image(ev.target_id.c_str(),
                                             ev.normalized_rel_path.c_str(),
                                             absStr.c_str());
                } else {
                    ok = DefaultReloadImage(ev);
                }
                break;

            case se::hotwatch::AssetKind::Audio:
                if (cbs.on_reload_audio) {
                    ok = cbs.on_reload_audio(ev.target_id.c_str(),
                                             ev.normalized_rel_path.c_str(),
                                             absStr.c_str());
                } else {
                    ok = DefaultReloadAudio(ev);
                }
                break;

            case se::hotwatch::AssetKind::Auto:
            default:
                ok = false;
                break;
        }

        if (ok) {
            se::hotwatch::RecordReloadSuccess();
            se::log::Info("hotwatch", "hot-reloaded %s '%s' (target='%s', coalesced=%u)",
                          se::hotwatch::AssetKindName(ev.kind),
                          ev.normalized_rel_path.c_str(),
                          ev.target_id.c_str(),
                          ev.coalesced_count);
        } else {
            se::hotwatch::RecordReloadError();
            se::log::Warn("hotwatch", "hot-reload failed for %s '%s' (target='%s')",
                          se::hotwatch::AssetKindName(ev.kind),
                          ev.normalized_rel_path.c_str(),
                          ev.target_id.c_str());
        }
    }
}

void SE_HotWatchBindSamplers(IDirect3DDevice9* dev, const char* shaderId) {
    // Lock-free atomic fast-path skip when no custom shader textures are bound.
    if (!dev || !shaderId || !*shaderId || !se::hotwatch::HasAnyShaderTextures()) {
        return;
    }

    if (g_pendingTexPurge.load(std::memory_order_acquire)) {
        if (g_pendingTexPurge.exchange(false, std::memory_order_acq_rel)) {
            ReleaseAllSamplerTexturesOnRenderThread();
        }
    }

    const auto bindings = se::hotwatch::GetShaderTextures(shaderId);
    if (bindings.empty()) {
        return;
    }

    SeHotWatchResolveRtTexFn resolveRt = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        resolveRt = g_callbacks.resolve_rt_tex;
    }

    std::uint32_t boundMask = 0u;
    for (const auto& b : bindings) {
        if (b.slot < se::hotwatch::kMinShaderTextureSlot ||
            b.slot > se::hotwatch::kMaxShaderTextureSlot) {
            continue;
        }

        IDirect3DTexture9* tex = nullptr;
        if (b.kind == se::hotwatch::TextureSourceKind::RenderTarget) {
            if (resolveRt && !b.rt_cam_id.empty()) {
                tex = resolveRt(b.rt_cam_id.c_str());
            }
        } else if (b.kind == se::hotwatch::TextureSourceKind::File) {
            tex = GetOrCreateSamplerTextureOnRenderThread(dev, b);
        }

        const DWORD sampler = static_cast<DWORD>(b.slot);
        dev->SetTexture(sampler, tex);
        if (tex) {
            boundMask |= (1u << static_cast<unsigned int>(b.slot));
            dev->SetSamplerState(sampler, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(sampler, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            dev->SetSamplerState(sampler, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            dev->SetSamplerState(sampler, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            dev->SetSamplerState(sampler, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        }
    }
    if (boundMask != 0u) {
        g_boundSamplerSlotMask.fetch_or(boundMask, std::memory_order_acq_rel);
    }
}

void SE_HotWatchUnbindSamplers(IDirect3DDevice9* dev) {
    if (g_boundSamplerSlotMask.load(std::memory_order_acquire) == 0u) {
        return;
    }
    const std::uint32_t mask = g_boundSamplerSlotMask.exchange(0u, std::memory_order_acq_rel);
    if (!dev || mask == 0u) {
        return;
    }
    for (int slot = se::hotwatch::kMinShaderTextureSlot;
         slot <= se::hotwatch::kMaxShaderTextureSlot; ++slot) {
        if ((mask & (1u << static_cast<unsigned int>(slot))) != 0u) {
            dev->SetTexture(static_cast<DWORD>(slot), nullptr);
        }
    }
}

void SE_HotWatchOnDeviceLost() {
    g_pendingTexPurge.store(false, std::memory_order_release);
    g_boundSamplerSlotMask.store(0u, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_samplerCacheMutex);
    ReleaseAllSamplerTexturesLocked();
    g_boundDevice = nullptr;
}

void SE_HotWatchOnDeviceReset() {
    // Clear any failed-load negative cache entries so textures reload cleanly post-reset.
    ReleaseAllSamplerTexturesOnRenderThread();
}

void SE_HotWatchShutdown() {
    se::hotwatch::ResetAll();
    g_pendingTexPurge.store(true, std::memory_order_release);
}

void SE_ShutdownHotWatch(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER) return;
    SE_HotWatchShutdown();
}
