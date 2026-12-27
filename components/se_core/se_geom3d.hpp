#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace se::geom3d {

inline constexpr std::size_t kMaxSpotLights = 32u;
inline constexpr std::size_t kMaxGeom3DPrimitives = 512u;
inline constexpr std::size_t kMaxRibbonPoints = 32u;
inline constexpr std::size_t kMaxAnimatedImages = 32u;

// =========================================================================
// 1. Dynamic Spotlights & Animated Light Curves
// =========================================================================

enum class LightCurve : std::uint8_t {
    None = 0,
    Flicker = 1,
    Pulse = 2,
    Strobe = 3,
    FadeOut = 4,
};

struct SpotLightItem {
    int id = 0;
    bool attached = false;
    int entNum = -1;
    std::string tagName;
    float origin[3]{0.0f, 0.0f, 0.0f};
    float dir[3]{1.0f, 0.0f, 0.0f}; // normalized forward direction
    float innerConeDeg = 20.0f;
    float outerConeDeg = 45.0f;
    float rgb[3]{1.0f, 1.0f, 1.0f};
    float radius = 256.0f;
    float intensity = 1.0f;
    std::uint32_t durationMs = 0u; // 0 = persistent until cleared or map shutdown
    float elapsedSec = 0.0f;
    LightCurve curve = LightCurve::None;
    float curveFreqHz = 4.0f;
    float currentMultiplier = 1.0f;
};

LightCurve ParseLightCurve(std::string_view name) noexcept;
const char* LightCurveToString(LightCurve curve) noexcept;

// Pure math returning [0..1] intensity multiplier for the given light curve.
float EvaluateLightCurve(LightCurve curve, float elapsedSec,
                         float durationSec, float freqHz) noexcept;

// =========================================================================
// 2. Smooth Atmosphere Lerp Controllers (Fog, Sun, T5 3-Band Film Tweaks)
// =========================================================================

struct FogLerpState {
    bool active = false;
    bool transitioning = false;
    bool dirty = false;
    bool baselineCaptured = false;

    float baseStartDist = 0.0f;
    float baseHalfDist = 1000.0f;
    float baseRgb[3]{0.0f, 0.0f, 0.0f};
    float baseMaxOpacity = 0.0f;

    float fromStartDist = 0.0f;
    float fromHalfDist = 1000.0f;
    float fromRgb[3]{0.0f, 0.0f, 0.0f};
    float fromMaxOpacity = 0.0f;

    float targetStartDist = 0.0f;
    float targetHalfDist = 1000.0f;
    float targetRgb[3]{0.0f, 0.0f, 0.0f};
    float targetMaxOpacity = 1.0f;

    float curStartDist = 0.0f;
    float curHalfDist = 1000.0f;
    float curRgb[3]{0.0f, 0.0f, 0.0f};
    float curMaxOpacity = 0.0f;

    std::uint32_t durationMs = 0u;
    float elapsedMs = 0.0f;
};

struct SunLerpState {
    bool active = false;
    bool transitioning = false;
    bool dirty = false;
    bool baselineCaptured = false;

    float baseColorRgb[3]{1.0f, 1.0f, 1.0f};
    float baseDir[3]{0.0f, 0.0f, 1.0f};
    float baseIntensity = 1.0f;

    float fromColorRgb[3]{1.0f, 1.0f, 1.0f};
    float fromDir[3]{0.0f, 0.0f, 1.0f};
    float fromIntensity = 1.0f;

    float targetColorRgb[3]{1.0f, 1.0f, 1.0f};
    float targetDir[3]{0.0f, 0.0f, 1.0f};
    float targetIntensity = 1.0f;

    float curColorRgb[3]{1.0f, 1.0f, 1.0f};
    float curDir[3]{0.0f, 0.0f, 1.0f};
    float curIntensity = 1.0f;

    std::uint32_t durationMs = 0u;
    float elapsedMs = 0.0f;
};

struct FilmTweakLerpState {
    bool active = false;
    bool transitioning = false;
    bool dirty = false;
    bool baselineCaptured = false;

    bool baseUseTweaks = false;
    bool baseEnable = false;
    float baseContrast[3]{1.0f, 1.0f, 1.0f};
    float baseSaturation[3]{1.0f, 1.0f, 1.0f};
    float baseDarkTint[3]{1.0f, 1.0f, 1.0f};
    float baseMidTint[3]{1.0f, 1.0f, 1.0f};
    float baseLightTint[3]{1.0f, 1.0f, 1.0f};
    float baseBleach[3]{0.0f, 0.0f, 0.0f};
    float baseHue[3]{0.0f, 0.0f, 0.0f};

    float fromContrast[3]{1.0f, 1.0f, 1.0f};
    float fromSaturation[3]{1.0f, 1.0f, 1.0f};
    float fromDarkTint[3]{1.0f, 1.0f, 1.0f};
    float fromMidTint[3]{1.0f, 1.0f, 1.0f};
    float fromLightTint[3]{1.0f, 1.0f, 1.0f};
    float fromBleach[3]{0.0f, 0.0f, 0.0f};

    float targetContrast[3]{1.0f, 1.0f, 1.0f};
    float targetSaturation[3]{1.0f, 1.0f, 1.0f};
    float targetDarkTint[3]{1.0f, 1.0f, 1.0f};
    float targetMidTint[3]{1.0f, 1.0f, 1.0f};
    float targetLightTint[3]{1.0f, 1.0f, 1.0f};
    float targetBleach[3]{0.0f, 0.0f, 0.0f};

    float curContrast[3]{1.0f, 1.0f, 1.0f};
    float curSaturation[3]{1.0f, 1.0f, 1.0f};
    float curDarkTint[3]{1.0f, 1.0f, 1.0f};
    float curMidTint[3]{1.0f, 1.0f, 1.0f};
    float curLightTint[3]{1.0f, 1.0f, 1.0f};
    float curBleach[3]{0.0f, 0.0f, 0.0f};

    std::uint32_t durationMs = 0u;
    float elapsedMs = 0.0f;
};

// =========================================================================
// 3. 3D World Geometry Primitives & Pure Vertex Generation
// =========================================================================

enum class Geom3DKind : std::uint8_t {
    Arc = 0,
    Ribbon = 1,
    Ring = 2,
    Decal = 3,
    Text3D = 4,
};

struct Geom3DItem {
    int id = 0;
    Geom3DKind kind = Geom3DKind::Arc;
    float origin[3]{0.0f, 0.0f, 0.0f};
    float axis[3]{0.0f, 0.0f, 1.0f};
    float radius = 32.0f;       // Arc radius, Ring outerRadius, Decal size
    float innerRadius = 0.0f;   // Ring innerRadius
    float startDeg = 0.0f;      // Arc startDeg, Decal rotDeg
    float endDeg = 360.0f;      // Arc endDeg
    int segments = 24;
    float width = 4.0f;         // Arc / Ribbon width
    std::vector<std::array<float, 3>> points; // Ribbon polyline (2..32 points)
    std::string text;           // Text3D payload
    float scale = 1.0f;         // Text3D font scale
    float riseSpeed = 0.0f;     // Text3D +Z units per second
    float rgb[3]{1.0f, 1.0f, 1.0f};
    float alpha = 1.0f;
    bool depthTest = true;
    std::uint32_t ttlMs = 0u;   // 0 = retained until cleared or ResetAll
    float elapsedSec = 0.0f;
};

// Matches D3DFVF_XYZ | D3DFVF_DIFFUSE (16 bytes per vertex).
struct Vertex3D {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    std::uint32_t color = 0xFFFFFFFFu;
};

std::uint32_t PackColorARGB(const float rgb[3], float alpha) noexcept;
void BuildOrthonormalBasis(const float normal[3],
                           float outTangent[3],
                           float outBitangent[3]) noexcept;

void GenerateArcTriangles(const Geom3DItem& item, std::vector<Vertex3D>& outTris);
void GenerateRibbonTriangles(const Geom3DItem& item, const float cameraPos[3],
                             std::vector<Vertex3D>& outTris);
void GenerateRingTriangles(const Geom3DItem& item, std::vector<Vertex3D>& outTris);
void GenerateDecalTriangles(const Geom3DItem& item, std::vector<Vertex3D>& outTris);

bool ProjectWorldToNdc(const float worldPos[3], const float viewProj[16],
                       float& outNdcX, float& outNdcY, float& outNdcZ) noexcept;

// =========================================================================
// 4. Animated Runtime Textures (SE_LoadAnimatedImage)
// =========================================================================

struct AnimatedImageItem {
    std::string targetImageLower;
    std::string relPath;
    std::filesystem::path absPath;
    int cols = 1;
    int rows = 1;
    int totalFrames = 1;
    float fps = 12.0f;
    bool loop = true;
    int currentFrame = 0;
    float frameAccumSec = 0.0f;
    bool frameDirty = true;
    bool unloadRequested = false;
};

// =========================================================================
// 5. Lock-Free Fast-Path Queries & Lifecycle
// =========================================================================

bool HasAnyActiveItems() noexcept;
bool HasActiveSpotLights() noexcept;
bool HasActiveAtmosphereLerps() noexcept;
bool HasActiveGeom3D() noexcept;
bool HasActiveAnimatedImages() noexcept;

void Tick(float dtSec);
void ResetAll();

// =========================================================================
// 6. State Mutation & Snapshot APIs
// =========================================================================

// Spotlights
int AddSpotLight(const float origin[3], const float dir[3],
                 float innerConeDeg, float outerConeDeg,
                 const float rgb[3], float radius, float intensity,
                 std::uint32_t durationMs = 0u,
                 LightCurve curve = LightCurve::None,
                 float curveFreqHz = 4.0f);
int AttachSpotLight(int entNum, std::string_view tagName,
                    float innerConeDeg, float outerConeDeg,
                    const float rgb[3], float radius, float intensity,
                    LightCurve curve = LightCurve::None,
                    float curveFreqHz = 4.0f);
bool RemoveSpotLight(int id);
bool DetachEntitySpotLights(int entNum);
void ClearSpotLights();
std::vector<SpotLightItem> SnapshotSpotLights();
std::size_t SpotLightCount();

// Fog Lerp
void CaptureFogBaselineIfNeeded(float startDist, float halfDist,
                                const float rgb[3], float maxOpacity);
bool StartFogLerp(float startDist, float halfDist, const float rgb[3],
                  float maxOpacity, std::uint32_t durationMs);
FogLerpState GetFogLerpState();
bool ConsumeFogDirty(FogLerpState& outState);
void ClearFogLerp();

// Sun Lerp
void CaptureSunBaselineIfNeeded(const float colorRgb[3], const float dir[3],
                                float intensity);
bool StartSunLerp(const float colorRgb[3], const float dir[3],
                  float intensity, std::uint32_t durationMs);
SunLerpState GetSunLerpState();
bool ConsumeSunDirty(SunLerpState& outState);
void ClearSunLerp();

// Film Tweak Lerp
void CaptureFilmBaselineIfNeeded(bool useTweaks, bool enable,
                                 const float contrast[3],
                                 const float saturation[3],
                                 const float darkTint[3],
                                 const float midTint[3],
                                 const float lightTint[3],
                                 const float bleach[3],
                                 const float hue[3]);
bool StartFilmTweakLerp(const float contrast[3], const float saturation[3],
                        const float darkTint[3], const float midTint[3],
                        const float lightTint[3], const float bleach[3],
                        std::uint32_t durationMs);
FilmTweakLerpState GetFilmTweakLerpState();
bool ConsumeFilmDirty(FilmTweakLerpState& outState);
void ClearFilmTweakLerp();

// 3D Geometry Primitives
int AddArc(const float origin[3], const float axis[3],
           float radius, float startDeg, float endDeg,
           int segments, float width, const float rgb[3], float alpha,
           bool depthTest, std::uint32_t ttlMs);
int AddRibbon(const std::vector<std::array<float, 3>>& points,
              float width, const float rgb[3], float alpha,
              bool depthTest, std::uint32_t ttlMs);
int AddRing(const float origin[3], const float normal[3],
            float innerRadius, float outerRadius, int segments,
            const float rgb[3], float alpha,
            bool depthTest, std::uint32_t ttlMs);
int AddDecal(const float origin[3], const float normal[3],
             float size, float rotDeg, const float rgb[3], float alpha,
             bool depthTest, std::uint32_t ttlMs);
int AddText3D(const float origin[3], std::string_view text, float scale,
              const float rgb[3], float alpha, float riseSpeed,
              std::uint32_t ttlMs);
bool RemoveGeom3D(int id);
void ClearGeom3D();
std::vector<Geom3DItem> SnapshotGeom3D();
std::size_t Geom3DCount();

// Animated Runtime Textures
bool RegisterAnimatedImage(std::string_view targetGfxImage,
                           std::string_view relSheetPath,
                           const std::filesystem::path& absPath,
                           int cols, int rows, float fps, bool loop);
bool UnregisterAnimatedImage(std::string_view targetGfxImage);
void ClearAnimatedImages();
std::vector<AnimatedImageItem> SnapshotAnimatedImages();
bool ConsumeAnimatedImageFrameDirty(std::string_view targetGfxImage, int& outFrame);
void MarkAnimatedImageUnloaded(std::string_view targetGfxImage);
std::size_t AnimatedImageCount();

} // namespace se::geom3d
