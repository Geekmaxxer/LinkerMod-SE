#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace se::client_ents {

inline constexpr std::size_t kMaxClientEnts = 4096u;
inline constexpr std::size_t kDefaultMaxSceneSubmit = 512u;
inline constexpr std::uint32_t kInvalidClientEntId = 0u;
inline constexpr std::uint32_t kSlotIndexMask = 0x0FFFu;
inline constexpr std::uint32_t kGenerationShift = 12u;
inline constexpr std::uint32_t kGenerationMask = 0x7FFFFu;

enum class AttachParentType : std::uint8_t {
    None = 0,
    ServerEnt = 1,
    ClientEnt = 2,
};

struct MoveState {
    bool active = false;
    float startOrigin[3]{0.0f, 0.0f, 0.0f};
    float destOrigin[3]{0.0f, 0.0f, 0.0f};
    float duration = 0.0f;
    float accel = 0.0f;
    float decel = 0.0f;
    float elapsed = 0.0f;
};

struct RotateState {
    bool active = false;
    float startAngles[3]{0.0f, 0.0f, 0.0f};
    float deltaAngles[3]{0.0f, 0.0f, 0.0f};
    float duration = 0.0f;
    float elapsed = 0.0f;
};

struct AttachState {
    AttachParentType parentType = AttachParentType::None;
    std::uint32_t parentId = 0u;
    std::string tagName;
    float offset[3]{0.0f, 0.0f, 0.0f};
    float angleOffset[3]{0.0f, 0.0f, 0.0f};
};

struct AnimState {
    bool playing = false;
    std::string animName;
    float rate = 1.0f;
    bool loop = true;
    float time = 0.0f;
    std::uint32_t revision = 0u;
};

struct OutlineState {
    bool enabled = false;
    float rgb[3]{1.0f, 1.0f, 1.0f};
    float alpha = 1.0f;
    float width = 1.0f;
    bool throughWalls = true;
};

struct RadiusTriggerState {
    bool enabled = false;
    float radius = 0.0f;
    std::uint32_t callbackId = 0u;
    std::uint8_t scriptInstance = 0u;
    bool wasInside = false;
};

struct ClientEntSnapshot {
    std::uint32_t id = kInvalidClientEntId;
    std::uint32_t slotIndex = 0u;
    std::string modelName;
    std::uint32_t modelRevision = 0u;
    float origin[3]{0.0f, 0.0f, 0.0f};
    float angles[3]{0.0f, 0.0f, 0.0f};
    float scale = 1.0f;
    MoveState move{};
    RotateState rotate{};
    AttachState attach{};
    AnimState anim{};
    OutlineState outline{};
    RadiusTriggerState radiusTrigger{};
    std::uint16_t cachedLightingHandle = 0u;

    bool NeedsDObjPath() const noexcept {
        return anim.playing || outline.enabled;
    }
};

struct RenderSubmitItem {
    std::uint32_t id = kInvalidClientEntId;
    std::uint32_t slotIndex = 0u;
    std::string modelName;
    std::uint32_t modelRevision = 0u;
    float origin[3]{0.0f, 0.0f, 0.0f};
    float angles[3]{0.0f, 0.0f, 0.0f};
    float scale = 1.0f;
    bool animPlaying = false;
    std::string animName;
    float animRate = 1.0f;
    bool animLoop = true;
    float animTime = 0.0f;
    std::uint32_t animRevision = 0u;
    OutlineState outline{};
    std::uint16_t cachedLightingHandle = 0u;

    bool NeedsDObjPath() const noexcept {
        return animPlaying || outline.enabled;
    }
};

struct RadiusTriggerEvent {
    std::uint32_t entityId = kInvalidClientEntId;
    std::uint32_t callbackId = 0u;
    std::uint8_t scriptInstance = 0u;
    bool entered = false;
    float distance = 0.0f;
};

// Optional external parent resolver for ServerEnt attachment during Tick.
// Returns true if parent world origin and 3x3 axis (forward, left, up) were resolved.
using ParentTransformFn = bool (*)(std::uint32_t serverEntNum,
                                   const char* tagName,
                                   float outOrigin[3],
                                   float outAxis[3][3],
                                   void* userData);

// =========================================================================
// Pure BO1-Compatible Math Helpers (ZYX Pitch/Yaw/Roll Convention)
// =========================================================================

void AnglesToAxis(const float angles[3], float outAxis[3][3]) noexcept;
void AxisToAngles(const float axis[3][3], float outAngles[3]) noexcept;
void AnglesToQuat(const float angles[3], float outQuat[4]) noexcept;
void QuatToAxis(const float quat[4], float outAxis[3][3]) noexcept;
void TransformPointByAxis(const float parentOrigin[3],
                          const float parentAxis[3][3],
                          const float localOffset[3],
                          float outWorldOrigin[3]) noexcept;
void ComposeAxis(const float parentAxis[3][3],
                 const float localAxis[3][3],
                 float outWorldAxis[3][3]) noexcept;
float WrapAngleDelta180(float deltaDeg) noexcept;
float ComputeTrapezoidalEase(float elapsed, float duration, float accel, float decel) noexcept;

// =========================================================================
// Lock-Free Fast Path & Pool Statistics
// =========================================================================

bool HasActiveEntities() noexcept;
std::uint32_t GetActiveCount() noexcept;
bool IsValidId(std::uint32_t id) noexcept;

// =========================================================================
// Lifecycle & Entity Mutation API
// =========================================================================

std::uint32_t Spawn(std::string_view modelName,
                    const float origin[3],
                    const float angles[3] = nullptr);
bool Delete(std::uint32_t id);
void DeleteAll();

bool SetModel(std::uint32_t id, std::string_view modelName);
bool SetOrigin(std::uint32_t id, const float origin[3]);
bool SetAngles(std::uint32_t id, const float angles[3]);
bool SetScale(std::uint32_t id, float scale);

bool MoveTo(std::uint32_t id,
            const float dest[3],
            float timeSec,
            float accelSec = 0.0f,
            float decelSec = 0.0f);
bool RotateTo(std::uint32_t id, const float angles[3], float timeSec);

bool Attach(std::uint32_t id,
            AttachParentType parentType,
            std::uint32_t parentId,
            std::string_view tagName,
            const float offset[3] = nullptr,
            const float angleOffset[3] = nullptr);
bool Detach(std::uint32_t id);

bool PlayAnim(std::uint32_t id,
              std::string_view animName,
              float rate = 1.0f,
              bool loop = true);
bool StopAnim(std::uint32_t id);

bool SetOutline(std::uint32_t id,
                const float rgb[3],
                float alpha = 1.0f,
                float width = 1.0f,
                bool throughWalls = true);
bool ClearOutline(std::uint32_t id);

bool SetRadiusTrigger(std::uint32_t id,
                      float radius,
                      std::uint32_t callbackId,
                      std::uint8_t scriptInstance = 0u);
bool ClearRadiusTrigger(std::uint32_t id);
void ClearRadiusTriggersForInstance(std::uint8_t scriptInstance);

bool TryGetSnapshot(std::uint32_t id, ClientEntSnapshot& outSnapshot);
bool TryGetSlotSnapshot(std::uint32_t slotIndex, ClientEntSnapshot& outSnapshot);
bool UpdateCachedLightingHandle(std::uint32_t id, std::uint16_t handle);

// =========================================================================
// Simulation, Culling & Spatial Queries
// =========================================================================

void Tick(float dtSec,
          const float playerOrigin[3],
          std::vector<RadiusTriggerEvent>& outEvents,
          ParentTransformFn parentResolver = nullptr,
          void* resolverUserData = nullptr);

// Selects up to maxSubmit nearest active entities sorted by distance to viewOrigin.
void SelectVisibleBatch(const float viewOrigin[3],
                        std::size_t maxSubmit,
                        std::vector<std::uint32_t>& outSlotIndices);

// Atomically selects up to maxSubmit nearest active entities and copies render descriptors.
void SnapshotBatchForRender(const float viewOrigin[3],
                            std::size_t maxSubmit,
                            std::vector<RenderSubmitItem>& outItems);

// Spatial radius query over active client entities (returns count written, sorted nearest-first).
std::uint32_t QueryRadius(const float center[3],
                          float radius,
                          std::uint32_t* outEntityIds,
                          std::uint32_t maxResults);

// Complete map-shutdown / map_restart / disconnect cleanup.
void ResetAll();

} // namespace se::client_ents
