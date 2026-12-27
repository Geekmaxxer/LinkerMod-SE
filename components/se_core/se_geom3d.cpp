#include "se_geom3d.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace se::geom3d {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kDegToRad = kPi / 180.0f;

float ClampF(float v, float lo, float hi) noexcept {
    if (!std::isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

float LerpF(float a, float b, float t) noexcept {
    return a + (b - a) * t;
}

void LerpVec3(const float a[3], const float b[3], float t, float out[3]) noexcept {
    out[0] = LerpF(a[0], b[0], t);
    out[1] = LerpF(a[1], b[1], t);
    out[2] = LerpF(a[2], b[2], t);
}

bool IsFiniteVec3(const float v[3]) noexcept {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

bool NormalizeVec3(const float in[3], float out[3]) noexcept {
    if (!IsFiniteVec3(in)) {
        out[0] = 0.0f;
        out[1] = 0.0f;
        out[2] = 1.0f;
        return false;
    }
    const float lenSq = in[0] * in[0] + in[1] * in[1] + in[2] * in[2];
    if (!std::isfinite(lenSq) || lenSq <= 1e-10f) {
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

void CrossVec3(const float a[3], const float b[3], float out[3]) noexcept {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

std::string ToLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

std::mutex g_mutex;

std::vector<SpotLightItem> g_spotLights;
int g_nextSpotId = 1;

FogLerpState g_fog{};
SunLerpState g_sun{};
FilmTweakLerpState g_film{};

std::vector<Geom3DItem> g_geomItems;
int g_nextGeomId = 1;

std::unordered_map<std::string, AnimatedImageItem> g_animImages;

std::atomic<bool> g_hasSpotLights{false};
std::atomic<bool> g_hasAtmosphere{false};
std::atomic<bool> g_hasGeom3D{false};
std::atomic<bool> g_hasAnimImages{false};
std::atomic<bool> g_hasAnyActive{false};

void RefreshAtomicsLocked() noexcept {
    const bool hasSpots = !g_spotLights.empty();
    const bool hasAtmo = g_fog.active || g_sun.active || g_film.active;
    const bool hasGeom = !g_geomItems.empty();
    const bool hasAnim = !g_animImages.empty();

    g_hasSpotLights.store(hasSpots, std::memory_order_release);
    g_hasAtmosphere.store(hasAtmo, std::memory_order_release);
    g_hasGeom3D.store(hasGeom, std::memory_order_release);
    g_hasAnimImages.store(hasAnim, std::memory_order_release);
    g_hasAnyActive.store(hasSpots || hasAtmo || hasGeom || hasAnim, std::memory_order_release);
}

void PushQuad(std::vector<Vertex3D>& outTris,
              const float p0[3], const float p1[3],
              const float p2[3], const float p3[3],
              std::uint32_t col) {
    outTris.push_back(Vertex3D{p0[0], p0[1], p0[2], col});
    outTris.push_back(Vertex3D{p1[0], p1[1], p1[2], col});
    outTris.push_back(Vertex3D{p2[0], p2[1], p2[2], col});

    outTris.push_back(Vertex3D{p0[0], p0[1], p0[2], col});
    outTris.push_back(Vertex3D{p2[0], p2[1], p2[2], col});
    outTris.push_back(Vertex3D{p3[0], p3[1], p3[2], col});
}

} // namespace

// =========================================================================
// 1. Light Curve Math
// =========================================================================

LightCurve ParseLightCurve(std::string_view name) noexcept {
    if (name.empty()) return LightCurve::None;
    const std::string low = ToLowerAscii(name);
    if (low == "flicker") return LightCurve::Flicker;
    if (low == "pulse") return LightCurve::Pulse;
    if (low == "strobe") return LightCurve::Strobe;
    if (low == "fadeout" || low == "fade_out" || low == "fade") return LightCurve::FadeOut;
    return LightCurve::None;
}

const char* LightCurveToString(LightCurve curve) noexcept {
    switch (curve) {
    case LightCurve::Flicker: return "flicker";
    case LightCurve::Pulse:   return "pulse";
    case LightCurve::Strobe:  return "strobe";
    case LightCurve::FadeOut: return "fadeout";
    case LightCurve::None:
    default:                  return "none";
    }
}

float EvaluateLightCurve(LightCurve curve, float elapsedSec,
                         float durationSec, float freqHz) noexcept {
    const float t = (std::isfinite(elapsedSec) && elapsedSec > 0.0f) ? elapsedSec : 0.0f;
    const float f = (std::isfinite(freqHz) && freqHz > 0.0f) ? freqHz : 1.0f;

    switch (curve) {
    case LightCurve::None:
        return 1.0f;

    case LightCurve::Flicker: {
        // Multi-harmonic deterministic flicker in [0.15..1.0]
        const float w = kTwoPi * f * t;
        const float raw = 0.60f
            + 0.22f * std::sin(w)
            + 0.14f * std::sin(w * 2.73f + 1.13f)
            + 0.10f * std::cos(w * 5.31f + 0.47f);
        return ClampF(raw, 0.15f, 1.0f);
    }

    case LightCurve::Pulse: {
        const float raw = 0.5f + 0.5f * std::sin(kTwoPi * f * t);
        return ClampF(raw, 0.0f, 1.0f);
    }

    case LightCurve::Strobe: {
        const float phase = std::fmod(t * f, 1.0f);
        return (phase < 0.5f) ? 1.0f : 0.0f;
    }

    case LightCurve::FadeOut: {
        if (std::isfinite(durationSec) && durationSec > 1e-5f) {
            return ClampF(1.0f - (t / durationSec), 0.0f, 1.0f);
        }
        return ClampF(std::exp(-t * f), 0.0f, 1.0f);
    }
    }
    return 1.0f;
}

// =========================================================================
// 2. Pure 3D Geometry Vertex Generation & Projection Math
// =========================================================================

std::uint32_t PackColorARGB(const float rgb[3], float alpha) noexcept {
    auto toByte = [](float v) noexcept -> std::uint32_t {
        const float c = ClampF(v, 0.0f, 1.0f);
        return static_cast<std::uint32_t>(c * 255.0f + 0.5f) & 0xFFu;
    };
    const std::uint32_t a = toByte(alpha);
    const std::uint32_t r = rgb ? toByte(rgb[0]) : 255u;
    const std::uint32_t g = rgb ? toByte(rgb[1]) : 255u;
    const std::uint32_t b = rgb ? toByte(rgb[2]) : 255u;
    return (a << 24u) | (r << 16u) | (g << 8u) | b;
}

void BuildOrthonormalBasis(const float normal[3],
                           float outTangent[3],
                           float outBitangent[3]) noexcept {
    float n[3]{0.0f, 0.0f, 1.0f};
    NormalizeVec3(normal, n);

    float upRef[3]{0.0f, 0.0f, 1.0f};
    if (std::fabs(n[2]) >= 0.9f) {
        upRef[0] = 1.0f;
        upRef[1] = 0.0f;
        upRef[2] = 0.0f;
    }

    float t[3]{};
    CrossVec3(upRef, n, t);
    NormalizeVec3(t, outTangent);

    float b[3]{};
    CrossVec3(n, outTangent, b);
    NormalizeVec3(b, outBitangent);
}

void GenerateArcTriangles(const Geom3DItem& item, std::vector<Vertex3D>& outTris) {
    if (item.kind != Geom3DKind::Arc || item.radius <= 0.0f) return;
    const int segs = (std::max)(1, (std::min)(128, item.segments));
    const float halfW = (std::max)(0.25f, item.width * 0.5f);
    const float rIn = (std::max)(0.0f, item.radius - halfW);
    const float rOut = item.radius + halfW;

    float tangent[3]{}, bitangent[3]{};
    BuildOrthonormalBasis(item.axis, tangent, bitangent);

    const float startRad = item.startDeg * kDegToRad;
    const float endRad = item.endDeg * kDegToRad;
    const std::uint32_t col = PackColorARGB(item.rgb, item.alpha);

    outTris.reserve(outTris.size() + static_cast<std::size_t>(segs) * 6u);

    for (int i = 0; i < segs; ++i) {
        const float f0 = static_cast<float>(i) / static_cast<float>(segs);
        const float f1 = static_cast<float>(i + 1) / static_cast<float>(segs);
        const float a0 = LerpF(startRad, endRad, f0);
        const float a1 = LerpF(startRad, endRad, f1);

        const float c0 = std::cos(a0), s0 = std::sin(a0);
        const float c1 = std::cos(a1), s1 = std::sin(a1);

        const float dir0[3] = {
            tangent[0] * c0 + bitangent[0] * s0,
            tangent[1] * c0 + bitangent[1] * s0,
            tangent[2] * c0 + bitangent[2] * s0
        };
        const float dir1[3] = {
            tangent[0] * c1 + bitangent[0] * s1,
            tangent[1] * c1 + bitangent[1] * s1,
            tangent[2] * c1 + bitangent[2] * s1
        };

        const float p0[3] = {item.origin[0] + dir0[0] * rIn,  item.origin[1] + dir0[1] * rIn,  item.origin[2] + dir0[2] * rIn};
        const float p1[3] = {item.origin[0] + dir0[0] * rOut, item.origin[1] + dir0[1] * rOut, item.origin[2] + dir0[2] * rOut};
        const float p2[3] = {item.origin[0] + dir1[0] * rOut, item.origin[1] + dir1[1] * rOut, item.origin[2] + dir1[2] * rOut};
        const float p3[3] = {item.origin[0] + dir1[0] * rIn,  item.origin[1] + dir1[1] * rIn,  item.origin[2] + dir1[2] * rIn};
        PushQuad(outTris, p0, p1, p2, p3, col);
    }
}

void GenerateRibbonTriangles(const Geom3DItem& item, const float cameraPos[3],
                             std::vector<Vertex3D>& outTris) {
    if (item.kind != Geom3DKind::Ribbon || item.points.size() < 2u) return;
    const float halfW = (std::max)(0.25f, item.width * 0.5f);
    const std::uint32_t col = PackColorARGB(item.rgb, item.alpha);
    const std::size_t n = item.points.size();
    outTris.reserve(outTris.size() + (n - 1u) * 6u);

    auto computeSide = [&](std::size_t idx, float outSide[3]) {
        float segDir[3]{0.0f, 0.0f, 0.0f};
        if (idx == 0u) {
            segDir[0] = item.points[1][0] - item.points[0][0];
            segDir[1] = item.points[1][1] - item.points[0][1];
            segDir[2] = item.points[1][2] - item.points[0][2];
        } else if (idx + 1u == n) {
            segDir[0] = item.points[n - 1u][0] - item.points[n - 2u][0];
            segDir[1] = item.points[n - 1u][1] - item.points[n - 2u][1];
            segDir[2] = item.points[n - 1u][2] - item.points[n - 2u][2];
        } else {
            segDir[0] = item.points[idx + 1u][0] - item.points[idx - 1u][0];
            segDir[1] = item.points[idx + 1u][1] - item.points[idx - 1u][1];
            segDir[2] = item.points[idx + 1u][2] - item.points[idx - 1u][2];
        }
        float fwd[3]{};
        if (!NormalizeVec3(segDir, fwd)) {
            fwd[0] = 1.0f; fwd[1] = 0.0f; fwd[2] = 0.0f;
        }

        float viewVec[3]{0.0f, 0.0f, 1.0f};
        if (cameraPos && IsFiniteVec3(cameraPos)) {
            const float toCam[3] = {
                cameraPos[0] - item.points[idx][0],
                cameraPos[1] - item.points[idx][1],
                cameraPos[2] - item.points[idx][2]
            };
            NormalizeVec3(toCam, viewVec);
        }

        float side[3]{};
        CrossVec3(fwd, viewVec, side);
        if (!NormalizeVec3(side, outSide)) {
            float dummyB[3]{};
            BuildOrthonormalBasis(fwd, outSide, dummyB);
        }
    };

    for (std::size_t i = 0u; i + 1u < n; ++i) {
        float s0[3]{}, s1[3]{};
        computeSide(i, s0);
        computeSide(i + 1u, s1);

        const auto& a = item.points[i];
        const auto& b = item.points[i + 1u];

        const float p0[3] = {a[0] - s0[0] * halfW, a[1] - s0[1] * halfW, a[2] - s0[2] * halfW};
        const float p1[3] = {a[0] + s0[0] * halfW, a[1] + s0[1] * halfW, a[2] + s0[2] * halfW};
        const float p2[3] = {b[0] + s1[0] * halfW, b[1] + s1[1] * halfW, b[2] + s1[2] * halfW};
        const float p3[3] = {b[0] - s1[0] * halfW, b[1] - s1[1] * halfW, b[2] - s1[2] * halfW};
        PushQuad(outTris, p0, p1, p2, p3, col);
    }
}

void GenerateRingTriangles(const Geom3DItem& item, std::vector<Vertex3D>& outTris) {
    if (item.kind != Geom3DKind::Ring || item.radius <= 0.0f) return;
    const int segs = (std::max)(3, (std::min)(128, item.segments));
    const float rOut = item.radius;
    const float rIn = ClampF(item.innerRadius, 0.0f, rOut);

    float tangent[3]{}, bitangent[3]{};
    BuildOrthonormalBasis(item.axis, tangent, bitangent);
    const std::uint32_t col = PackColorARGB(item.rgb, item.alpha);

    outTris.reserve(outTris.size() + static_cast<std::size_t>(segs) * 6u);

    for (int i = 0; i < segs; ++i) {
        const float a0 = (static_cast<float>(i) / static_cast<float>(segs)) * kTwoPi;
        const float a1 = (static_cast<float>(i + 1) / static_cast<float>(segs)) * kTwoPi;

        const float c0 = std::cos(a0), s0 = std::sin(a0);
        const float c1 = std::cos(a1), s1 = std::sin(a1);

        const float dir0[3] = {
            tangent[0] * c0 + bitangent[0] * s0,
            tangent[1] * c0 + bitangent[1] * s0,
            tangent[2] * c0 + bitangent[2] * s0
        };
        const float dir1[3] = {
            tangent[0] * c1 + bitangent[0] * s1,
            tangent[1] * c1 + bitangent[1] * s1,
            tangent[2] * c1 + bitangent[2] * s1
        };

        const float p0[3] = {item.origin[0] + dir0[0] * rIn,  item.origin[1] + dir0[1] * rIn,  item.origin[2] + dir0[2] * rIn};
        const float p1[3] = {item.origin[0] + dir0[0] * rOut, item.origin[1] + dir0[1] * rOut, item.origin[2] + dir0[2] * rOut};
        const float p2[3] = {item.origin[0] + dir1[0] * rOut, item.origin[1] + dir1[1] * rOut, item.origin[2] + dir1[2] * rOut};
        const float p3[3] = {item.origin[0] + dir1[0] * rIn,  item.origin[1] + dir1[1] * rIn,  item.origin[2] + dir1[2] * rIn};
        PushQuad(outTris, p0, p1, p2, p3, col);
    }
}

void GenerateDecalTriangles(const Geom3DItem& item, std::vector<Vertex3D>& outTris) {
    if (item.kind != Geom3DKind::Decal || item.radius <= 0.0f) return;
    const float halfS = item.radius * 0.5f;

    float normal[3]{};
    NormalizeVec3(item.axis, normal);

    float tangent[3]{}, bitangent[3]{};
    BuildOrthonormalBasis(normal, tangent, bitangent);

    const float rad = item.startDeg * kDegToRad;
    const float c = std::cos(rad), s = std::sin(rad);

    const float u[3] = {
        (tangent[0] * c + bitangent[0] * s) * halfS,
        (tangent[1] * c + bitangent[1] * s) * halfS,
        (tangent[2] * c + bitangent[2] * s) * halfS
    };
    const float v[3] = {
        (-tangent[0] * s + bitangent[0] * c) * halfS,
        (-tangent[1] * s + bitangent[1] * c) * halfS,
        (-tangent[2] * s + bitangent[2] * c) * halfS
    };

    // Slight lift along normal to reduce Z-fighting on planar surfaces
    constexpr float kLift = 0.25f;
    const float center[3] = {
        item.origin[0] + normal[0] * kLift,
        item.origin[1] + normal[1] * kLift,
        item.origin[2] + normal[2] * kLift
    };

    const float p0[3] = {center[0] - u[0] - v[0], center[1] - u[1] - v[1], center[2] - u[2] - v[2]};
    const float p1[3] = {center[0] + u[0] - v[0], center[1] + u[1] - v[1], center[2] + u[2] - v[2]};
    const float p2[3] = {center[0] + u[0] + v[0], center[1] + u[1] + v[1], center[2] + u[2] + v[2]};
    const float p3[3] = {center[0] - u[0] + v[0], center[1] - u[1] + v[1], center[2] - u[2] + v[2]};

    PushQuad(outTris, p0, p1, p2, p3, PackColorARGB(item.rgb, item.alpha));
}

bool ProjectWorldToNdc(const float worldPos[3], const float viewProj[16],
                       float& outNdcX, float& outNdcY, float& outNdcZ) noexcept {
    if (!worldPos || !viewProj || !IsFiniteVec3(worldPos)) return false;

    // Row-vector convention matching D3D9 (v * M)
    const float x = worldPos[0];
    const float y = worldPos[1];
    const float z = worldPos[2];

    const float cx = x * viewProj[0] + y * viewProj[4] + z * viewProj[8]  + viewProj[12];
    const float cy = x * viewProj[1] + y * viewProj[5] + z * viewProj[9]  + viewProj[13];
    const float cz = x * viewProj[2] + y * viewProj[6] + z * viewProj[10] + viewProj[14];
    const float cw = x * viewProj[3] + y * viewProj[7] + z * viewProj[11] + viewProj[15];

    if (!std::isfinite(cw) || cw <= 1e-5f) return false;
    const float invW = 1.0f / cw;
    outNdcX = cx * invW;
    outNdcY = cy * invW;
    outNdcZ = cz * invW;
    return std::isfinite(outNdcX) && std::isfinite(outNdcY) && std::isfinite(outNdcZ);
}

// =========================================================================
// 3. Lock-Free Fast-Path Queries
// =========================================================================

bool HasAnyActiveItems() noexcept {
    return g_hasAnyActive.load(std::memory_order_acquire);
}

bool HasActiveSpotLights() noexcept {
    return g_hasSpotLights.load(std::memory_order_acquire);
}

bool HasActiveAtmosphereLerps() noexcept {
    return g_hasAtmosphere.load(std::memory_order_acquire);
}

bool HasActiveGeom3D() noexcept {
    return g_hasGeom3D.load(std::memory_order_acquire);
}

bool HasActiveAnimatedImages() noexcept {
    return g_hasAnimImages.load(std::memory_order_acquire);
}

// =========================================================================
// 4. Unified Frame Tick & Complete Map-Shutdown Reset
// =========================================================================

void Tick(float dtSec) {
    if (!HasAnyActiveItems()) return;
    if (!std::isfinite(dtSec) || dtSec <= 0.0f) return;

    std::lock_guard<std::mutex> lock(g_mutex);

    // 1. Spotlights: advance elapsed time, expire TTLs, evaluate light curves
    if (!g_spotLights.empty()) {
        for (auto it = g_spotLights.begin(); it != g_spotLights.end(); ) {
            it->elapsedSec += dtSec;
            if (it->durationMs > 0u &&
                it->elapsedSec * 1000.0f >= static_cast<float>(it->durationMs)) {
                it = g_spotLights.erase(it);
                continue;
            }
            const float durSec = static_cast<float>(it->durationMs) * 0.001f;
            it->currentMultiplier = EvaluateLightCurve(it->curve, it->elapsedSec, durSec, it->curveFreqHz);
            ++it;
        }
    }

    // 2. Smooth Fog Lerp
    if (g_fog.active && g_fog.transitioning) {
        g_fog.elapsedMs += dtSec * 1000.0f;
        const float t = (g_fog.durationMs > 0u)
            ? ClampF(g_fog.elapsedMs / static_cast<float>(g_fog.durationMs), 0.0f, 1.0f)
            : 1.0f;
        g_fog.curStartDist = LerpF(g_fog.fromStartDist, g_fog.targetStartDist, t);
        g_fog.curHalfDist = LerpF(g_fog.fromHalfDist, g_fog.targetHalfDist, t);
        LerpVec3(g_fog.fromRgb, g_fog.targetRgb, t, g_fog.curRgb);
        g_fog.curMaxOpacity = LerpF(g_fog.fromMaxOpacity, g_fog.targetMaxOpacity, t);
        g_fog.dirty = true;
        if (t >= 1.0f) {
            g_fog.transitioning = false;
        }
    }

    // 3. Smooth Sun Lerp
    if (g_sun.active && g_sun.transitioning) {
        g_sun.elapsedMs += dtSec * 1000.0f;
        const float t = (g_sun.durationMs > 0u)
            ? ClampF(g_sun.elapsedMs / static_cast<float>(g_sun.durationMs), 0.0f, 1.0f)
            : 1.0f;
        LerpVec3(g_sun.fromColorRgb, g_sun.targetColorRgb, t, g_sun.curColorRgb);
        float rawDir[3]{};
        LerpVec3(g_sun.fromDir, g_sun.targetDir, t, rawDir);
        if (!NormalizeVec3(rawDir, g_sun.curDir)) {
            g_sun.curDir[0] = g_sun.targetDir[0];
            g_sun.curDir[1] = g_sun.targetDir[1];
            g_sun.curDir[2] = g_sun.targetDir[2];
        }
        g_sun.curIntensity = LerpF(g_sun.fromIntensity, g_sun.targetIntensity, t);
        g_sun.dirty = true;
        if (t >= 1.0f) {
            g_sun.transitioning = false;
        }
    }

    // 4. Smooth T5 3-Band Film Tweak Lerp
    if (g_film.active && g_film.transitioning) {
        g_film.elapsedMs += dtSec * 1000.0f;
        const float t = (g_film.durationMs > 0u)
            ? ClampF(g_film.elapsedMs / static_cast<float>(g_film.durationMs), 0.0f, 1.0f)
            : 1.0f;
        LerpVec3(g_film.fromContrast,   g_film.targetContrast,   t, g_film.curContrast);
        LerpVec3(g_film.fromSaturation, g_film.targetSaturation, t, g_film.curSaturation);
        LerpVec3(g_film.fromDarkTint,   g_film.targetDarkTint,   t, g_film.curDarkTint);
        LerpVec3(g_film.fromMidTint,    g_film.targetMidTint,    t, g_film.curMidTint);
        LerpVec3(g_film.fromLightTint,  g_film.targetLightTint,  t, g_film.curLightTint);
        LerpVec3(g_film.fromBleach,     g_film.targetBleach,     t, g_film.curBleach);
        g_film.dirty = true;
        if (t >= 1.0f) {
            g_film.transitioning = false;
        }
    }

    // 5. 3D World Geometry Primitives: expire TTLs & advance Text3D rise
    if (!g_geomItems.empty()) {
        for (auto it = g_geomItems.begin(); it != g_geomItems.end(); ) {
            it->elapsedSec += dtSec;
            if (it->ttlMs > 0u &&
                it->elapsedSec * 1000.0f >= static_cast<float>(it->ttlMs)) {
                it = g_geomItems.erase(it);
                continue;
            }
            if (it->kind == Geom3DKind::Text3D && it->riseSpeed != 0.0f) {
                it->origin[2] += it->riseSpeed * dtSec;
            }
            ++it;
        }
    }

    // 6. Animated Runtime Textures: advance sprite sheet frame index at fps
    for (auto& kv : g_animImages) {
        auto& anim = kv.second;
        if (anim.unloadRequested || anim.totalFrames <= 1 || anim.fps <= 0.0f) {
            continue;
        }
        anim.frameAccumSec += dtSec;
        const float frameDur = 1.0f / anim.fps;
        if (anim.frameAccumSec + 1e-6f >= frameDur) {
            const int steps = static_cast<int>((anim.frameAccumSec + 1e-6f) * anim.fps);
            if (steps > 0) {
                anim.frameAccumSec -= static_cast<float>(steps) * frameDur;
                if (anim.frameAccumSec < 0.0f) anim.frameAccumSec = 0.0f;
                int nextFrame = anim.currentFrame;
                if (anim.loop) {
                    nextFrame = (anim.currentFrame + steps) % anim.totalFrames;
                } else {
                    nextFrame = (std::min)(anim.totalFrames - 1, anim.currentFrame + steps);
                }
                if (nextFrame != anim.currentFrame) {
                    anim.currentFrame = nextFrame;
                    anim.frameDirty = true;
                }
            }
        }
    }

    RefreshAtomicsLocked();
}

void ResetAll() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_spotLights.clear();
    g_nextSpotId = 1;
    g_fog = FogLerpState{};
    g_sun = SunLerpState{};
    g_film = FilmTweakLerpState{};
    g_geomItems.clear();
    g_nextGeomId = 1;
    g_animImages.clear();
    RefreshAtomicsLocked();
}

// =========================================================================
// 5. Spotlight State API
// =========================================================================

int AddSpotLight(const float origin[3], const float dir[3],
                 float innerConeDeg, float outerConeDeg,
                 const float rgb[3], float radius, float intensity,
                 std::uint32_t durationMs, LightCurve curve, float curveFreqHz) {
    if (!IsFiniteVec3(origin) || !IsFiniteVec3(dir) || !IsFiniteVec3(rgb)) return 0;
    if (!std::isfinite(radius) || radius <= 0.0f) return 0;
    if (!std::isfinite(intensity) || intensity < 0.0f) return 0;
    if (!std::isfinite(innerConeDeg) || !std::isfinite(outerConeDeg)) return 0;

    float normDir[3]{};
    if (!NormalizeVec3(dir, normDir)) return 0;

    const float clampedOuter = ClampF(outerConeDeg, 2.0f, 170.0f);
    const float clampedInner = ClampF(innerConeDeg, 1.0f, (std::max)(1.0f, clampedOuter - 1.0f));
    const float freq = (std::isfinite(curveFreqHz) && curveFreqHz > 0.0f) ? curveFreqHz : 4.0f;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_spotLights.size() >= kMaxSpotLights) {
        // Evict oldest slot so rapid scripted lights remain responsive
        g_spotLights.erase(g_spotLights.begin());
    }

    SpotLightItem item{};
    item.id = g_nextSpotId++;
    item.attached = false;
    item.entNum = -1;
    item.origin[0] = origin[0];
    item.origin[1] = origin[1];
    item.origin[2] = origin[2];
    item.dir[0] = normDir[0];
    item.dir[1] = normDir[1];
    item.dir[2] = normDir[2];
    item.innerConeDeg = clampedInner;
    item.outerConeDeg = clampedOuter;
    item.rgb[0] = ClampF(rgb[0], 0.0f, 4.0f);
    item.rgb[1] = ClampF(rgb[1], 0.0f, 4.0f);
    item.rgb[2] = ClampF(rgb[2], 0.0f, 4.0f);
    item.radius = ClampF(radius, 1.0f, 8192.0f);
    item.intensity = ClampF(intensity, 0.0f, 32.0f);
    item.durationMs = durationMs;
    item.elapsedSec = 0.0f;
    item.curve = curve;
    item.curveFreqHz = freq;
    item.currentMultiplier = EvaluateLightCurve(curve, 0.0f, static_cast<float>(durationMs) * 0.001f, freq);

    g_spotLights.push_back(std::move(item));
    RefreshAtomicsLocked();
    return g_spotLights.back().id;
}

int AttachSpotLight(int entNum, std::string_view tagName,
                    float innerConeDeg, float outerConeDeg,
                    const float rgb[3], float radius, float intensity,
                    LightCurve curve, float curveFreqHz) {
    if (entNum < 0 || entNum >= 1024 || !IsFiniteVec3(rgb)) return 0;
    if (!std::isfinite(radius) || radius <= 0.0f) return 0;
    if (!std::isfinite(intensity) || intensity < 0.0f) return 0;
    if (!std::isfinite(innerConeDeg) || !std::isfinite(outerConeDeg)) return 0;

    const float clampedOuter = ClampF(outerConeDeg, 2.0f, 170.0f);
    const float clampedInner = ClampF(innerConeDeg, 1.0f, (std::max)(1.0f, clampedOuter - 1.0f));
    const float freq = (std::isfinite(curveFreqHz) && curveFreqHz > 0.0f) ? curveFreqHz : 4.0f;

    std::lock_guard<std::mutex> lock(g_mutex);
    // Replace any existing attached spotlight on the same entity+tag
    for (auto& existing : g_spotLights) {
        if (existing.attached && existing.entNum == entNum && existing.tagName == tagName) {
            existing.innerConeDeg = clampedInner;
            existing.outerConeDeg = clampedOuter;
            existing.rgb[0] = ClampF(rgb[0], 0.0f, 4.0f);
            existing.rgb[1] = ClampF(rgb[1], 0.0f, 4.0f);
            existing.rgb[2] = ClampF(rgb[2], 0.0f, 4.0f);
            existing.radius = ClampF(radius, 1.0f, 8192.0f);
            existing.intensity = ClampF(intensity, 0.0f, 32.0f);
            existing.curve = curve;
            existing.curveFreqHz = freq;
            existing.elapsedSec = 0.0f;
            existing.currentMultiplier = EvaluateLightCurve(curve, 0.0f, 0.0f, freq);
            RefreshAtomicsLocked();
            return existing.id;
        }
    }

    if (g_spotLights.size() >= kMaxSpotLights) {
        g_spotLights.erase(g_spotLights.begin());
    }

    SpotLightItem item{};
    item.id = g_nextSpotId++;
    item.attached = true;
    item.entNum = entNum;
    item.tagName = std::string(tagName);
    item.innerConeDeg = clampedInner;
    item.outerConeDeg = clampedOuter;
    item.rgb[0] = ClampF(rgb[0], 0.0f, 4.0f);
    item.rgb[1] = ClampF(rgb[1], 0.0f, 4.0f);
    item.rgb[2] = ClampF(rgb[2], 0.0f, 4.0f);
    item.radius = ClampF(radius, 1.0f, 8192.0f);
    item.intensity = ClampF(intensity, 0.0f, 32.0f);
    item.durationMs = 0u;
    item.elapsedSec = 0.0f;
    item.curve = curve;
    item.curveFreqHz = freq;
    item.currentMultiplier = EvaluateLightCurve(curve, 0.0f, 0.0f, freq);

    g_spotLights.push_back(std::move(item));
    RefreshAtomicsLocked();
    return g_spotLights.back().id;
}

bool RemoveSpotLight(int id) {
    if (id <= 0) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto it = g_spotLights.begin(); it != g_spotLights.end(); ++it) {
        if (it->id == id) {
            g_spotLights.erase(it);
            RefreshAtomicsLocked();
            return true;
        }
    }
    return false;
}

bool DetachEntitySpotLights(int entNum) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::size_t before = g_spotLights.size();
    g_spotLights.erase(
        std::remove_if(g_spotLights.begin(), g_spotLights.end(),
                       [entNum](const SpotLightItem& s) {
                           return s.attached && s.entNum == entNum;
                       }),
        g_spotLights.end());
    RefreshAtomicsLocked();
    return g_spotLights.size() != before;
}

void ClearSpotLights() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_spotLights.clear();
    RefreshAtomicsLocked();
}

std::vector<SpotLightItem> SnapshotSpotLights() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_spotLights;
}

std::size_t SpotLightCount() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_spotLights.size();
}

// =========================================================================
// 6. Atmosphere Lerp Controllers
// =========================================================================

void CaptureFogBaselineIfNeeded(float startDist, float halfDist,
                                const float rgb[3], float maxOpacity) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_fog.baselineCaptured) return;
    g_fog.baselineCaptured = true;
    g_fog.baseStartDist = (std::isfinite(startDist) && startDist >= 0.0f) ? startDist : 0.0f;
    g_fog.baseHalfDist = (std::isfinite(halfDist) && halfDist >= 0.0f) ? halfDist : 1000.0f;
    if (IsFiniteVec3(rgb)) {
        g_fog.baseRgb[0] = ClampF(rgb[0], 0.0f, 1.0f);
        g_fog.baseRgb[1] = ClampF(rgb[1], 0.0f, 1.0f);
        g_fog.baseRgb[2] = ClampF(rgb[2], 0.0f, 1.0f);
    }
    g_fog.baseMaxOpacity = ClampF(maxOpacity, 0.0f, 1.0f);
    if (!g_fog.active) {
        g_fog.curStartDist = g_fog.baseStartDist;
        g_fog.curHalfDist = g_fog.baseHalfDist;
        g_fog.curRgb[0] = g_fog.baseRgb[0];
        g_fog.curRgb[1] = g_fog.baseRgb[1];
        g_fog.curRgb[2] = g_fog.baseRgb[2];
        g_fog.curMaxOpacity = g_fog.baseMaxOpacity;
    }
}

bool StartFogLerp(float startDist, float halfDist, const float rgb[3],
                  float maxOpacity, std::uint32_t durationMs) {
    if (!std::isfinite(startDist) || startDist < 0.0f ||
        !std::isfinite(halfDist) || halfDist < 0.0f ||
        !IsFiniteVec3(rgb) || !std::isfinite(maxOpacity)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    g_fog.fromStartDist = g_fog.curStartDist;
    g_fog.fromHalfDist = g_fog.curHalfDist;
    g_fog.fromRgb[0] = g_fog.curRgb[0];
    g_fog.fromRgb[1] = g_fog.curRgb[1];
    g_fog.fromRgb[2] = g_fog.curRgb[2];
    g_fog.fromMaxOpacity = g_fog.curMaxOpacity;

    g_fog.targetStartDist = startDist;
    g_fog.targetHalfDist = halfDist;
    g_fog.targetRgb[0] = ClampF(rgb[0], 0.0f, 1.0f);
    g_fog.targetRgb[1] = ClampF(rgb[1], 0.0f, 1.0f);
    g_fog.targetRgb[2] = ClampF(rgb[2], 0.0f, 1.0f);
    g_fog.targetMaxOpacity = ClampF(maxOpacity, 0.0f, 1.0f);

    g_fog.durationMs = durationMs;
    g_fog.elapsedMs = 0.0f;
    g_fog.active = true;
    g_fog.dirty = true;

    if (durationMs == 0u) {
        g_fog.curStartDist = g_fog.targetStartDist;
        g_fog.curHalfDist = g_fog.targetHalfDist;
        g_fog.curRgb[0] = g_fog.targetRgb[0];
        g_fog.curRgb[1] = g_fog.targetRgb[1];
        g_fog.curRgb[2] = g_fog.targetRgb[2];
        g_fog.curMaxOpacity = g_fog.targetMaxOpacity;
        g_fog.transitioning = false;
    } else {
        g_fog.transitioning = true;
    }

    RefreshAtomicsLocked();
    return true;
}

FogLerpState GetFogLerpState() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_fog;
}

bool ConsumeFogDirty(FogLerpState& outState) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_fog.dirty) return false;
    g_fog.dirty = false;
    outState = g_fog;
    return true;
}

void ClearFogLerp() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_fog = FogLerpState{};
    RefreshAtomicsLocked();
}

void CaptureSunBaselineIfNeeded(const float colorRgb[3], const float dir[3],
                                float intensity) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_sun.baselineCaptured) return;
    g_sun.baselineCaptured = true;
    if (IsFiniteVec3(colorRgb)) {
        g_sun.baseColorRgb[0] = ClampF(colorRgb[0], 0.0f, 4.0f);
        g_sun.baseColorRgb[1] = ClampF(colorRgb[1], 0.0f, 4.0f);
        g_sun.baseColorRgb[2] = ClampF(colorRgb[2], 0.0f, 4.0f);
    }
    NormalizeVec3(dir, g_sun.baseDir);
    g_sun.baseIntensity = (std::isfinite(intensity) && intensity >= 0.0f) ? intensity : 1.0f;

    if (!g_sun.active) {
        for (int i = 0; i < 3; ++i) {
            g_sun.curColorRgb[i] = g_sun.baseColorRgb[i];
            g_sun.curDir[i] = g_sun.baseDir[i];
        }
        g_sun.curIntensity = g_sun.baseIntensity;
    }
}

bool StartSunLerp(const float colorRgb[3], const float dir[3],
                  float intensity, std::uint32_t durationMs) {
    if (!IsFiniteVec3(colorRgb) || !IsFiniteVec3(dir) ||
        !std::isfinite(intensity) || intensity < 0.0f) {
        return false;
    }
    float normDir[3]{};
    if (!NormalizeVec3(dir, normDir)) return false;

    std::lock_guard<std::mutex> lock(g_mutex);
    for (int i = 0; i < 3; ++i) {
        g_sun.fromColorRgb[i] = g_sun.curColorRgb[i];
        g_sun.fromDir[i] = g_sun.curDir[i];
        g_sun.targetColorRgb[i] = ClampF(colorRgb[i], 0.0f, 4.0f);
        g_sun.targetDir[i] = normDir[i];
    }
    g_sun.fromIntensity = g_sun.curIntensity;
    g_sun.targetIntensity = ClampF(intensity, 0.0f, 16.0f);

    g_sun.durationMs = durationMs;
    g_sun.elapsedMs = 0.0f;
    g_sun.active = true;
    g_sun.dirty = true;

    if (durationMs == 0u) {
        for (int i = 0; i < 3; ++i) {
            g_sun.curColorRgb[i] = g_sun.targetColorRgb[i];
            g_sun.curDir[i] = g_sun.targetDir[i];
        }
        g_sun.curIntensity = g_sun.targetIntensity;
        g_sun.transitioning = false;
    } else {
        g_sun.transitioning = true;
    }

    RefreshAtomicsLocked();
    return true;
}

SunLerpState GetSunLerpState() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_sun;
}

bool ConsumeSunDirty(SunLerpState& outState) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_sun.dirty) return false;
    g_sun.dirty = false;
    outState = g_sun;
    return true;
}

void ClearSunLerp() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_sun = SunLerpState{};
    RefreshAtomicsLocked();
}

void CaptureFilmBaselineIfNeeded(bool useTweaks, bool enable,
                                 const float contrast[3],
                                 const float saturation[3],
                                 const float darkTint[3],
                                 const float midTint[3],
                                 const float lightTint[3],
                                 const float bleach[3],
                                 const float hue[3]) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_film.baselineCaptured) return;
    g_film.baselineCaptured = true;
    g_film.baseUseTweaks = useTweaks;
    g_film.baseEnable = enable;

    auto copyVec = [](const float* src, float dst[3], float defVal) {
        if (IsFiniteVec3(src)) {
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
        } else {
            dst[0] = dst[1] = dst[2] = defVal;
        }
    };
    copyVec(contrast,   g_film.baseContrast,   1.0f);
    copyVec(saturation, g_film.baseSaturation, 1.0f);
    copyVec(darkTint,   g_film.baseDarkTint,   1.0f);
    copyVec(midTint,    g_film.baseMidTint,    1.0f);
    copyVec(lightTint,  g_film.baseLightTint,  1.0f);
    copyVec(bleach,     g_film.baseBleach,     0.0f);
    copyVec(hue,        g_film.baseHue,        0.0f);

    if (!g_film.active) {
        for (int i = 0; i < 3; ++i) {
            g_film.curContrast[i]   = g_film.baseContrast[i];
            g_film.curSaturation[i] = g_film.baseSaturation[i];
            g_film.curDarkTint[i]   = g_film.baseDarkTint[i];
            g_film.curMidTint[i]    = g_film.baseMidTint[i];
            g_film.curLightTint[i]  = g_film.baseLightTint[i];
            g_film.curBleach[i]     = g_film.baseBleach[i];
        }
    }
}

bool StartFilmTweakLerp(const float contrast[3], const float saturation[3],
                        const float darkTint[3], const float midTint[3],
                        const float lightTint[3], const float bleach[3],
                        std::uint32_t durationMs) {
    if (!IsFiniteVec3(contrast) || !IsFiniteVec3(saturation) ||
        !IsFiniteVec3(darkTint) || !IsFiniteVec3(lightTint)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    for (int i = 0; i < 3; ++i) {
        g_film.fromContrast[i]   = g_film.curContrast[i];
        g_film.fromSaturation[i] = g_film.curSaturation[i];
        g_film.fromDarkTint[i]   = g_film.curDarkTint[i];
        g_film.fromMidTint[i]    = g_film.curMidTint[i];
        g_film.fromLightTint[i]  = g_film.curLightTint[i];
        g_film.fromBleach[i]     = g_film.curBleach[i];

        g_film.targetContrast[i]   = ClampF(contrast[i], 0.0f, 4.0f);
        g_film.targetSaturation[i] = ClampF(saturation[i], 0.0f, 4.0f);
        g_film.targetDarkTint[i]   = ClampF(darkTint[i], 0.0f, 2.0f);
        g_film.targetLightTint[i]  = ClampF(lightTint[i], 0.0f, 2.0f);
        g_film.targetMidTint[i]    = IsFiniteVec3(midTint)
            ? ClampF(midTint[i], 0.0f, 2.0f)
            : 0.5f * (g_film.targetDarkTint[i] + g_film.targetLightTint[i]);
        g_film.targetBleach[i]     = IsFiniteVec3(bleach)
            ? ClampF(bleach[i], 0.0f, 1.0f)
            : g_film.curBleach[i];
    }

    g_film.durationMs = durationMs;
    g_film.elapsedMs = 0.0f;
    g_film.active = true;
    g_film.dirty = true;

    if (durationMs == 0u) {
        for (int i = 0; i < 3; ++i) {
            g_film.curContrast[i]   = g_film.targetContrast[i];
            g_film.curSaturation[i] = g_film.targetSaturation[i];
            g_film.curDarkTint[i]   = g_film.targetDarkTint[i];
            g_film.curMidTint[i]    = g_film.targetMidTint[i];
            g_film.curLightTint[i]  = g_film.targetLightTint[i];
            g_film.curBleach[i]     = g_film.targetBleach[i];
        }
        g_film.transitioning = false;
    } else {
        g_film.transitioning = true;
    }

    RefreshAtomicsLocked();
    return true;
}

FilmTweakLerpState GetFilmTweakLerpState() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_film;
}

bool ConsumeFilmDirty(FilmTweakLerpState& outState) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_film.dirty) return false;
    g_film.dirty = false;
    outState = g_film;
    return true;
}

void ClearFilmTweakLerp() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_film = FilmTweakLerpState{};
    RefreshAtomicsLocked();
}

// =========================================================================
// 7. 3D World Geometry Primitives State API
// =========================================================================

namespace {

int InsertGeomItemLocked(Geom3DItem&& item) {
    if (g_geomItems.size() >= kMaxGeom3DPrimitives) {
        g_geomItems.erase(g_geomItems.begin());
    }
    item.id = g_nextGeomId++;
    g_geomItems.push_back(std::move(item));
    RefreshAtomicsLocked();
    return g_geomItems.back().id;
}

} // namespace

int AddArc(const float origin[3], const float axis[3],
           float radius, float startDeg, float endDeg,
           int segments, float width, const float rgb[3], float alpha,
           bool depthTest, std::uint32_t ttlMs) {
    if (!IsFiniteVec3(origin) || !IsFiniteVec3(axis) || !IsFiniteVec3(rgb)) return 0;
    if (!std::isfinite(radius) || radius <= 0.0f || !std::isfinite(startDeg) || !std::isfinite(endDeg)) {
        return 0;
    }

    Geom3DItem item{};
    item.kind = Geom3DKind::Arc;
    item.origin[0] = origin[0]; item.origin[1] = origin[1]; item.origin[2] = origin[2];
    NormalizeVec3(axis, item.axis);
    item.radius = radius;
    item.startDeg = startDeg;
    item.endDeg = endDeg;
    item.segments = (std::max)(1, (std::min)(128, segments));
    item.width = (std::isfinite(width) && width > 0.0f) ? width : 2.0f;
    item.rgb[0] = ClampF(rgb[0], 0.0f, 1.0f);
    item.rgb[1] = ClampF(rgb[1], 0.0f, 1.0f);
    item.rgb[2] = ClampF(rgb[2], 0.0f, 1.0f);
    item.alpha = ClampF(alpha, 0.0f, 1.0f);
    item.depthTest = depthTest;
    item.ttlMs = ttlMs;

    std::lock_guard<std::mutex> lock(g_mutex);
    return InsertGeomItemLocked(std::move(item));
}

int AddRibbon(const std::vector<std::array<float, 3>>& points,
              float width, const float rgb[3], float alpha,
              bool depthTest, std::uint32_t ttlMs) {
    if (points.size() < 2u || !IsFiniteVec3(rgb)) return 0;
    const std::size_t count = (std::min)(points.size(), kMaxRibbonPoints);
    for (std::size_t i = 0u; i < count; ++i) {
        if (!IsFiniteVec3(points[i].data())) return 0;
    }

    Geom3DItem item{};
    item.kind = Geom3DKind::Ribbon;
    item.points.assign(points.begin(), points.begin() + static_cast<std::ptrdiff_t>(count));
    item.origin[0] = item.points[0][0];
    item.origin[1] = item.points[0][1];
    item.origin[2] = item.points[0][2];
    item.width = (std::isfinite(width) && width > 0.0f) ? width : 4.0f;
    item.rgb[0] = ClampF(rgb[0], 0.0f, 1.0f);
    item.rgb[1] = ClampF(rgb[1], 0.0f, 1.0f);
    item.rgb[2] = ClampF(rgb[2], 0.0f, 1.0f);
    item.alpha = ClampF(alpha, 0.0f, 1.0f);
    item.depthTest = depthTest;
    item.ttlMs = ttlMs;

    std::lock_guard<std::mutex> lock(g_mutex);
    return InsertGeomItemLocked(std::move(item));
}

int AddRing(const float origin[3], const float normal[3],
            float innerRadius, float outerRadius, int segments,
            const float rgb[3], float alpha,
            bool depthTest, std::uint32_t ttlMs) {
    if (!IsFiniteVec3(origin) || !IsFiniteVec3(normal) || !IsFiniteVec3(rgb)) return 0;
    if (!std::isfinite(innerRadius) || !std::isfinite(outerRadius) || outerRadius <= 0.0f) return 0;

    Geom3DItem item{};
    item.kind = Geom3DKind::Ring;
    item.origin[0] = origin[0]; item.origin[1] = origin[1]; item.origin[2] = origin[2];
    NormalizeVec3(normal, item.axis);
    item.radius = outerRadius;
    item.innerRadius = ClampF(innerRadius, 0.0f, outerRadius);
    item.segments = (std::max)(3, (std::min)(128, segments));
    item.rgb[0] = ClampF(rgb[0], 0.0f, 1.0f);
    item.rgb[1] = ClampF(rgb[1], 0.0f, 1.0f);
    item.rgb[2] = ClampF(rgb[2], 0.0f, 1.0f);
    item.alpha = ClampF(alpha, 0.0f, 1.0f);
    item.depthTest = depthTest;
    item.ttlMs = ttlMs;

    std::lock_guard<std::mutex> lock(g_mutex);
    return InsertGeomItemLocked(std::move(item));
}

int AddDecal(const float origin[3], const float normal[3],
             float size, float rotDeg, const float rgb[3], float alpha,
             bool depthTest, std::uint32_t ttlMs) {
    if (!IsFiniteVec3(origin) || !IsFiniteVec3(normal) || !IsFiniteVec3(rgb)) return 0;
    if (!std::isfinite(size) || size <= 0.0f || !std::isfinite(rotDeg)) return 0;

    Geom3DItem item{};
    item.kind = Geom3DKind::Decal;
    item.origin[0] = origin[0]; item.origin[1] = origin[1]; item.origin[2] = origin[2];
    NormalizeVec3(normal, item.axis);
    item.radius = size;
    item.startDeg = rotDeg;
    item.rgb[0] = ClampF(rgb[0], 0.0f, 1.0f);
    item.rgb[1] = ClampF(rgb[1], 0.0f, 1.0f);
    item.rgb[2] = ClampF(rgb[2], 0.0f, 1.0f);
    item.alpha = ClampF(alpha, 0.0f, 1.0f);
    item.depthTest = depthTest;
    item.ttlMs = ttlMs;

    std::lock_guard<std::mutex> lock(g_mutex);
    return InsertGeomItemLocked(std::move(item));
}

int AddText3D(const float origin[3], std::string_view text, float scale,
              const float rgb[3], float alpha, float riseSpeed,
              std::uint32_t ttlMs) {
    if (!IsFiniteVec3(origin) || text.empty() || !IsFiniteVec3(rgb)) return 0;
    if (!std::isfinite(scale) || scale <= 0.0f || !std::isfinite(riseSpeed)) return 0;

    Geom3DItem item{};
    item.kind = Geom3DKind::Text3D;
    item.origin[0] = origin[0]; item.origin[1] = origin[1]; item.origin[2] = origin[2];
    item.text = std::string(text.substr(0u, 256u));
    item.scale = ClampF(scale, 0.25f, 8.0f);
    item.rgb[0] = ClampF(rgb[0], 0.0f, 1.0f);
    item.rgb[1] = ClampF(rgb[1], 0.0f, 1.0f);
    item.rgb[2] = ClampF(rgb[2], 0.0f, 1.0f);
    item.alpha = ClampF(alpha, 0.0f, 1.0f);
    item.riseSpeed = riseSpeed;
    item.depthTest = false;
    item.ttlMs = ttlMs;

    std::lock_guard<std::mutex> lock(g_mutex);
    return InsertGeomItemLocked(std::move(item));
}

bool RemoveGeom3D(int id) {
    if (id <= 0) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto it = g_geomItems.begin(); it != g_geomItems.end(); ++it) {
        if (it->id == id) {
            g_geomItems.erase(it);
            RefreshAtomicsLocked();
            return true;
        }
    }
    return false;
}

void ClearGeom3D() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_geomItems.clear();
    RefreshAtomicsLocked();
}

std::vector<Geom3DItem> SnapshotGeom3D() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_geomItems;
}

std::size_t Geom3DCount() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_geomItems.size();
}

// =========================================================================
// 8. Animated Runtime Textures State API
// =========================================================================

bool RegisterAnimatedImage(std::string_view targetGfxImage,
                           std::string_view relSheetPath,
                           const std::filesystem::path& absPath,
                           int cols, int rows, float fps, bool loop) {
    if (targetGfxImage.empty() || relSheetPath.empty()) return false;
    if (cols <= 0 || rows <= 0 || cols > 64 || rows > 64) return false;
    if (!std::isfinite(fps) || fps <= 0.0f || fps > 240.0f) return false;

    const std::string key = ToLowerAscii(targetGfxImage);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_animImages.find(key) == g_animImages.end() &&
        g_animImages.size() >= kMaxAnimatedImages) {
        return false;
    }

    AnimatedImageItem item{};
    item.targetImageLower = key;
    item.relPath = std::string(relSheetPath);
    item.absPath = absPath;
    item.cols = cols;
    item.rows = rows;
    item.totalFrames = cols * rows;
    item.fps = fps;
    item.loop = loop;
    item.currentFrame = 0;
    item.frameAccumSec = 0.0f;
    item.frameDirty = true;
    item.unloadRequested = false;

    g_animImages[key] = std::move(item);
    RefreshAtomicsLocked();
    return true;
}

bool UnregisterAnimatedImage(std::string_view targetGfxImage) {
    if (targetGfxImage.empty()) return false;
    const std::string key = ToLowerAscii(targetGfxImage);
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_animImages.find(key);
    if (it == g_animImages.end()) return false;
    it->second.unloadRequested = true;
    it->second.frameDirty = true;
    RefreshAtomicsLocked();
    return true;
}

void ClearAnimatedImages() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_animImages.clear();
    RefreshAtomicsLocked();
}

std::vector<AnimatedImageItem> SnapshotAnimatedImages() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<AnimatedImageItem> out;
    out.reserve(g_animImages.size());
    for (const auto& kv : g_animImages) {
        out.push_back(kv.second);
    }
    return out;
}

bool ConsumeAnimatedImageFrameDirty(std::string_view targetGfxImage, int& outFrame) {
    const std::string key = ToLowerAscii(targetGfxImage);
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_animImages.find(key);
    if (it == g_animImages.end() || !it->second.frameDirty) return false;
    it->second.frameDirty = false;
    outFrame = it->second.currentFrame;
    return true;
}

void MarkAnimatedImageUnloaded(std::string_view targetGfxImage) {
    const std::string key = ToLowerAscii(targetGfxImage);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_animImages.erase(key);
    RefreshAtomicsLocked();
}

std::size_t AnimatedImageCount() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_animImages.size();
}

} // namespace se::geom3d
