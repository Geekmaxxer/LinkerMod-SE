#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace se::rtt {

inline constexpr std::size_t kMaxCameras = 8u;
inline constexpr int kMinDimension = 64;
inline constexpr int kMaxDimension = 1024;
inline constexpr float kMinFov = 5.0f;
inline constexpr float kMaxFov = 160.0f;
inline constexpr float kDefaultFov = 65.0f;
inline constexpr int kMinFpsLimit = 0;
inline constexpr int kMaxFpsLimit = 144;
inline constexpr std::size_t kMaxIdLength = 64u;
inline constexpr std::size_t kMaxTagLength = 64u;
inline constexpr std::size_t kMaxImageNameLength = 128u;
inline constexpr int kMaxEntNum = 1024;

struct CameraState {
    std::string id;
    int width = 256;
    int height = 256;
    float fov = kDefaultFov;
    int fpsLimit = 0;

    float origin[3]{0.0f, 0.0f, 0.0f};
    float angles[3]{0.0f, 0.0f, 0.0f};

    int attachedEntNum = -1;
    std::string attachTag;
    float attachOffset[3]{0.0f, 0.0f, 0.0f};
    float attachAngles[3]{0.0f, 0.0f, 0.0f};

    std::string boundImageName;

    bool overlayActive = false;
    float overlayRect[4]{0.0f, 0.0f, 0.0f, 0.0f}; // x, y, w, h normalized [0, 1]
    float overlayAlpha = 1.0f;
    int overlayZOrder = 0;

    std::uint64_t framesRendered = 0u;
    std::uint64_t lastRenderMs = 0u;
    bool hasRenderedOnce = false;
    std::uint64_t generation = 1u;
};

// Lock-free atomic fast-paths (zero overhead when no RTT cameras exist)
bool HasActiveCameras() noexcept;
std::size_t GetActiveCount() noexcept;
std::uint64_t GetResetEpoch() noexcept;

// Camera CRUD and state mutators
bool CreateCamera(std::string_view id, int width, int height, float fov, int fpsLimit = 0);
bool SetPose(std::string_view id, const float origin[3], const float angles[3],
             bool hasFov = false, float fov = kDefaultFov);
bool AttachCamera(std::string_view id, int entNum, std::string_view tagName,
                  const float offset[3] = nullptr, const float angles[3] = nullptr);
bool BindToImage(std::string_view id, std::string_view targetImageName);
bool SetOverlay(std::string_view id, float x, float y, float w, float h,
                float alpha = 1.0f, int zOrder = 0);
bool ClearOverlay(std::string_view id);
bool DestroyCamera(std::string_view id);
void ResetAll();

// Round-robin ExtraCam scheduler (honors per-camera fpsLimit)
bool SelectNextCameraToRender(std::uint64_t nowMs, std::string& outCamId);
bool RecordFrameRendered(std::string_view id);

// Thread-safe snapshots
bool GetCameraSnapshot(std::string_view id, CameraState& outState);
std::vector<CameraState> SnapshotAllCameras();

// Pure math and normalization helpers (host-testable)
std::string NormalizeCameraKey(std::string_view id);
void AnglesToViewAxis(const float anglesDeg[3], float outAxis[3][3]) noexcept;
void ComputeTanHalfFov(float fovXDeg, int width, int height,
                       float& outTanHalfFovX, float& outTanHalfFovY) noexcept;
void ComputeAttachedWorldPose(const float baseOrigin[3], const float baseAngles[3],
                              const float offset[3], const float anglesOffset[3],
                              float outOrigin[3], float outAngles[3]) noexcept;

} // namespace se::rtt
