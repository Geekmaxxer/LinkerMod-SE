#include "se_rtt_camera.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace se::rtt {
namespace {

constexpr double kPi = 3.14159265358979323846;

std::mutex g_rttMutex;
std::unordered_map<std::string, CameraState> g_cameras;
std::vector<std::string> g_order;
std::size_t g_rrCursor = 0u;
std::uint64_t g_nextGeneration = 1u;

std::atomic<std::size_t> g_activeCount{0u};
std::atomic<std::uint64_t> g_resetEpoch{0u};

bool IsFinite3(const float v[3]) noexcept {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

int ClampInt(int v, int lo, int hi) noexcept {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

float ClampFloat(float v, float lo, float hi, float fallback) noexcept {
    if (!std::isfinite(v)) return fallback;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

bool IsValidCameraId(std::string_view id) noexcept {
    if (id.empty() || id.size() > kMaxIdLength) return false;
    bool hasNonSpace = false;
    for (unsigned char c : id) {
        if (c < 0x20u || c == 0x7Fu) return false;
        if (!std::isspace(c)) hasNonSpace = true;
    }
    return hasNonSpace;
}

bool IsCameraEligibleForRender(const CameraState& cam, std::uint64_t nowMs) noexcept {
    if (cam.fpsLimit <= 0) {
        return true;
    }
    if (!cam.hasRenderedOnce) {
        return true;
    }
    if (nowMs < cam.lastRenderMs) {
        // Handle monotonic clock reset in synthetic tests without wedging.
        return true;
    }
    const double minIntervalMs = 1000.0 / static_cast<double>(cam.fpsLimit);
    const double elapsedMs = static_cast<double>(nowMs - cam.lastRenderMs);
    return (elapsedMs + 1e-6) >= minIntervalMs;
}

} // namespace

std::string NormalizeCameraKey(std::string_view id) {
    std::string out;
    out.reserve(id.size());
    for (unsigned char c : id) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool HasActiveCameras() noexcept {
    return g_activeCount.load(std::memory_order_acquire) > 0u;
}

std::size_t GetActiveCount() noexcept {
    return g_activeCount.load(std::memory_order_acquire);
}

std::uint64_t GetResetEpoch() noexcept {
    return g_resetEpoch.load(std::memory_order_acquire);
}

bool CreateCamera(std::string_view id, int width, int height, float fov, int fpsLimit) {
    if (!IsValidCameraId(id)) {
        return false;
    }
    const std::string key = NormalizeCameraKey(id);
    const int clampedW = ClampInt(width, kMinDimension, kMaxDimension);
    const int clampedH = ClampInt(height, kMinDimension, kMaxDimension);
    const float clampedFov = ClampFloat(fov, kMinFov, kMaxFov, kDefaultFov);
    const int clampedFps = ClampInt(fpsLimit, kMinFpsLimit, kMaxFpsLimit);

    std::lock_guard<std::mutex> lock(g_rttMutex);
    auto it = g_cameras.find(key);
    if (it != g_cameras.end()) {
        it->second.width = clampedW;
        it->second.height = clampedH;
        it->second.fov = clampedFov;
        it->second.fpsLimit = clampedFps;
        it->second.generation = g_nextGeneration++;
        return true;
    }

    if (g_cameras.size() >= kMaxCameras) {
        return false;
    }

    CameraState cam{};
    cam.id = std::string(id);
    cam.width = clampedW;
    cam.height = clampedH;
    cam.fov = clampedFov;
    cam.fpsLimit = clampedFps;
    cam.generation = g_nextGeneration++;

    g_cameras.emplace(key, std::move(cam));
    g_order.push_back(key);
    g_activeCount.store(g_cameras.size(), std::memory_order_release);
    return true;
}

bool SetPose(std::string_view id, const float origin[3], const float angles[3],
             bool hasFov, float fov) {
    if (id.empty() || !IsFinite3(origin) || !IsFinite3(angles)) {
        return false;
    }
    if (hasFov && !std::isfinite(fov)) {
        return false;
    }
    const std::string key = NormalizeCameraKey(id);

    std::lock_guard<std::mutex> lock(g_rttMutex);
    auto it = g_cameras.find(key);
    if (it == g_cameras.end()) {
        return false;
    }

    CameraState& cam = it->second;
    cam.origin[0] = origin[0];
    cam.origin[1] = origin[1];
    cam.origin[2] = origin[2];
    cam.angles[0] = angles[0];
    cam.angles[1] = angles[1];
    cam.angles[2] = angles[2];
    if (hasFov) {
        cam.fov = ClampFloat(fov, kMinFov, kMaxFov, cam.fov);
    }
    // Setting an explicit static world pose detaches any entity attachment.
    cam.attachedEntNum = -1;
    cam.attachTag.clear();
    cam.attachOffset[0] = cam.attachOffset[1] = cam.attachOffset[2] = 0.0f;
    cam.attachAngles[0] = cam.attachAngles[1] = cam.attachAngles[2] = 0.0f;
    return true;
}

bool AttachCamera(std::string_view id, int entNum, std::string_view tagName,
                  const float offset[3], const float angles[3]) {
    if (id.empty() || entNum < 0 || entNum >= kMaxEntNum) {
        return false;
    }
    if (tagName.size() > kMaxTagLength) {
        return false;
    }
    if (offset != nullptr && !IsFinite3(offset)) {
        return false;
    }
    if (angles != nullptr && !IsFinite3(angles)) {
        return false;
    }

    const std::string key = NormalizeCameraKey(id);

    std::lock_guard<std::mutex> lock(g_rttMutex);
    auto it = g_cameras.find(key);
    if (it == g_cameras.end()) {
        return false;
    }

    CameraState& cam = it->second;
    cam.attachedEntNum = entNum;
    cam.attachTag = NormalizeCameraKey(tagName);
    if (offset != nullptr) {
        cam.attachOffset[0] = offset[0];
        cam.attachOffset[1] = offset[1];
        cam.attachOffset[2] = offset[2];
    } else {
        cam.attachOffset[0] = cam.attachOffset[1] = cam.attachOffset[2] = 0.0f;
    }
    if (angles != nullptr) {
        cam.attachAngles[0] = angles[0];
        cam.attachAngles[1] = angles[1];
        cam.attachAngles[2] = angles[2];
    } else {
        cam.attachAngles[0] = cam.attachAngles[1] = cam.attachAngles[2] = 0.0f;
    }
    return true;
}

bool BindToImage(std::string_view id, std::string_view targetImageName) {
    if (id.empty() || targetImageName.size() > kMaxImageNameLength) {
        return false;
    }
    // Reject internal engine render targets (leading '$') to protect $missilecam/$floatz.
    if (!targetImageName.empty() && targetImageName.front() == '$') {
        return false;
    }

    const std::string key = NormalizeCameraKey(id);
    const std::string normImg = NormalizeCameraKey(targetImageName);

    std::lock_guard<std::mutex> lock(g_rttMutex);
    auto it = g_cameras.find(key);
    if (it == g_cameras.end()) {
        return false;
    }

    if (!normImg.empty()) {
        // Ensure at most one camera owns a given target GfxImage binding.
        for (auto& kv : g_cameras) {
            if (kv.first != key && kv.second.boundImageName == normImg) {
                kv.second.boundImageName.clear();
            }
        }
    }

    it->second.boundImageName = normImg;
    return true;
}

bool SetOverlay(std::string_view id, float x, float y, float w, float h,
                float alpha, int zOrder) {
    if (id.empty() ||
        !std::isfinite(x) || !std::isfinite(y) ||
        !std::isfinite(w) || !std::isfinite(h) ||
        !std::isfinite(alpha)) {
        return false;
    }
    const std::string key = NormalizeCameraKey(id);

    std::lock_guard<std::mutex> lock(g_rttMutex);
    auto it = g_cameras.find(key);
    if (it == g_cameras.end()) {
        return false;
    }

    CameraState& cam = it->second;
    if (w <= 0.0f || h <= 0.0f || alpha <= 0.0f) {
        cam.overlayActive = false;
        cam.overlayRect[0] = cam.overlayRect[1] = cam.overlayRect[2] = cam.overlayRect[3] = 0.0f;
        cam.overlayAlpha = 0.0f;
        cam.overlayZOrder = zOrder;
        return true;
    }

    cam.overlayActive = true;
    cam.overlayRect[0] = ClampFloat(x, 0.0f, 1.0f, 0.0f);
    cam.overlayRect[1] = ClampFloat(y, 0.0f, 1.0f, 0.0f);
    cam.overlayRect[2] = ClampFloat(w, 0.0f, 1.0f, 0.25f);
    cam.overlayRect[3] = ClampFloat(h, 0.0f, 1.0f, 0.25f);
    cam.overlayAlpha = ClampFloat(alpha, 0.0f, 1.0f, 1.0f);
    cam.overlayZOrder = zOrder;
    return true;
}

bool ClearOverlay(std::string_view id) {
    if (id.empty()) {
        return false;
    }
    const std::string key = NormalizeCameraKey(id);

    std::lock_guard<std::mutex> lock(g_rttMutex);
    auto it = g_cameras.find(key);
    if (it == g_cameras.end()) {
        return false;
    }
    it->second.overlayActive = false;
    return true;
}

bool DestroyCamera(std::string_view id) {
    if (id.empty()) {
        return false;
    }
    const std::string key = NormalizeCameraKey(id);

    std::lock_guard<std::mutex> lock(g_rttMutex);
    auto it = g_cameras.find(key);
    if (it == g_cameras.end()) {
        return false;
    }
    g_cameras.erase(it);

    const auto orderIt = std::find(g_order.begin(), g_order.end(), key);
    if (orderIt != g_order.end()) {
        const std::size_t removedIdx = static_cast<std::size_t>(orderIt - g_order.begin());
        g_order.erase(orderIt);
        if (g_order.empty()) {
            g_rrCursor = 0u;
        } else {
            if (removedIdx < g_rrCursor) {
                --g_rrCursor;
            }
            g_rrCursor %= g_order.size();
        }
    }

    g_activeCount.store(g_cameras.size(), std::memory_order_release);
    return true;
}

void ResetAll() {
    std::lock_guard<std::mutex> lock(g_rttMutex);
    g_cameras.clear();
    g_order.clear();
    g_rrCursor = 0u;
    g_activeCount.store(0u, std::memory_order_release);
    g_resetEpoch.fetch_add(1u, std::memory_order_acq_rel);
}

bool SelectNextCameraToRender(std::uint64_t nowMs, std::string& outCamId) {
    outCamId.clear();
    if (!HasActiveCameras()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_rttMutex);
    const std::size_t count = g_order.size();
    if (count == 0u) {
        return false;
    }

    const std::size_t start = g_rrCursor % count;
    for (std::size_t step = 0u; step < count; ++step) {
        const std::size_t idx = (start + step) % count;
        auto it = g_cameras.find(g_order[idx]);
        if (it == g_cameras.end()) {
            continue;
        }
        CameraState& cam = it->second;
        if (IsCameraEligibleForRender(cam, nowMs)) {
            cam.lastRenderMs = nowMs;
            cam.hasRenderedOnce = true;
            g_rrCursor = (idx + 1u) % count;
            outCamId = cam.id;
            return true;
        }
    }
    return false;
}

bool RecordFrameRendered(std::string_view id) {
    if (id.empty() || !HasActiveCameras()) {
        return false;
    }
    const std::string key = NormalizeCameraKey(id);

    std::lock_guard<std::mutex> lock(g_rttMutex);
    auto it = g_cameras.find(key);
    if (it == g_cameras.end()) {
        return false;
    }
    ++it->second.framesRendered;
    return true;
}

bool GetCameraSnapshot(std::string_view id, CameraState& outState) {
    if (id.empty() || !HasActiveCameras()) {
        return false;
    }
    const std::string key = NormalizeCameraKey(id);

    std::lock_guard<std::mutex> lock(g_rttMutex);
    auto it = g_cameras.find(key);
    if (it == g_cameras.end()) {
        return false;
    }
    outState = it->second;
    return true;
}

std::vector<CameraState> SnapshotAllCameras() {
    std::vector<CameraState> result;
    if (!HasActiveCameras()) {
        return result;
    }

    std::lock_guard<std::mutex> lock(g_rttMutex);
    result.reserve(g_order.size());
    for (const auto& key : g_order) {
        auto it = g_cameras.find(key);
        if (it != g_cameras.end()) {
            result.push_back(it->second);
        }
    }
    return result;
}

void AnglesToViewAxis(const float anglesDeg[3], float outAxis[3][3]) noexcept {
    const double pitchDeg = (anglesDeg != nullptr && std::isfinite(anglesDeg[0]))
        ? static_cast<double>(anglesDeg[0]) : 0.0;
    const double yawDeg = (anglesDeg != nullptr && std::isfinite(anglesDeg[1]))
        ? static_cast<double>(anglesDeg[1]) : 0.0;
    const double rollDeg = (anglesDeg != nullptr && std::isfinite(anglesDeg[2]))
        ? static_cast<double>(anglesDeg[2]) : 0.0;

    const double pitch = pitchDeg * (kPi / 180.0);
    const double yaw = yawDeg * (kPi / 180.0);
    const double roll = rollDeg * (kPi / 180.0);

    const double sp = std::sin(pitch);
    const double cp = std::cos(pitch);
    const double sy = std::sin(yaw);
    const double cy = std::cos(yaw);
    const double sr = std::sin(roll);
    const double cr = std::cos(roll);

    // BO1 / Quake refdef_s::viewaxis basis: [0]=forward, [1]=left (-right), [2]=up
    outAxis[0][0] = static_cast<float>(cp * cy);
    outAxis[0][1] = static_cast<float>(cp * sy);
    outAxis[0][2] = static_cast<float>(-sp);

    outAxis[1][0] = static_cast<float>(sr * sp * cy - cr * sy);
    outAxis[1][1] = static_cast<float>(sr * sp * sy + cr * cy);
    outAxis[1][2] = static_cast<float>(sr * cp);

    outAxis[2][0] = static_cast<float>(cr * sp * cy + sr * sy);
    outAxis[2][1] = static_cast<float>(cr * sp * sy - sr * cy);
    outAxis[2][2] = static_cast<float>(cr * cp);
}

void ComputeTanHalfFov(float fovXDeg, int width, int height,
                       float& outTanHalfFovX, float& outTanHalfFovY) noexcept {
    const float clampedFov = ClampFloat(fovXDeg, kMinFov, kMaxFov, kDefaultFov);
    const int clampedW = ClampInt(width, kMinDimension, kMaxDimension);
    const int clampedH = ClampInt(height, kMinDimension, kMaxDimension);

    const double halfRad = static_cast<double>(clampedFov) * 0.5 * (kPi / 180.0);
    const double tanX = std::tan(halfRad);
    const double aspect = static_cast<double>(clampedW) / static_cast<double>(clampedH);
    const double tanY = tanX / aspect;

    outTanHalfFovX = static_cast<float>(tanX);
    outTanHalfFovY = static_cast<float>(tanY);
}

void ComputeAttachedWorldPose(const float baseOrigin[3], const float baseAngles[3],
                              const float offset[3], const float anglesOffset[3],
                              float outOrigin[3], float outAngles[3]) noexcept {
    float axis[3][3]{};
    AnglesToViewAxis(baseAngles, axis);

    // offset = { forward, right, up }; axis[1] is left so right = -axis[1]
    const float fwd = offset[0];
    const float right = offset[1];
    const float up = offset[2];

    outOrigin[0] = baseOrigin[0] + axis[0][0] * fwd - axis[1][0] * right + axis[2][0] * up;
    outOrigin[1] = baseOrigin[1] + axis[0][1] * fwd - axis[1][1] * right + axis[2][1] * up;
    outOrigin[2] = baseOrigin[2] + axis[0][2] * fwd - axis[1][2] * right + axis[2][2] * up;

    outAngles[0] = baseAngles[0] + anglesOffset[0];
    outAngles[1] = baseAngles[1] + anglesOffset[1];
    outAngles[2] = baseAngles[2] + anglesOffset[2];
}

} // namespace se::rtt
