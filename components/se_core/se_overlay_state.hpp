#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace se::overlay {

inline constexpr std::size_t kMaxOverlays = 512u;
inline constexpr std::size_t kMaxWorldPrimitives = 256u;
inline constexpr std::size_t kMaxEntityHighlights = 128u;
inline constexpr std::size_t kMaxDynamicLights = 32u;
inline constexpr std::size_t kMaxPostShaders = 16u;
inline constexpr std::size_t kMaxImageSwaps = 128u;
inline constexpr std::size_t kMaxUnlimitedHudText = 4096u;
inline constexpr std::size_t kMaxHudElems = 1024u;

// Granular stock HUD component suppression bitmask
constexpr std::uint32_t kHudNone       = 0u;
constexpr std::uint32_t kHudCrosshair  = 1u << 0;
constexpr std::uint32_t kHudAmmo       = 1u << 1;
constexpr std::uint32_t kHudWeapon     = 1u << 2;
constexpr std::uint32_t kHudStance     = 1u << 3;
constexpr std::uint32_t kHudCompass    = 1u << 4;
constexpr std::uint32_t kHudHealth     = 1u << 5;
constexpr std::uint32_t kHudOffhand    = 1u << 6;
constexpr std::uint32_t kHudActionSlot = 1u << 7;
constexpr std::uint32_t kHudHint       = 1u << 8;
constexpr std::uint32_t kHudDamage     = 1u << 9;
constexpr std::uint32_t kHudHitmarker  = 1u << 10;
constexpr std::uint32_t kHudScore      = 1u << 11;
constexpr std::uint32_t kHudRound      = 1u << 12;
constexpr std::uint32_t kHudAll        = 0xFFFFFFFFu;

struct CameraSnapshot {
    bool valid = false;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    float tan_half_fov_x = 0.0f;
    float tan_half_fov_y = 0.0f;
    float vieworg[3]{0.0f, 0.0f, 0.0f};
    float viewaxis[3][3]{}; // [0]=forward, [1]=left, [2]=up
};

enum class OverlayKind : std::uint8_t {
    Rect = 0,
    Text = 1,
    Bar = 2,
    Image = 3,
    Sprite = 4,
};

enum class TextAlign : std::uint8_t {
    Left = 0,
    Center = 1,
    Right = 2,
};

struct OverlayItem {
    std::string id;
    OverlayKind kind = OverlayKind::Rect;
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    float color[4]{1.0f, 1.0f, 1.0f, 1.0f};
    float bg_color[4]{0.0f, 0.0f, 0.0f, 0.5f};
    float progress = 1.0f;
    float font_scale = 1.0f;
    TextAlign align = TextAlign::Left;
    std::string text;
    std::filesystem::path image_abs_path;
    int z_order = 0;
    bool visible = true;

    // Flipbook sprite sheet & custom sub-rect UV fields
    int cols = 1;
    int rows = 1;
    float fps = 0.0f;
    bool loop = true;
    std::uint64_t start_ms = 0u;
    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 1.0f;
    float v1 = 1.0f;
    bool has_custom_uv = false;
};

using OverlayElem = OverlayItem;

enum class WorldPrimKind : std::uint8_t {
    Beam = 0,
    Billboard = 1,
    Box3D = 2,
};

struct WorldPrimitive {
    WorldPrimKind kind = WorldPrimKind::Beam;
    float p0[3]{0.0f, 0.0f, 0.0f}; // start / pos / center
    float p1[3]{0.0f, 0.0f, 0.0f}; // end / mins
    float p2[3]{0.0f, 0.0f, 0.0f}; // maxs
    float width = 2.0f;
    float height = 2.0f;
    float color[4]{1.0f, 1.0f, 1.0f, 1.0f};
    std::string text;
    std::filesystem::path image_abs_path;
    std::uint64_t expire_ms = 0u;
};

struct EntityHighlight {
    int ent_num = -1;
    float color[4]{1.0f, 1.0f, 1.0f, 0.85f};
    bool through_walls = true;
    float width = 1.0f;
};

struct DynamicLightItem {
    float origin[3]{0.0f, 0.0f, 0.0f};
    float rgb[3]{1.0f, 1.0f, 1.0f};
    float radius = 128.0f;
    float intensity = 1.0f;
    std::uint64_t expire_ms = 0u;
};

struct PostShaderSpec {
    std::string name;
    std::string hlsl_source;
    std::string rel_path;
    std::array<std::array<float, 4>, 16> params{};
    int pass_order = 0;
    bool enabled = false;
    bool dirty = true;
    bool compiled_ok = false;
    std::string compile_error;
};

using PostShaderEntry = PostShaderSpec;

struct ImageSwapRequest {
    std::string asset_name_lower;
    std::string rel_path;
    std::vector<std::uint8_t> file_bytes;
    bool unload_requested = false;
    bool dirty = true;
};

struct UnlimitedHudEntry {
    int elem_index = -1;
    std::string text;
};

// Pure projection math (100% host-testable)
bool WorldToScreen(const CameraSnapshot& cam, const float worldPos[3],
                   float& outX, float& outY, float& outDist);

void ProjectVirtual640x480(float x, float y, std::uint8_t alignOrg, std::uint8_t alignScreen,
                           float vpW, float vpH, float& outX, float& outY);

void ComputeFlipbookUV(int cols, int rows, float fps, bool loop,
                       std::uint64_t startMs, std::uint64_t nowMs,
                       float& outU0, float& outV0, float& outU1, float& outV1);

// Stock HUD component parsing & OwnerDraw mapping
std::uint32_t ParseHudComponent(std::string_view name);
bool IsOwnerDrawHiddenByMask(int ownerDraw, std::uint32_t hiddenMask);

// Global state accessors
void UpdateCamera(const CameraSnapshot& cam);
CameraSnapshot GetCamera();

bool SetStockHudHidden(std::string_view component, bool hidden);
bool IsStockHudHidden(std::string_view component);
void ResetStockHud();
std::uint32_t GetHiddenHudMask();
bool IsOwnerDrawHidden(int ownerDraw);

// Retained 2D Overlays
bool UpsertRect(std::string_view id, float x, float y, float w, float h,
                const float color[4], int zOrder = 0);
bool UpsertText(std::string_view id, std::string_view text, float x, float y,
                float fontScale, const float color[4], TextAlign align = TextAlign::Left,
                int zOrder = 0);
bool UpsertBar(std::string_view id, float x, float y, float w, float h,
               float progress, const float fgColor[4], const float bgColor[4],
               int zOrder = 0);
bool UpsertImage(std::string_view id, const std::filesystem::path& absPath,
                 float x, float y, float w, float h, float alpha, int zOrder = 0);
bool UpsertSprite(std::string_view id, const std::filesystem::path& absPath,
                  float x, float y, float w, float h, int cols, int rows,
                  float fps, bool loop, float alpha, int zOrder, std::uint64_t nowMs);
bool SetOverlayUV(std::string_view id, float u0, float v0, float u1, float v1);
bool SetOverlayVisible(std::string_view id, bool visible);
bool RemoveOverlay(std::string_view id);
void ClearOverlays();
std::vector<OverlayItem> SnapshotOverlaysSorted();
std::size_t OverlayCount();

// 3D World Primitives
bool AddBeam(const float start[3], const float end[3], float width,
             const float color[4], std::uint64_t nowMs, std::uint32_t durationMs);
bool AddBillboard(const float pos[3], float w, float h, const float color[4],
                  std::string_view text, const std::filesystem::path& imageAbsPath,
                  std::uint64_t nowMs, std::uint32_t durationMs);
bool AddBox3D(const float center[3], const float mins[3], const float maxs[3],
              const float color[4], std::uint64_t nowMs, std::uint32_t durationMs);
std::vector<WorldPrimitive> PruneAndSnapshotWorldPrimitives(std::uint64_t nowMs);
void ClearWorldPrimitives();

// 3D Silhouette / Through-Wall Entity Highlights
bool SetEntityHighlight(int entNum, const float color[4], bool throughWalls, float width = 1.0f);
bool ClearEntityHighlight(int entNum);
void ClearAllEntityHighlights();
bool HasEntityHighlights();
bool TryGetEntityHighlight(int entNum, EntityHighlight& outHighlight);
std::vector<EntityHighlight> SnapshotEntityHighlights();

// Native Per-Frame Dynamic World Point Lights
bool AddDynamicLight(const float origin[3], const float rgb[3], float radius,
                     float intensity, std::uint64_t nowMs, std::uint32_t durationMs);
void ClearDynamicLights();
bool HasDynamicLights();
std::vector<DynamicLightItem> PruneAndSnapshotDynamicLights(std::uint64_t nowMs);

// SetTextUnlimited bindings (keyed by game_hudelem_s index 0..1023)
bool SetHudUnlimitedText(int elemIndex, std::string_view text);
bool ClearHudUnlimitedText(int elemIndex);
void ClearAllHudUnlimitedText();
std::vector<UnlimitedHudEntry> SnapshotHudUnlimitedText();

// Custom HLSL Post-Process Shaders
bool RegisterPostShader(std::string_view name, std::string_view hlslSource,
                        std::string_view relPath, int passOrder = 0);
bool ReloadPostShaderSource(std::string_view name, std::string_view hlslSource);
inline bool LoadPostShader(std::string_view id, std::string_view relPath,
                           std::string_view source, int passOrder = 0) {
    return RegisterPostShader(id, source, relPath, passOrder);
}
bool UnloadPostShader(std::string_view name);
bool SetPostShaderEnabled(std::string_view name, bool enabled);
bool SetPostShaderParam(std::string_view name, int slot, float x, float y, float z, float w);
void SetPostShaderCompileResult(std::string_view name, bool ok, std::string_view error);
std::string GetPostShaderError(std::string_view name);
std::vector<PostShaderSpec> SnapshotPostShaders();
void MarkAllPostShadersDirty();
void ClearPostShaders();
std::size_t ActivePostShaderCount();

// Runtime 2D/3D GfxImage Swap Requests
bool RequestImageSwap(std::string_view assetName, std::vector<std::uint8_t> fileBytes,
                      std::string_view relPath);
bool RequestImageUnload(std::string_view assetName);
void RequestUnloadAllImages();
bool IsImageSwapped(std::string_view assetName);
std::vector<ImageSwapRequest> SnapshotImageSwapRequests();
void MarkImageSwapProcessed(std::string_view assetName, bool removed);
std::size_t SwappedImageCount();

// Screenshot Request (includePostShaders=false: clean pre-shader/pre-overlay; true: post-shader/pre-overlay)
bool RequestScreenshot(const std::filesystem::path& absPath, bool includePostShaders = false);
bool TakePendingScreenshot(std::filesystem::path& outAbsPath);
bool TakePendingScreenshotForStage(bool postShaderStage, std::filesystem::path& outAbsPath);
bool HasPendingPostShaderScreenshot();
void CompleteScreenshot(bool ok, std::string_view status);
std::string GetScreenshotStatus();

// Telemetry counters for live verification
void RecordPostShaderPass();
void RecordOverlayPass();
void RecordDeviceReset();
void RecordOutlineDraw();
void RecordDynamicLightSubmit();
std::uint32_t GetPostShaderPassCount();
std::uint32_t GetOverlayPassCount();
std::uint32_t GetScreenshotsSavedCount();
std::uint32_t GetDeviceResetCount();
std::uint32_t GetOutlineDrawCount();
std::uint32_t GetDynamicLightCount();

// Fast-path render check & full map-shutdown reset
bool HasAnyRenderWork();
void ResetForMapShutdown();

} // namespace se::overlay
