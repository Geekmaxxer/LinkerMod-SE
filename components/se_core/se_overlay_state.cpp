#include "se_overlay_state.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

namespace se::overlay {
namespace {

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

float Clamp01(float v) {
    return (v < 0.0f) ? 0.0f : ((v > 1.0f) ? 1.0f : v);
}

std::mutex g_camMutex;
CameraSnapshot g_camera{};

std::atomic<std::uint32_t> g_hiddenHudMask{kHudNone};

std::mutex g_stateMutex;
std::unordered_map<std::string, OverlayItem> g_overlays;
std::vector<WorldPrimitive> g_worldPrims;
std::unordered_map<int, EntityHighlight> g_entityHighlights;
std::vector<DynamicLightItem> g_dynamicLights;
std::unordered_map<int, std::string> g_unlimitedHudText;
std::unordered_map<std::string, PostShaderSpec> g_postShaders;
std::unordered_map<std::string, ImageSwapRequest> g_imageSwaps;

std::mutex g_shotMutex;
bool g_shotPending = false;
bool g_shotIncludePostShaders = false;
std::filesystem::path g_shotPath;
std::string g_shotStatus = "idle";

std::atomic<bool> g_hasRenderWork{false};
std::atomic<bool> g_hasEntityHighlights{false};
std::atomic<bool> g_hasDynamicLights{false};
std::atomic<std::uint32_t> g_postShaderPasses{0u};
std::atomic<std::uint32_t> g_overlayPasses{0u};
std::atomic<std::uint32_t> g_screenshotsSaved{0u};
std::atomic<std::uint32_t> g_deviceResets{0u};
std::atomic<std::uint32_t> g_outlineDraws{0u};
std::atomic<std::uint32_t> g_dynamicLightSubmits{0u};

void RefreshHasWorkLocked() {
    g_hasEntityHighlights.store(!g_entityHighlights.empty(), std::memory_order_release);
    g_hasDynamicLights.store(!g_dynamicLights.empty(), std::memory_order_release);
    bool any = false;
    if (!g_worldPrims.empty() || !g_entityHighlights.empty() || !g_unlimitedHudText.empty()) {
        any = true;
    }
    if (!any) {
        for (const auto& kv : g_overlays) {
            if (kv.second.visible) {
                any = true;
                break;
            }
        }
    }
    if (!any) {
        for (const auto& kv : g_postShaders) {
            if (kv.second.enabled) {
                any = true;
                break;
            }
        }
    }
    g_hasRenderWork.store(any, std::memory_order_release);
}

} // namespace

bool WorldToScreen(const CameraSnapshot& cam, const float worldPos[3],
                   float& outX, float& outY, float& outDist) {
    outX = 0.0f;
    outY = 0.0f;
    outDist = 0.0f;
    if (!cam.valid || !worldPos || cam.width == 0u || cam.height == 0u ||
        cam.tan_half_fov_x <= 1e-6f || cam.tan_half_fov_y <= 1e-6f) {
        return false;
    }

    const float dx = worldPos[0] - cam.vieworg[0];
    const float dy = worldPos[1] - cam.vieworg[1];
    const float dz = worldPos[2] - cam.vieworg[2];

    const float fwd = dx * cam.viewaxis[0][0] + dy * cam.viewaxis[0][1] + dz * cam.viewaxis[0][2];
    outDist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (fwd <= 0.001f) {
        return false;
    }

    // BO1 viewaxis[1] is LEFT, so RIGHT = -dot(delta, viewaxis[1])
    const float right = -(dx * cam.viewaxis[1][0] + dy * cam.viewaxis[1][1] + dz * cam.viewaxis[1][2]);
    const float up = dx * cam.viewaxis[2][0] + dy * cam.viewaxis[2][1] + dz * cam.viewaxis[2][2];

    const float ndcX = right / (fwd * cam.tan_half_fov_x);
    const float ndcY = up / (fwd * cam.tan_half_fov_y);

    outX = 0.5f * static_cast<float>(cam.width) * (1.0f + ndcX);
    outY = 0.5f * static_cast<float>(cam.height) * (1.0f - ndcY);
    return true;
}

void ProjectVirtual640x480(float x, float y, std::uint8_t /*alignOrg*/, std::uint8_t alignScreen,
                           float vpW, float vpH, float& outX, float& outY) {
    const float scaleX = vpW / 640.0f;
    const float scaleY = vpH / 480.0f;

    // BO1 alignScreen: low 3 bits = horzAlign, high 3 bits (>> 3) = vertAlign
    // horzAlign: 1=left, 2=center, 3=right, 4=fullscreen, 0=subleft
    // vertAlign: 1=top, 2=middle, 3=bottom, 4=fullscreen, 0=subtop
    const unsigned int horz = static_cast<unsigned int>(alignScreen & 0x07u);
    const unsigned int vert = static_cast<unsigned int>((alignScreen >> 3u) & 0x07u);

    switch (horz) {
    case 2u: // center
        outX = vpW * 0.5f + x * scaleX;
        break;
    case 3u: // right
        outX = vpW + x * scaleX;
        break;
    default:
        outX = x * scaleX;
        break;
    }

    switch (vert) {
    case 2u: // middle
        outY = vpH * 0.5f + y * scaleY;
        break;
    case 3u: // bottom
        outY = vpH + y * scaleY;
        break;
    default:
        outY = y * scaleY;
        break;
    }
}

void ComputeFlipbookUV(int cols, int rows, float fps, bool loop,
                       std::uint64_t startMs, std::uint64_t nowMs,
                       float& outU0, float& outV0, float& outU1, float& outV1) {
    const int safeCols = (cols > 0) ? cols : 1;
    const int safeRows = (rows > 0) ? rows : 1;
    const int totalFrames = safeCols * safeRows;

    int frameIdx = 0;
    if (fps > 0.0f && totalFrames > 1) {
        const std::uint64_t elapsedMs = (nowMs >= startMs) ? (nowMs - startMs) : 0u;
        const double raw = (static_cast<double>(elapsedMs) * static_cast<double>(fps)) / 1000.0;
        const auto rawFrame = static_cast<std::uint64_t>(raw >= 0.0 ? std::floor(raw) : 0.0);
        if (loop) {
            frameIdx = static_cast<int>(rawFrame % static_cast<std::uint64_t>(totalFrames));
        } else {
            const auto maxFrame = static_cast<std::uint64_t>(totalFrames - 1);
            frameIdx = static_cast<int>(rawFrame < maxFrame ? rawFrame : maxFrame);
        }
    }

    const int col = frameIdx % safeCols;
    const int row = frameIdx / safeCols;
    outU0 = static_cast<float>(col) / static_cast<float>(safeCols);
    outU1 = static_cast<float>(col + 1) / static_cast<float>(safeCols);
    outV0 = static_cast<float>(row) / static_cast<float>(safeRows);
    outV1 = static_cast<float>(row + 1) / static_cast<float>(safeRows);
}

std::uint32_t ParseHudComponent(std::string_view name) {
    const std::string low = ToLowerAscii(name);
    if (low == "all") return kHudAll;
    if (low == "crosshair") return kHudCrosshair;
    if (low == "ammo") return kHudAmmo;
    if (low == "weapon" || low == "weaponname") return kHudWeapon;
    if (low == "stance") return kHudStance;
    if (low == "compass" || low == "minimap") return kHudCompass;
    if (low == "health") return kHudHealth;
    if (low == "offhand" || low == "grenades") return kHudOffhand;
    if (low == "actionslot" || low == "dpad") return kHudActionSlot;
    if (low == "hint" || low == "cursorhint") return kHudHint;
    if (low == "damage") return kHudDamage;
    if (low == "hitmarker") return kHudHitmarker;
    if (low == "score") return kHudScore;
    if (low == "round") return kHudRound;
    return kHudNone;
}

bool IsOwnerDrawHiddenByMask(int ownerDraw, std::uint32_t mask) {
    if (mask == kHudNone) return false;
    if (mask == kHudAll) return true;

    switch (ownerDraw) {
    case 5:
    case 80:
    case 81:
    case 82:
    case 113:
        return (mask & kHudAmmo) != 0u;
    case 71:
    case 72:
        return (mask & kHudWeapon) != 0u;
    case 20:
        return (mask & kHudStance) != 0u;
    case 90:
        return (mask & kHudOffhand) != 0u;
    case 97:
    case 99:
    case 102:
        return (mask & kHudHint) != 0u;
    case 100:
        return (mask & kHudHealth) != 0u;
    case 105:
    case 106:
    case 107:
    case 108:
    case 130:
    case 132:
    case 166:
    case 167:
    case 168:
    case 169:
    case 290:
    case 291:
    case 292:
    case 293:
    case 294:
    case 295:
    case 296:
    case 297:
    case 392:
    case 393:
    case 394:
    case 395:
        return (mask & kHudActionSlot) != 0u;
    case 120:
    case 121:
    case 122:
    case 123:
    case 144:
    case 145:
    case 150:
    case 151:
    case 152:
    case 153:
    case 154:
    case 155:
    case 156:
    case 157:
    case 158:
    case 159:
    case 160:
    case 161:
    case 162:
    case 163:
    case 164:
    case 170:
    case 180:
    case 181:
    case 182:
    case 183:
    case 184:
    case 185:
    case 186:
    case 187:
    case 188:
        return (mask & kHudCompass) != 0u;
    case 288:
    case 354:
        return (mask & kHudScore) != 0u;
    case 311:
    case 356:
    case 364:
    case 365:
    case 366:
    case 367:
    case 368:
    case 370:
        return (mask & (kHudScore | kHudRound)) != 0u;
    default:
        return false;
    }
}

void UpdateCamera(const CameraSnapshot& cam) {
    std::lock_guard<std::mutex> lock(g_camMutex);
    g_camera = cam;
}

CameraSnapshot GetCamera() {
    std::lock_guard<std::mutex> lock(g_camMutex);
    return g_camera;
}

bool SetStockHudHidden(std::string_view component, bool hidden) {
    const std::uint32_t bits = ParseHudComponent(component);
    if (bits == kHudNone) return false;
    if (hidden) {
        g_hiddenHudMask.fetch_or(bits, std::memory_order_acq_rel);
    } else {
        g_hiddenHudMask.fetch_and(~bits, std::memory_order_acq_rel);
    }
    return true;
}

bool IsStockHudHidden(std::string_view component) {
    const std::uint32_t bits = ParseHudComponent(component);
    if (bits == kHudNone) return false;
    const std::uint32_t cur = g_hiddenHudMask.load(std::memory_order_acquire);
    return (cur & bits) == bits;
}

void ResetStockHud() {
    g_hiddenHudMask.store(kHudNone, std::memory_order_release);
}

std::uint32_t GetHiddenHudMask() {
    return g_hiddenHudMask.load(std::memory_order_acquire);
}

bool IsOwnerDrawHidden(int ownerDraw) {
    return IsOwnerDrawHiddenByMask(ownerDraw, GetHiddenHudMask());
}

bool UpsertRect(std::string_view id, float x, float y, float w, float h,
                const float color[4], int zOrder) {
    if (id.empty() || !color) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    std::string key(id);
    if (g_overlays.find(key) == g_overlays.end() && g_overlays.size() >= kMaxOverlays) {
        return false;
    }
    OverlayItem item{};
    item.id = key;
    item.kind = OverlayKind::Rect;
    item.x = x;
    item.y = y;
    item.w = w;
    item.h = h;
    for (int i = 0; i < 4; ++i) item.color[i] = Clamp01(color[i]);
    item.z_order = zOrder;
    item.visible = true;
    g_overlays[key] = std::move(item);
    RefreshHasWorkLocked();
    return true;
}

bool UpsertText(std::string_view id, std::string_view text, float x, float y,
                float fontScale, const float color[4], TextAlign align, int zOrder) {
    if (id.empty() || !color) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    std::string key(id);
    if (g_overlays.find(key) == g_overlays.end() && g_overlays.size() >= kMaxOverlays) {
        return false;
    }
    OverlayItem item{};
    item.id = key;
    item.kind = OverlayKind::Text;
    item.x = x;
    item.y = y;
    item.font_scale = std::max(0.25f, std::min(8.0f, fontScale));
    item.align = align;
    item.text.assign(text.substr(0u, kMaxUnlimitedHudText));
    for (int i = 0; i < 4; ++i) item.color[i] = Clamp01(color[i]);
    item.z_order = zOrder;
    item.visible = true;
    g_overlays[key] = std::move(item);
    RefreshHasWorkLocked();
    return true;
}

bool UpsertBar(std::string_view id, float x, float y, float w, float h,
               float progress, const float fgColor[4], const float bgColor[4], int zOrder) {
    if (id.empty() || !fgColor || !bgColor) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    std::string key(id);
    if (g_overlays.find(key) == g_overlays.end() && g_overlays.size() >= kMaxOverlays) {
        return false;
    }
    OverlayItem item{};
    item.id = key;
    item.kind = OverlayKind::Bar;
    item.x = x;
    item.y = y;
    item.w = w;
    item.h = h;
    item.progress = Clamp01(progress);
    for (int i = 0; i < 4; ++i) {
        item.color[i] = Clamp01(fgColor[i]);
        item.bg_color[i] = Clamp01(bgColor[i]);
    }
    item.z_order = zOrder;
    item.visible = true;
    g_overlays[key] = std::move(item);
    RefreshHasWorkLocked();
    return true;
}

bool UpsertImage(std::string_view id, const std::filesystem::path& absPath,
                 float x, float y, float w, float h, float alpha, int zOrder) {
    if (id.empty() || absPath.empty()) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    std::string key(id);
    if (g_overlays.find(key) == g_overlays.end() && g_overlays.size() >= kMaxOverlays) {
        return false;
    }
    OverlayItem item{};
    item.id = key;
    item.kind = OverlayKind::Image;
    item.x = x;
    item.y = y;
    item.w = w;
    item.h = h;
    item.color[0] = item.color[1] = item.color[2] = 1.0f;
    item.color[3] = Clamp01(alpha);
    item.image_abs_path = absPath;
    item.z_order = zOrder;
    item.visible = true;
    g_overlays[key] = std::move(item);
    RefreshHasWorkLocked();
    return true;
}

bool UpsertSprite(std::string_view id, const std::filesystem::path& absPath,
                  float x, float y, float w, float h, int cols, int rows,
                  float fps, bool loop, float alpha, int zOrder, std::uint64_t nowMs) {
    if (id.empty() || absPath.empty()) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    std::string key(id);
    if (g_overlays.find(key) == g_overlays.end() && g_overlays.size() >= kMaxOverlays) {
        return false;
    }
    OverlayItem item{};
    item.id = key;
    item.kind = OverlayKind::Sprite;
    item.x = x;
    item.y = y;
    item.w = w;
    item.h = h;
    item.color[0] = item.color[1] = item.color[2] = 1.0f;
    item.color[3] = Clamp01(alpha);
    item.image_abs_path = absPath;
    item.z_order = zOrder;
    item.visible = true;
    item.cols = (cols > 0) ? cols : 1;
    item.rows = (rows > 0) ? rows : 1;
    item.fps = (fps > 0.0f) ? fps : 0.0f;
    item.loop = loop;
    item.start_ms = nowMs;
    item.u0 = 0.0f;
    item.v0 = 0.0f;
    item.u1 = 1.0f;
    item.v1 = 1.0f;
    item.has_custom_uv = false;
    g_overlays[key] = std::move(item);
    RefreshHasWorkLocked();
    return true;
}

bool SetOverlayUV(std::string_view id, float u0, float v0, float u1, float v1) {
    if (id.empty()) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_overlays.find(std::string(id));
    if (it == g_overlays.end()) return false;
    it->second.u0 = Clamp01(u0);
    it->second.v0 = Clamp01(v0);
    it->second.u1 = Clamp01(u1);
    it->second.v1 = Clamp01(v1);
    it->second.has_custom_uv = true;
    return true;
}

bool SetOverlayVisible(std::string_view id, bool visible) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_overlays.find(std::string(id));
    if (it == g_overlays.end()) return false;
    it->second.visible = visible;
    RefreshHasWorkLocked();
    return true;
}

bool RemoveOverlay(std::string_view id) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    const bool erased = g_overlays.erase(std::string(id)) > 0u;
    if (erased) RefreshHasWorkLocked();
    return erased;
}

void ClearOverlays() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_overlays.clear();
    RefreshHasWorkLocked();
}

std::vector<OverlayItem> SnapshotOverlaysSorted() {
    std::vector<OverlayItem> out;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        out.reserve(g_overlays.size());
        for (const auto& kv : g_overlays) {
            if (kv.second.visible) {
                out.push_back(kv.second);
            }
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const OverlayItem& a, const OverlayItem& b) {
        if (a.z_order != b.z_order) return a.z_order < b.z_order;
        return a.id < b.id;
    });
    return out;
}

std::size_t OverlayCount() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    return g_overlays.size();
}

bool AddBeam(const float start[3], const float end[3], float width,
             const float color[4], std::uint64_t nowMs, std::uint32_t durationMs) {
    if (!start || !end || !color) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (g_worldPrims.size() >= kMaxWorldPrimitives) {
        g_worldPrims.erase(g_worldPrims.begin());
    }
    WorldPrimitive p{};
    p.kind = WorldPrimKind::Beam;
    std::memcpy(p.p0, start, sizeof(p.p0));
    std::memcpy(p.p1, end, sizeof(p.p1));
    p.width = std::max(1.0f, width);
    for (int i = 0; i < 4; ++i) p.color[i] = Clamp01(color[i]);
    p.expire_ms = nowMs + std::max<std::uint32_t>(16u, durationMs);
    g_worldPrims.push_back(std::move(p));
    RefreshHasWorkLocked();
    return true;
}

bool AddBillboard(const float pos[3], float w, float h, const float color[4],
                  std::string_view text, const std::filesystem::path& imageAbsPath,
                  std::uint64_t nowMs, std::uint32_t durationMs) {
    if (!pos || !color) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (g_worldPrims.size() >= kMaxWorldPrimitives) {
        g_worldPrims.erase(g_worldPrims.begin());
    }
    WorldPrimitive p{};
    p.kind = WorldPrimKind::Billboard;
    std::memcpy(p.p0, pos, sizeof(p.p0));
    p.width = std::max(1.0f, w);
    p.height = std::max(1.0f, h);
    for (int i = 0; i < 4; ++i) p.color[i] = Clamp01(color[i]);
    p.text.assign(text.substr(0u, 256u));
    p.image_abs_path = imageAbsPath;
    p.expire_ms = nowMs + std::max<std::uint32_t>(16u, durationMs);
    g_worldPrims.push_back(std::move(p));
    RefreshHasWorkLocked();
    return true;
}

bool AddBox3D(const float center[3], const float mins[3], const float maxs[3],
              const float color[4], std::uint64_t nowMs, std::uint32_t durationMs) {
    if (!center || !mins || !maxs || !color) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (g_worldPrims.size() >= kMaxWorldPrimitives) {
        g_worldPrims.erase(g_worldPrims.begin());
    }
    WorldPrimitive p{};
    p.kind = WorldPrimKind::Box3D;
    std::memcpy(p.p0, center, sizeof(p.p0));
    std::memcpy(p.p1, mins, sizeof(p.p1));
    std::memcpy(p.p2, maxs, sizeof(p.p2));
    for (int i = 0; i < 4; ++i) p.color[i] = Clamp01(color[i]);
    p.expire_ms = nowMs + std::max<std::uint32_t>(16u, durationMs);
    g_worldPrims.push_back(std::move(p));
    RefreshHasWorkLocked();
    return true;
}

std::vector<WorldPrimitive> PruneAndSnapshotWorldPrimitives(std::uint64_t nowMs) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_worldPrims.erase(
        std::remove_if(g_worldPrims.begin(), g_worldPrims.end(),
                       [nowMs](const WorldPrimitive& p) { return nowMs >= p.expire_ms; }),
        g_worldPrims.end());
    RefreshHasWorkLocked();
    return g_worldPrims;
}

void ClearWorldPrimitives() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_worldPrims.clear();
    RefreshHasWorkLocked();
}

bool SetEntityHighlight(int entNum, const float color[4], bool throughWalls, float width) {
    if (entNum < 0 || entNum >= 1536 || !color) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (g_entityHighlights.find(entNum) == g_entityHighlights.end() &&
        g_entityHighlights.size() >= kMaxEntityHighlights) {
        return false;
    }
    EntityHighlight h{};
    h.ent_num = entNum;
    for (int i = 0; i < 4; ++i) h.color[i] = Clamp01(color[i]);
    h.through_walls = throughWalls;
    h.width = std::isfinite(width) ? std::max(0.25f, std::min(4.0f, width)) : 1.0f;
    g_entityHighlights[entNum] = h;
    RefreshHasWorkLocked();
    return true;
}

bool ClearEntityHighlight(int entNum) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    const bool erased = g_entityHighlights.erase(entNum) > 0u;
    if (erased) RefreshHasWorkLocked();
    return erased;
}

void ClearAllEntityHighlights() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_entityHighlights.clear();
    RefreshHasWorkLocked();
}

bool HasEntityHighlights() {
    return g_hasEntityHighlights.load(std::memory_order_acquire);
}

bool TryGetEntityHighlight(int entNum, EntityHighlight& outHighlight) {
    if (!g_hasEntityHighlights.load(std::memory_order_acquire)) return false;
    if (entNum < 0 || entNum >= 1536) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_entityHighlights.find(entNum);
    if (it == g_entityHighlights.end()) return false;
    outHighlight = it->second;
    return true;
}

std::vector<EntityHighlight> SnapshotEntityHighlights() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    std::vector<EntityHighlight> out;
    out.reserve(g_entityHighlights.size());
    for (const auto& kv : g_entityHighlights) {
        out.push_back(kv.second);
    }
    return out;
}

bool AddDynamicLight(const float origin[3], const float rgb[3], float radius,
                     float intensity, std::uint64_t nowMs, std::uint32_t durationMs) {
    if (!origin || !rgb) return false;
    if (!std::isfinite(origin[0]) || !std::isfinite(origin[1]) || !std::isfinite(origin[2])) return false;
    if (!std::isfinite(rgb[0]) || !std::isfinite(rgb[1]) || !std::isfinite(rgb[2])) return false;
    if (!std::isfinite(radius) || radius <= 0.0f) return false;

    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_dynamicLights.erase(
        std::remove_if(g_dynamicLights.begin(), g_dynamicLights.end(),
                       [nowMs](const DynamicLightItem& l) { return nowMs >= l.expire_ms; }),
        g_dynamicLights.end());
    if (g_dynamicLights.size() >= kMaxDynamicLights) {
        g_dynamicLights.erase(g_dynamicLights.begin());
    }

    DynamicLightItem item{};
    std::memcpy(item.origin, origin, sizeof(item.origin));
    for (int i = 0; i < 3; ++i) item.rgb[i] = Clamp01(rgb[i]);
    item.radius = std::max(8.0f, std::min(1024.0f, radius));
    item.intensity = std::isfinite(intensity) ? std::max(0.05f, std::min(8.0f, intensity)) : 1.0f;
    const std::uint32_t clampedDur = std::max<std::uint32_t>(16u, std::min<std::uint32_t>(60000u, durationMs));
    item.expire_ms = nowMs + clampedDur;
    g_dynamicLights.push_back(item);
    RefreshHasWorkLocked();
    return true;
}

void ClearDynamicLights() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_dynamicLights.clear();
    RefreshHasWorkLocked();
}

bool HasDynamicLights() {
    return g_hasDynamicLights.load(std::memory_order_acquire);
}

std::vector<DynamicLightItem> PruneAndSnapshotDynamicLights(std::uint64_t nowMs) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_dynamicLights.erase(
        std::remove_if(g_dynamicLights.begin(), g_dynamicLights.end(),
                       [nowMs](const DynamicLightItem& l) { return nowMs >= l.expire_ms; }),
        g_dynamicLights.end());
    RefreshHasWorkLocked();
    return g_dynamicLights;
}

bool SetHudUnlimitedText(int elemIndex, std::string_view text) {
    if (elemIndex < 0 || static_cast<std::size_t>(elemIndex) >= kMaxHudElems) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_unlimitedHudText[elemIndex] = std::string(text.substr(0u, kMaxUnlimitedHudText));
    RefreshHasWorkLocked();
    return true;
}

bool ClearHudUnlimitedText(int elemIndex) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    const bool erased = g_unlimitedHudText.erase(elemIndex) > 0u;
    if (erased) RefreshHasWorkLocked();
    return erased;
}

void ClearAllHudUnlimitedText() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_unlimitedHudText.clear();
    RefreshHasWorkLocked();
}

std::vector<UnlimitedHudEntry> SnapshotHudUnlimitedText() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    std::vector<UnlimitedHudEntry> out;
    out.reserve(g_unlimitedHudText.size());
    for (const auto& kv : g_unlimitedHudText) {
        out.push_back(UnlimitedHudEntry{kv.first, kv.second});
    }
    return out;
}

bool RegisterPostShader(std::string_view name, std::string_view hlslSource,
                        std::string_view relPath, int passOrder) {
    if (name.empty() || hlslSource.empty()) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    const std::string key = ToLowerAscii(name);
    if (g_postShaders.find(key) == g_postShaders.end() && g_postShaders.size() >= kMaxPostShaders) {
        return false;
    }
    PostShaderSpec spec{};
    spec.name = key;
    spec.hlsl_source = std::string(hlslSource);
    spec.rel_path = std::string(relPath);
    spec.pass_order = passOrder;
    spec.enabled = false;
    spec.dirty = true;
    spec.compiled_ok = false;
    g_postShaders[key] = std::move(spec);
    RefreshHasWorkLocked();
    return true;
}

bool ReloadPostShaderSource(std::string_view name, std::string_view hlslSource) {
    if (name.empty() || hlslSource.empty()) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_postShaders.find(ToLowerAscii(name));
    if (it == g_postShaders.end()) return false;
    it->second.hlsl_source = std::string(hlslSource);
    it->second.dirty = true;
    RefreshHasWorkLocked();
    return true;
}

bool UnloadPostShader(std::string_view name) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    const bool erased = g_postShaders.erase(ToLowerAscii(name)) > 0u;
    if (erased) RefreshHasWorkLocked();
    return erased;
}

bool SetPostShaderEnabled(std::string_view name, bool enabled) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_postShaders.find(ToLowerAscii(name));
    if (it == g_postShaders.end()) return false;
    it->second.enabled = enabled;
    RefreshHasWorkLocked();
    return true;
}

bool SetPostShaderParam(std::string_view name, int slot, float x, float y, float z, float w) {
    if (slot < 1 || slot > 15) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_postShaders.find(ToLowerAscii(name));
    if (it == g_postShaders.end()) return false;
    it->second.params[static_cast<std::size_t>(slot)] = {x, y, z, w};
    return true;
}

void SetPostShaderCompileResult(std::string_view name, bool ok, std::string_view error) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_postShaders.find(ToLowerAscii(name));
    if (it == g_postShaders.end()) return;
    it->second.dirty = false;
    it->second.compiled_ok = ok;
    it->second.compile_error = std::string(error);
}

std::string GetPostShaderError(std::string_view name) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_postShaders.find(ToLowerAscii(name));
    if (it == g_postShaders.end()) return "not_found";
    return it->second.compile_error;
}

std::vector<PostShaderSpec> SnapshotPostShaders() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    std::vector<PostShaderSpec> out;
    out.reserve(g_postShaders.size());
    for (const auto& kv : g_postShaders) {
        out.push_back(kv.second);
    }
    std::sort(out.begin(), out.end(), [](const PostShaderSpec& a, const PostShaderSpec& b) {
        if (a.pass_order != b.pass_order) return a.pass_order < b.pass_order;
        return a.name < b.name;
    });
    return out;
}

void MarkAllPostShadersDirty() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    for (auto& kv : g_postShaders) {
        kv.second.dirty = true;
    }
}

void ClearPostShaders() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_postShaders.clear();
    RefreshHasWorkLocked();
}

std::size_t ActivePostShaderCount() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    std::size_t n = 0u;
    for (const auto& kv : g_postShaders) {
        if (kv.second.enabled) ++n;
    }
    return n;
}

bool RequestImageSwap(std::string_view assetName, std::vector<std::uint8_t> fileBytes,
                      std::string_view relPath) {
    if (assetName.empty() || fileBytes.empty()) return false;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    const std::string key = ToLowerAscii(assetName);
    if (g_imageSwaps.find(key) == g_imageSwaps.end() && g_imageSwaps.size() >= kMaxImageSwaps) {
        return false;
    }
    ImageSwapRequest req{};
    req.asset_name_lower = key;
    req.rel_path = std::string(relPath);
    req.file_bytes = std::move(fileBytes);
    req.unload_requested = false;
    req.dirty = true;
    g_imageSwaps[key] = std::move(req);
    return true;
}

bool RequestImageUnload(std::string_view assetName) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_imageSwaps.find(ToLowerAscii(assetName));
    if (it == g_imageSwaps.end()) return false;
    it->second.unload_requested = true;
    it->second.dirty = true;
    return true;
}

void RequestUnloadAllImages() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    for (auto& kv : g_imageSwaps) {
        kv.second.unload_requested = true;
        kv.second.dirty = true;
    }
}

bool IsImageSwapped(std::string_view assetName) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_imageSwaps.find(ToLowerAscii(assetName));
    return it != g_imageSwaps.end() && !it->second.unload_requested;
}

std::vector<ImageSwapRequest> SnapshotImageSwapRequests() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    std::vector<ImageSwapRequest> out;
    out.reserve(g_imageSwaps.size());
    for (const auto& kv : g_imageSwaps) {
        if (kv.second.dirty) {
            out.push_back(kv.second);
        }
    }
    return out;
}

void MarkImageSwapProcessed(std::string_view assetName, bool removed) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    const std::string key = ToLowerAscii(assetName);
    auto it = g_imageSwaps.find(key);
    if (it == g_imageSwaps.end()) return;
    if (removed) {
        g_imageSwaps.erase(it);
    } else {
        it->second.dirty = false;
    }
}

std::size_t SwappedImageCount() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    std::size_t n = 0u;
    for (const auto& kv : g_imageSwaps) {
        if (!kv.second.unload_requested) ++n;
    }
    return n;
}

bool RequestScreenshot(const std::filesystem::path& absPath, bool includePostShaders) {
    if (absPath.empty()) return false;
    std::lock_guard<std::mutex> lock(g_shotMutex);
    g_shotPath = absPath;
    g_shotIncludePostShaders = includePostShaders;
    g_shotPending = true;
    g_shotStatus = "pending";
    return true;
}

bool TakePendingScreenshot(std::filesystem::path& outAbsPath) {
    std::lock_guard<std::mutex> lock(g_shotMutex);
    if (!g_shotPending) return false;
    outAbsPath = g_shotPath;
    g_shotPending = false;
    return true;
}

bool TakePendingScreenshotForStage(bool postShaderStage, std::filesystem::path& outAbsPath) {
    std::lock_guard<std::mutex> lock(g_shotMutex);
    if (!g_shotPending || g_shotIncludePostShaders != postShaderStage) return false;
    outAbsPath = g_shotPath;
    g_shotPending = false;
    return true;
}

bool HasPendingPostShaderScreenshot() {
    std::lock_guard<std::mutex> lock(g_shotMutex);
    return g_shotPending && g_shotIncludePostShaders;
}

void CompleteScreenshot(bool ok, std::string_view status) {
    {
        std::lock_guard<std::mutex> lock(g_shotMutex);
        g_shotStatus = status.empty() ? (ok ? "ok" : "error") : std::string(status);
    }
    if (ok) {
        g_screenshotsSaved.fetch_add(1u, std::memory_order_relaxed);
    }
}

std::string GetScreenshotStatus() {
    std::lock_guard<std::mutex> lock(g_shotMutex);
    return g_shotStatus;
}

void RecordPostShaderPass() {
    g_postShaderPasses.fetch_add(1u, std::memory_order_relaxed);
}

void RecordOverlayPass() {
    g_overlayPasses.fetch_add(1u, std::memory_order_relaxed);
}

void RecordDeviceReset() {
    g_deviceResets.fetch_add(1u, std::memory_order_relaxed);
}

void RecordOutlineDraw() {
    g_outlineDraws.fetch_add(1u, std::memory_order_relaxed);
}

void RecordDynamicLightSubmit() {
    g_dynamicLightSubmits.fetch_add(1u, std::memory_order_relaxed);
}

std::uint32_t GetPostShaderPassCount() {
    return g_postShaderPasses.load(std::memory_order_relaxed);
}

std::uint32_t GetOverlayPassCount() {
    return g_overlayPasses.load(std::memory_order_relaxed);
}

std::uint32_t GetScreenshotsSavedCount() {
    return g_screenshotsSaved.load(std::memory_order_relaxed);
}

std::uint32_t GetDeviceResetCount() {
    return g_deviceResets.load(std::memory_order_relaxed);
}

std::uint32_t GetOutlineDrawCount() {
    return g_outlineDraws.load(std::memory_order_relaxed);
}

std::uint32_t GetDynamicLightCount() {
    return g_dynamicLightSubmits.load(std::memory_order_relaxed);
}

bool HasAnyRenderWork() {
    return g_hasRenderWork.load(std::memory_order_acquire);
}

void ResetForMapShutdown() {
    g_hiddenHudMask.store(kHudNone, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_overlays.clear();
        g_worldPrims.clear();
        g_entityHighlights.clear();
        g_dynamicLights.clear();
        g_unlimitedHudText.clear();
        g_postShaders.clear();
        for (auto& kv : g_imageSwaps) {
            kv.second.unload_requested = true;
            kv.second.dirty = true;
        }
        g_hasEntityHighlights.store(false, std::memory_order_release);
        g_hasDynamicLights.store(false, std::memory_order_release);
        g_hasRenderWork.store(false, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(g_shotMutex);
        g_shotPending = false;
        g_shotIncludePostShaders = false;
        g_shotPath.clear();
        g_shotStatus = "idle";
    }
    g_deviceResets.store(0u, std::memory_order_relaxed);
    g_outlineDraws.store(0u, std::memory_order_relaxed);
    g_dynamicLightSubmits.store(0u, std::memory_order_relaxed);
}

} // namespace se::overlay
