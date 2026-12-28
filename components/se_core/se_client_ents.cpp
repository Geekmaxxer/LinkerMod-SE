#include "se_client_ents.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>

namespace se::client_ents {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;

bool IsFinite3(const float v[3]) noexcept {
    return v != nullptr && std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

std::uint32_t EncodeHandle(std::uint32_t slotIndex, std::uint32_t generation) noexcept {
    return ((generation & kGenerationMask) << kGenerationShift) | (slotIndex & kSlotIndexMask);
}

bool DecodeHandle(std::uint32_t id, std::uint32_t& outSlot, std::uint32_t& outGen) noexcept {
    if (id == kInvalidClientEntId || (id & 0x80000000u) != 0u) {
        return false;
    }
    const std::uint32_t gen = (id >> kGenerationShift) & kGenerationMask;
    const std::uint32_t slot = id & kSlotIndexMask;
    if (gen == 0u || slot >= kMaxClientEnts) {
        return false;
    }
    outSlot = slot;
    outGen = gen;
    return true;
}

std::uint32_t NextGeneration(std::uint32_t gen) noexcept {
    const std::uint32_t next = (gen + 1u) & kGenerationMask;
    return (next == 0u) ? 1u : next;
}

struct ClientEntSlot {
    bool active = false;
    std::uint32_t generation = 1u;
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

    void ClearPayload() {
        modelName.clear();
        modelRevision = 0u;
        origin[0] = origin[1] = origin[2] = 0.0f;
        angles[0] = angles[1] = angles[2] = 0.0f;
        scale = 1.0f;
        move = MoveState{};
        rotate = RotateState{};
        attach = AttachState{};
        anim = AnimState{};
        outline = OutlineState{};
        radiusTrigger = RadiusTriggerState{};
        cachedLightingHandle = 0u;
    }
};

struct PoolState {
    std::mutex mutex;
    std::array<ClientEntSlot, kMaxClientEnts> slots{};
    std::deque<std::uint32_t> freeSlots;
    bool initialized = false;
    std::uint32_t activeCount = 0u;
};

PoolState g_pool{};
std::atomic<std::uint32_t> g_atomicActiveCount{0u};

void EnsureInitializedLocked() {
    if (g_pool.initialized) return;
    g_pool.freeSlots.clear();
    // FIFO queue: first spawned slot is 0, deleted slots cycle to back of all 4,096 slots.
    for (std::uint32_t idx = 0u; idx < static_cast<std::uint32_t>(kMaxClientEnts); ++idx) {
        g_pool.slots[idx].active = false;
        g_pool.slots[idx].generation = 1u;
        g_pool.slots[idx].ClearPayload();
        g_pool.freeSlots.push_back(idx);
    }
    g_pool.activeCount = 0u;
    g_pool.initialized = true;
}

ClientEntSlot* LookupActiveLocked(std::uint32_t id, std::uint32_t* outSlotIndex = nullptr) noexcept {
    std::uint32_t slotIdx = 0u;
    std::uint32_t gen = 0u;
    if (!DecodeHandle(id, slotIdx, gen)) return nullptr;
    ClientEntSlot& slot = g_pool.slots[slotIdx];
    if (!slot.active || slot.generation != gen) return nullptr;
    if (outSlotIndex) *outSlotIndex = slotIdx;
    return &slot;
}

bool WouldCreateAttachCycleLocked(std::uint32_t childId, std::uint32_t parentId) noexcept {
    std::uint32_t curId = parentId;
    for (std::size_t hop = 0u; hop < 32u; ++hop) {
        if (curId == childId) return true;
        ClientEntSlot* cur = LookupActiveLocked(curId);
        if (!cur || cur->attach.parentType != AttachParentType::ClientEnt) {
            return false;
        }
        curId = cur->attach.parentId;
    }
    return true;
}

ClientEntSnapshot BuildSnapshotLocked(std::uint32_t slotIdx, const ClientEntSlot& s) {
    ClientEntSnapshot snap{};
    snap.id = EncodeHandle(slotIdx, s.generation);
    snap.slotIndex = slotIdx;
    snap.modelName = s.modelName;
    snap.modelRevision = s.modelRevision;
    std::memcpy(snap.origin, s.origin, sizeof(snap.origin));
    std::memcpy(snap.angles, s.angles, sizeof(snap.angles));
    snap.scale = s.scale;
    snap.move = s.move;
    snap.rotate = s.rotate;
    snap.attach = s.attach;
    snap.anim = s.anim;
    snap.outline = s.outline;
    snap.radiusTrigger = s.radiusTrigger;
    snap.cachedLightingHandle = s.cachedLightingHandle;
    return snap;
}

RenderSubmitItem BuildRenderItemLocked(std::uint32_t slotIdx, const ClientEntSlot& s) {
    RenderSubmitItem item{};
    item.id = EncodeHandle(slotIdx, s.generation);
    item.slotIndex = slotIdx;
    item.modelName = s.modelName;
    item.modelRevision = s.modelRevision;
    std::memcpy(item.origin, s.origin, sizeof(item.origin));
    std::memcpy(item.angles, s.angles, sizeof(item.angles));
    item.scale = s.scale;
    item.animPlaying = s.anim.playing;
    item.animName = s.anim.animName;
    item.animRate = s.anim.rate;
    item.animLoop = s.anim.loop;
    item.animTime = s.anim.time;
    item.animRevision = s.anim.revision;
    item.outline = s.outline;
    item.cachedLightingHandle = s.cachedLightingHandle;
    return item;
}

struct DistanceCandidate {
    float distSq = 0.0f;
    std::uint32_t slotIndex = 0u;
};

void CollectNearestSlotsLocked(const float viewOrigin[3],
                               std::size_t maxSubmit,
                               std::vector<DistanceCandidate>& outCandidates) {
    outCandidates.clear();
    if (g_pool.activeCount == 0u || maxSubmit == 0u) return;

    float vx = 0.0f, vy = 0.0f, vz = 0.0f;
    if (IsFinite3(viewOrigin)) {
        vx = viewOrigin[0];
        vy = viewOrigin[1];
        vz = viewOrigin[2];
    }

    outCandidates.reserve(g_pool.activeCount);
    for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(kMaxClientEnts); ++i) {
        const ClientEntSlot& s = g_pool.slots[i];
        if (!s.active || s.modelName.empty() || s.scale <= 0.0f) continue;
        const float dx = s.origin[0] - vx;
        const float dy = s.origin[1] - vy;
        const float dz = s.origin[2] - vz;
        const float distSq = dx * dx + dy * dy + dz * dz;
        outCandidates.push_back(DistanceCandidate{distSq, i});
    }

    auto cmp = [](const DistanceCandidate& a, const DistanceCandidate& b) noexcept {
        if (a.distSq != b.distSq) return a.distSq < b.distSq;
        return a.slotIndex < b.slotIndex;
    };

    const std::size_t capped = (std::min)(maxSubmit, outCandidates.size());
    if (outCandidates.size() > capped) {
        std::nth_element(outCandidates.begin(),
                         outCandidates.begin() + static_cast<std::ptrdiff_t>(capped),
                         outCandidates.end(), cmp);
        outCandidates.resize(capped);
    }
    std::sort(outCandidates.begin(), outCandidates.end(), cmp);
}

void DetachChildrenOfLocked(std::uint32_t parentClientEntId) {
    for (auto& s : g_pool.slots) {
        if (s.active &&
            s.attach.parentType == AttachParentType::ClientEnt &&
            s.attach.parentId == parentClientEntId) {
            s.attach = AttachState{};
        }
    }
}

void ApplyAttachedTransformLocked(ClientEntSlot& child,
                                  const float parentOrigin[3],
                                  const float parentAxis[3][3]) noexcept {
    TransformPointByAxis(parentOrigin, parentAxis, child.attach.offset, child.origin);

    float localAxis[3][3]{};
    AnglesToAxis(child.attach.angleOffset, localAxis);
    float worldAxis[3][3]{};
    ComposeAxis(parentAxis, localAxis, worldAxis);
    AxisToAngles(worldAxis, child.angles);
}

} // namespace

// =========================================================================
// Pure BO1-Compatible Math Helpers
// =========================================================================

void AnglesToAxis(const float angles[3], float outAxis[3][3]) noexcept {
    if (!outAxis) return;
    const float pitch = (angles ? angles[0] : 0.0f) * kDegToRad;
    const float yaw   = (angles ? angles[1] : 0.0f) * kDegToRad;
    const float roll  = (angles ? angles[2] : 0.0f) * kDegToRad;

    const float sp = std::sin(pitch);
    const float cp = std::cos(pitch);
    const float sy = std::sin(yaw);
    const float cy = std::cos(yaw);
    const float sr = std::sin(roll);
    const float cr = std::cos(roll);

    // Forward (+X in local space)
    outAxis[0][0] = cp * cy;
    outAxis[0][1] = cp * sy;
    outAxis[0][2] = -sp;

    // Left (+Y in local space = -right)
    outAxis[1][0] = sr * sp * cy - cr * sy;
    outAxis[1][1] = sr * sp * sy + cr * cy;
    outAxis[1][2] = sr * cp;

    // Up (+Z in local space)
    outAxis[2][0] = cr * sp * cy + sr * sy;
    outAxis[2][1] = cr * sp * sy - sr * cy;
    outAxis[2][2] = cr * cp;
}

void AxisToAngles(const float axis[3][3], float outAngles[3]) noexcept {
    if (!axis || !outAngles) return;

    const float fx = axis[0][0];
    const float fy = axis[0][1];
    const float fz = axis[0][2];

    const float horiz = std::sqrt(fx * fx + fy * fy);
    float pitch = 0.0f;
    float yaw = 0.0f;
    float roll = 0.0f;

    if (horiz > 1e-6f) {
        yaw = std::atan2(fy, fx) * kRadToDeg;
        pitch = std::atan2(-fz, horiz) * kRadToDeg;
        roll = std::atan2(axis[1][2], axis[2][2]) * kRadToDeg;
    } else {
        pitch = (fz < 0.0f) ? 90.0f : -90.0f;
        yaw = std::atan2(-axis[1][0], axis[1][1]) * kRadToDeg;
        roll = 0.0f;
    }

    outAngles[0] = pitch;
    outAngles[1] = yaw;
    outAngles[2] = roll;
}

void AnglesToQuat(const float angles[3], float outQuat[4]) noexcept {
    if (!outQuat) return;
    const float hp = (angles ? angles[0] : 0.0f) * (0.5f * kDegToRad);
    const float hy = (angles ? angles[1] : 0.0f) * (0.5f * kDegToRad);
    const float hr = (angles ? angles[2] : 0.0f) * (0.5f * kDegToRad);

    const float sp = std::sin(hp);
    const float cp = std::cos(hp);
    const float sy = std::sin(hy);
    const float cy = std::cos(hy);
    const float sr = std::sin(hr);
    const float cr = std::cos(hr);

    // Intrinsic Z(yaw) * Y(pitch) * X(roll) matching BO1 AnglesToAxis / AnglesToQuat [x, y, z, w]
    outQuat[0] = sr * cp * cy - cr * sp * sy;
    outQuat[1] = cr * sp * cy + sr * cp * sy;
    outQuat[2] = cr * cp * sy - sr * sp * cy;
    outQuat[3] = cr * cp * cy + sr * sp * sy;
}

void QuatToAxis(const float quat[4], float outAxis[3][3]) noexcept {
    if (!quat || !outAxis) return;
    const float x = quat[0];
    const float y = quat[1];
    const float z = quat[2];
    const float w = quat[3];

    const float xx = x * x;
    const float yy = y * y;
    const float zz = z * z;
    const float xy = x * y;
    const float xz = x * z;
    const float yz = y * z;
    const float wx = w * x;
    const float wy = w * y;
    const float wz = w * z;

    // Columns of rotation matrix stored as rows (forward, left, up) in BO1 convention
    outAxis[0][0] = 1.0f - 2.0f * (yy + zz);
    outAxis[0][1] = 2.0f * (xy + wz);
    outAxis[0][2] = 2.0f * (xz - wy);

    outAxis[1][0] = 2.0f * (xy - wz);
    outAxis[1][1] = 1.0f - 2.0f * (xx + zz);
    outAxis[1][2] = 2.0f * (yz + wx);

    outAxis[2][0] = 2.0f * (xz + wy);
    outAxis[2][1] = 2.0f * (yz - wx);
    outAxis[2][2] = 1.0f - 2.0f * (xx + yy);
}

void TransformPointByAxis(const float parentOrigin[3],
                          const float parentAxis[3][3],
                          const float localOffset[3],
                          float outWorldOrigin[3]) noexcept {
    if (!parentOrigin || !parentAxis || !localOffset || !outWorldOrigin) return;
    const float ox = localOffset[0];
    const float oy = localOffset[1];
    const float oz = localOffset[2];
    outWorldOrigin[0] = parentOrigin[0] + ox * parentAxis[0][0] + oy * parentAxis[1][0] + oz * parentAxis[2][0];
    outWorldOrigin[1] = parentOrigin[1] + ox * parentAxis[0][1] + oy * parentAxis[1][1] + oz * parentAxis[2][1];
    outWorldOrigin[2] = parentOrigin[2] + ox * parentAxis[0][2] + oy * parentAxis[1][2] + oz * parentAxis[2][2];
}

void ComposeAxis(const float parentAxis[3][3],
                 const float localAxis[3][3],
                 float outWorldAxis[3][3]) noexcept {
    if (!parentAxis || !localAxis || !outWorldAxis) return;
    for (int r = 0; r < 3; ++r) {
        const float lx = localAxis[r][0];
        const float ly = localAxis[r][1];
        const float lz = localAxis[r][2];
        outWorldAxis[r][0] = lx * parentAxis[0][0] + ly * parentAxis[1][0] + lz * parentAxis[2][0];
        outWorldAxis[r][1] = lx * parentAxis[0][1] + ly * parentAxis[1][1] + lz * parentAxis[2][1];
        outWorldAxis[r][2] = lx * parentAxis[0][2] + ly * parentAxis[1][2] + lz * parentAxis[2][2];
    }
}

float WrapAngleDelta180(float deltaDeg) noexcept {
    if (!std::isfinite(deltaDeg)) return 0.0f;
    float d = std::fmod(deltaDeg, 360.0f);
    if (d > 180.0f) d -= 360.0f;
    if (d < -180.0f) d += 360.0f;
    return d;
}

float ComputeTrapezoidalEase(float elapsed, float duration, float accel, float decel) noexcept {
    if (!std::isfinite(duration) || duration <= 0.0f) return 1.0f;
    if (!std::isfinite(elapsed) || elapsed <= 0.0f) return 0.0f;
    if (elapsed >= duration) return 1.0f;

    float a = (std::isfinite(accel) && accel > 0.0f) ? accel : 0.0f;
    float d = (std::isfinite(decel) && decel > 0.0f) ? decel : 0.0f;
    if (a + d > duration) {
        const float scale = duration / (a + d);
        a *= scale;
        d *= scale;
    }

    const float denom = duration - 0.5f * a - 0.5f * d;
    if (denom <= 1e-6f) {
        return elapsed / duration;
    }
    const float vMax = 1.0f / denom;

    if (a > 0.0f && elapsed < a) {
        return 0.5f * vMax * (elapsed * elapsed / a);
    }
    if (elapsed <= duration - d) {
        return 0.5f * vMax * a + vMax * (elapsed - a);
    }
    const float rem = duration - elapsed;
    return 1.0f - 0.5f * vMax * (rem * rem / d);
}

// =========================================================================
// Lock-Free Fast Path & Pool Statistics
// =========================================================================

bool HasActiveEntities() noexcept {
    return g_atomicActiveCount.load(std::memory_order_acquire) != 0u;
}

std::uint32_t GetActiveCount() noexcept {
    return g_atomicActiveCount.load(std::memory_order_acquire);
}

bool IsValidId(std::uint32_t id) noexcept {
    if (!HasActiveEntities()) return false;
    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    return LookupActiveLocked(id) != nullptr;
}

// =========================================================================
// Lifecycle & Entity Mutation API
// =========================================================================

std::uint32_t Spawn(std::string_view modelName,
                    const float origin[3],
                    const float angles[3]) {
    if (modelName.empty() || !IsFinite3(origin)) {
        return kInvalidClientEntId;
    }
    if (angles != nullptr && !IsFinite3(angles)) {
        return kInvalidClientEntId;
    }

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();

    if (g_pool.freeSlots.empty()) {
        return kInvalidClientEntId;
    }

    const std::uint32_t slotIdx = g_pool.freeSlots.front();
    g_pool.freeSlots.pop_front();

    ClientEntSlot& slot = g_pool.slots[slotIdx];
    slot.ClearPayload();
    slot.active = true;
    slot.modelName.assign(modelName.data(), modelName.size());
    slot.modelRevision = 1u;
    slot.origin[0] = origin[0];
    slot.origin[1] = origin[1];
    slot.origin[2] = origin[2];
    if (angles != nullptr) {
        slot.angles[0] = angles[0];
        slot.angles[1] = angles[1];
        slot.angles[2] = angles[2];
    }
    slot.scale = 1.0f;

    ++g_pool.activeCount;
    g_atomicActiveCount.store(g_pool.activeCount, std::memory_order_release);
    return EncodeHandle(slotIdx, slot.generation);
}

bool Delete(std::uint32_t id) {
    if (!HasActiveEntities()) return false;

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();

    std::uint32_t slotIdx = 0u;
    ClientEntSlot* slot = LookupActiveLocked(id, &slotIdx);
    if (!slot) return false;

    DetachChildrenOfLocked(id);

    slot->active = false;
    slot->generation = NextGeneration(slot->generation);
    slot->ClearPayload();
    g_pool.freeSlots.push_back(slotIdx);

    if (g_pool.activeCount > 0u) {
        --g_pool.activeCount;
    }
    g_atomicActiveCount.store(g_pool.activeCount, std::memory_order_release);
    return true;
}

void DeleteAll() {
    ResetAll();
}

bool SetModel(std::uint32_t id, std::string_view modelName) {
    if (modelName.empty() || !HasActiveEntities()) return false;

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    if (slot->modelName != modelName) {
        slot->modelName.assign(modelName.data(), modelName.size());
        ++slot->modelRevision;
        slot->cachedLightingHandle = 0u;
    }
    return true;
}

bool SetOrigin(std::uint32_t id, const float origin[3]) {
    if (!IsFinite3(origin) || !HasActiveEntities()) return false;

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    slot->origin[0] = origin[0];
    slot->origin[1] = origin[1];
    slot->origin[2] = origin[2];
    slot->move.active = false;
    return true;
}

bool SetAngles(std::uint32_t id, const float angles[3]) {
    if (!IsFinite3(angles) || !HasActiveEntities()) return false;

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    slot->angles[0] = angles[0];
    slot->angles[1] = angles[1];
    slot->angles[2] = angles[2];
    slot->rotate.active = false;
    return true;
}

bool SetScale(std::uint32_t id, float scale) {
    if (!std::isfinite(scale) || scale <= 0.0f || scale > 1000.0f || !HasActiveEntities()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    slot->scale = scale;
    return true;
}

bool MoveTo(std::uint32_t id,
            const float dest[3],
            float timeSec,
            float accelSec,
            float decelSec) {
    if (!IsFinite3(dest) || !std::isfinite(timeSec) || timeSec < 0.0f || !HasActiveEntities()) {
        return false;
    }
    if (!std::isfinite(accelSec) || accelSec < 0.0f || !std::isfinite(decelSec) || decelSec < 0.0f) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    if (timeSec <= 1e-5f) {
        slot->origin[0] = dest[0];
        slot->origin[1] = dest[1];
        slot->origin[2] = dest[2];
        slot->move.active = false;
        return true;
    }

    slot->move.active = true;
    std::memcpy(slot->move.startOrigin, slot->origin, sizeof(slot->move.startOrigin));
    std::memcpy(slot->move.destOrigin, dest, sizeof(slot->move.destOrigin));
    slot->move.duration = timeSec;
    slot->move.accel = accelSec;
    slot->move.decel = decelSec;
    slot->move.elapsed = 0.0f;
    return true;
}

bool RotateTo(std::uint32_t id, const float angles[3], float timeSec) {
    if (!IsFinite3(angles) || !std::isfinite(timeSec) || timeSec < 0.0f || !HasActiveEntities()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    if (timeSec <= 1e-5f) {
        slot->angles[0] = angles[0];
        slot->angles[1] = angles[1];
        slot->angles[2] = angles[2];
        slot->rotate.active = false;
        return true;
    }

    slot->rotate.active = true;
    std::memcpy(slot->rotate.startAngles, slot->angles, sizeof(slot->rotate.startAngles));
    slot->rotate.deltaAngles[0] = WrapAngleDelta180(angles[0] - slot->angles[0]);
    slot->rotate.deltaAngles[1] = WrapAngleDelta180(angles[1] - slot->angles[1]);
    slot->rotate.deltaAngles[2] = WrapAngleDelta180(angles[2] - slot->angles[2]);
    slot->rotate.duration = timeSec;
    slot->rotate.elapsed = 0.0f;
    return true;
}

bool Attach(std::uint32_t id,
            AttachParentType parentType,
            std::uint32_t parentId,
            std::string_view tagName,
            const float offset[3],
            const float angleOffset[3]) {
    if (!HasActiveEntities()) return false;
    if (offset != nullptr && !IsFinite3(offset)) return false;
    if (angleOffset != nullptr && !IsFinite3(angleOffset)) return false;

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    if (parentType == AttachParentType::None) {
        slot->attach = AttachState{};
        return true;
    }

    if (parentType == AttachParentType::ClientEnt) {
        if (!LookupActiveLocked(parentId)) return false;
        if (WouldCreateAttachCycleLocked(id, parentId)) return false;
    } else if (parentType == AttachParentType::ServerEnt) {
        if (parentId >= 1024u) return false;
    } else {
        return false;
    }

    slot->attach.parentType = parentType;
    slot->attach.parentId = parentId;
    slot->attach.tagName.assign(tagName.data(), tagName.size());
    if (offset != nullptr) {
        std::memcpy(slot->attach.offset, offset, sizeof(slot->attach.offset));
    } else {
        slot->attach.offset[0] = slot->attach.offset[1] = slot->attach.offset[2] = 0.0f;
    }
    if (angleOffset != nullptr) {
        std::memcpy(slot->attach.angleOffset, angleOffset, sizeof(slot->attach.angleOffset));
    } else {
        slot->attach.angleOffset[0] = slot->attach.angleOffset[1] = slot->attach.angleOffset[2] = 0.0f;
    }

    // Immediate snap when attached to a live ClientEnt so readback is coherent even before next Tick
    if (parentType == AttachParentType::ClientEnt) {
        if (ClientEntSlot* parent = LookupActiveLocked(parentId)) {
            float parentAxis[3][3]{};
            AnglesToAxis(parent->angles, parentAxis);
            ApplyAttachedTransformLocked(*slot, parent->origin, parentAxis);
        }
    }

    return true;
}

bool Detach(std::uint32_t id) {
    return Attach(id, AttachParentType::None, 0u, "", nullptr, nullptr);
}

bool PlayAnim(std::uint32_t id,
              std::string_view animName,
              float rate,
              bool loop) {
    if (!HasActiveEntities() || !std::isfinite(rate) || rate < 0.0f || rate > 20.0f) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    if (animName.empty()) {
        slot->anim.playing = false;
        slot->anim.animName.clear();
        slot->anim.time = 0.0f;
        ++slot->anim.revision;
        return true;
    }

    slot->anim.playing = true;
    slot->anim.animName.assign(animName.data(), animName.size());
    slot->anim.rate = rate;
    slot->anim.loop = loop;
    slot->anim.time = 0.0f;
    ++slot->anim.revision;
    return true;
}

bool StopAnim(std::uint32_t id) {
    return PlayAnim(id, "", 1.0f, true);
}

bool SetOutline(std::uint32_t id,
                const float rgb[3],
                float alpha,
                float width,
                bool throughWalls) {
    if (!HasActiveEntities() || !IsFinite3(rgb) || !std::isfinite(alpha) || !std::isfinite(width)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    if (alpha <= 0.0f) {
        slot->outline = OutlineState{};
        return true;
    }

    slot->outline.enabled = true;
    slot->outline.rgb[0] = (std::max)(0.0f, (std::min)(1.0f, rgb[0]));
    slot->outline.rgb[1] = (std::max)(0.0f, (std::min)(1.0f, rgb[1]));
    slot->outline.rgb[2] = (std::max)(0.0f, (std::min)(1.0f, rgb[2]));
    slot->outline.alpha = (std::max)(0.0f, (std::min)(1.0f, alpha));
    slot->outline.width = (std::max)(0.25f, (std::min)(8.0f, width));
    slot->outline.throughWalls = throughWalls;
    return true;
}

bool ClearOutline(std::uint32_t id) {
    if (!HasActiveEntities()) return false;

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    slot->outline = OutlineState{};
    return true;
}

bool SetRadiusTrigger(std::uint32_t id,
                      float radius,
                      std::uint32_t callbackId,
                      std::uint8_t scriptInstance) {
    if (!HasActiveEntities() || !std::isfinite(radius) || radius < 0.0f) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    if (radius <= 0.0f || callbackId == 0u) {
        slot->radiusTrigger = RadiusTriggerState{};
        return true;
    }

    slot->radiusTrigger.enabled = true;
    slot->radiusTrigger.radius = radius;
    slot->radiusTrigger.callbackId = callbackId;
    slot->radiusTrigger.scriptInstance = scriptInstance;
    slot->radiusTrigger.wasInside = false;
    return true;
}

bool ClearRadiusTrigger(std::uint32_t id) {
    return SetRadiusTrigger(id, 0.0f, 0u, 0u);
}

void ClearRadiusTriggersForInstance(std::uint8_t scriptInstance) {
    if (!HasActiveEntities()) return;
    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    for (auto& s : g_pool.slots) {
        if (s.active && s.radiusTrigger.enabled && s.radiusTrigger.scriptInstance == scriptInstance) {
            s.radiusTrigger = RadiusTriggerState{};
        }
    }
}

bool TryGetSnapshot(std::uint32_t id, ClientEntSnapshot& outSnapshot) {
    if (!HasActiveEntities()) return false;

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    std::uint32_t slotIdx = 0u;
    const ClientEntSlot* slot = LookupActiveLocked(id, &slotIdx);
    if (!slot) return false;

    outSnapshot = BuildSnapshotLocked(slotIdx, *slot);
    return true;
}

bool TryGetSlotSnapshot(std::uint32_t slotIndex, ClientEntSnapshot& outSnapshot) {
    if (!HasActiveEntities() || slotIndex >= kMaxClientEnts) return false;

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    const ClientEntSlot& slot = g_pool.slots[slotIndex];
    if (!slot.active) return false;

    outSnapshot = BuildSnapshotLocked(slotIndex, slot);
    return true;
}

bool UpdateCachedLightingHandle(std::uint32_t id, std::uint16_t handle) {
    if (!HasActiveEntities()) return false;

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    ClientEntSlot* slot = LookupActiveLocked(id);
    if (!slot) return false;

    slot->cachedLightingHandle = handle;
    return true;
}

// =========================================================================
// Simulation, Culling & Spatial Queries
// =========================================================================

void Tick(float dtSec,
          const float playerOrigin[3],
          std::vector<RadiusTriggerEvent>& outEvents,
          ParentTransformFn parentResolver,
          void* resolverUserData) {
    if (!HasActiveEntities()) return;

    const float dt = (std::isfinite(dtSec) && dtSec > 0.0f) ? dtSec : 0.0f;
    const bool hasPlayerOrigin = IsFinite3(playerOrigin);

    struct ServerAttachQuery {
        std::uint32_t slotIndex = 0u;
        std::uint32_t generation = 0u;
        std::uint32_t parentId = 0u;
        std::string tagName;
        bool resolved = false;
        float origin[3]{0.0f, 0.0f, 0.0f};
        float axis[3][3]{};
    };

    std::unique_lock<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    if (g_pool.activeCount == 0u) return;

    bool hasClientAttach = false;
    std::vector<ServerAttachQuery> serverQueries;

    // Pass 1: Advance MoveTo, RotateTo, AnimTime, and snapshot ServerEnt attach queries
    for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(kMaxClientEnts); ++i) {
        ClientEntSlot& s = g_pool.slots[i];
        if (!s.active) continue;

        if (s.move.active && dt > 0.0f) {
            s.move.elapsed += dt;
            const float u = ComputeTrapezoidalEase(
                s.move.elapsed, s.move.duration, s.move.accel, s.move.decel);
            for (int k = 0; k < 3; ++k) {
                s.origin[k] = s.move.startOrigin[k] +
                              (s.move.destOrigin[k] - s.move.startOrigin[k]) * u;
            }
            if (s.move.elapsed >= s.move.duration) {
                std::memcpy(s.origin, s.move.destOrigin, sizeof(s.origin));
                s.move.active = false;
            }
        }

        if (s.rotate.active && dt > 0.0f) {
            s.rotate.elapsed += dt;
            const float u = (s.rotate.duration > 0.0f)
                ? (std::min)(1.0f, s.rotate.elapsed / s.rotate.duration)
                : 1.0f;
            for (int k = 0; k < 3; ++k) {
                s.angles[k] = s.rotate.startAngles[k] + s.rotate.deltaAngles[k] * u;
            }
            if (s.rotate.elapsed >= s.rotate.duration) {
                for (int k = 0; k < 3; ++k) {
                    s.angles[k] = s.rotate.startAngles[k] + s.rotate.deltaAngles[k];
                }
                s.rotate.active = false;
            }
        }

        if (s.anim.playing && dt > 0.0f) {
            s.anim.time += dt * s.anim.rate;
        }

        if (s.attach.parentType == AttachParentType::ServerEnt && parentResolver != nullptr) {
            ServerAttachQuery q{};
            q.slotIndex = i;
            q.generation = s.generation;
            q.parentId = s.attach.parentId;
            q.tagName = s.attach.tagName;
            serverQueries.push_back(std::move(q));
        } else if (s.attach.parentType == AttachParentType::ClientEnt) {
            hasClientAttach = true;
        }
    }

    // Resolve external ServerEnt parents outside g_pool.mutex to prevent re-entrancy deadlocks.
    if (!serverQueries.empty()) {
        lock.unlock();
        for (auto& q : serverQueries) {
            q.resolved = parentResolver(
                q.parentId, q.tagName.c_str(), q.origin, q.axis, resolverUserData);
        }
        lock.lock();
        if (g_pool.activeCount == 0u) return;

        for (const auto& q : serverQueries) {
            if (!q.resolved) continue;
            ClientEntSlot& s = g_pool.slots[q.slotIndex];
            if (!s.active || s.generation != q.generation ||
                s.attach.parentType != AttachParentType::ServerEnt ||
                s.attach.parentId != q.parentId) {
                continue;
            }
            ApplyAttachedTransformLocked(s, q.origin, q.axis);
        }

        // Re-check for ClientEnt attachments in case callbacks mutated pool state while unlocked.
        hasClientAttach = false;
        for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(kMaxClientEnts); ++i) {
            const ClientEntSlot& s = g_pool.slots[i];
            if (s.active && s.attach.parentType == AttachParentType::ClientEnt) {
                hasClientAttach = true;
                break;
            }
        }
    }

    // Pass 2: Resolve ClientEnt -> ClientEnt attachments in dependency order (32 passes matching cycle cap)
    if (hasClientAttach) {
        std::array<std::uint8_t, kMaxClientEnts> resolved{};
        for (int pass = 0; pass < 32; ++pass) {
            bool anyPending = false;
            bool anyProgress = false;
            for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(kMaxClientEnts); ++i) {
                ClientEntSlot& s = g_pool.slots[i];
                if (!s.active || s.attach.parentType != AttachParentType::ClientEnt || resolved[i]) {
                    continue;
                }
                std::uint32_t parentSlotIdx = 0u;
                ClientEntSlot* parent = LookupActiveLocked(s.attach.parentId, &parentSlotIdx);
                if (!parent) {
                    s.attach = AttachState{};
                    resolved[i] = 1u;
                    continue;
                }
                if (parent->attach.parentType == AttachParentType::ClientEnt && !resolved[parentSlotIdx]) {
                    anyPending = true;
                    continue;
                }
                float pAxis[3][3]{};
                AnglesToAxis(parent->angles, pAxis);
                ApplyAttachedTransformLocked(s, parent->origin, pAxis);
                resolved[i] = 1u;
                anyProgress = true;
            }
            if (!anyPending || !anyProgress) break;
        }
    }

    // Pass 3: Edge-triggered radius trigger checks against playerOrigin
    if (hasPlayerOrigin) {
        for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(kMaxClientEnts); ++i) {
            ClientEntSlot& s = g_pool.slots[i];
            if (!s.active || !s.radiusTrigger.enabled) continue;

            const float dx = playerOrigin[0] - s.origin[0];
            const float dy = playerOrigin[1] - s.origin[1];
            const float dz = playerOrigin[2] - s.origin[2];
            const float distSq = dx * dx + dy * dy + dz * dz;
            const float rSq = s.radiusTrigger.radius * s.radiusTrigger.radius;
            const bool isInside = (distSq <= rSq);

            if (isInside != s.radiusTrigger.wasInside) {
                s.radiusTrigger.wasInside = isInside;
                RadiusTriggerEvent ev{};
                ev.entityId = EncodeHandle(i, s.generation);
                ev.callbackId = s.radiusTrigger.callbackId;
                ev.scriptInstance = s.radiusTrigger.scriptInstance;
                ev.entered = isInside;
                ev.distance = std::sqrt(distSq);
                outEvents.push_back(ev);
            }
        }
    }
}

void SelectVisibleBatch(const float viewOrigin[3],
                        std::size_t maxSubmit,
                        std::vector<std::uint32_t>& outSlotIndices) {
    outSlotIndices.clear();
    if (!HasActiveEntities() || maxSubmit == 0u) return;

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();

    std::vector<DistanceCandidate> candidates;
    CollectNearestSlotsLocked(viewOrigin, maxSubmit, candidates);

    outSlotIndices.reserve(candidates.size());
    for (const auto& c : candidates) {
        outSlotIndices.push_back(c.slotIndex);
    }
}

void SnapshotBatchForRender(const float viewOrigin[3],
                            std::size_t maxSubmit,
                            std::vector<RenderSubmitItem>& outItems) {
    outItems.clear();
    if (!HasActiveEntities() || maxSubmit == 0u) return;

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();

    std::vector<DistanceCandidate> candidates;
    CollectNearestSlotsLocked(viewOrigin, maxSubmit, candidates);

    outItems.reserve(candidates.size());
    for (const auto& c : candidates) {
        outItems.push_back(BuildRenderItemLocked(c.slotIndex, g_pool.slots[c.slotIndex]));
    }
}

std::uint32_t QueryRadius(const float center[3],
                          float radius,
                          std::uint32_t* outEntityIds,
                          std::uint32_t maxResults) {
    if (!HasActiveEntities() || !IsFinite3(center) || !std::isfinite(radius) || radius < 0.0f) {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(g_pool.mutex);
    EnsureInitializedLocked();
    if (g_pool.activeCount == 0u) return 0u;

    const float rSq = radius * radius;
    std::vector<DistanceCandidate> hits;
    hits.reserve((std::min)(static_cast<std::size_t>(g_pool.activeCount), std::size_t{256u}));

    for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(kMaxClientEnts); ++i) {
        const ClientEntSlot& s = g_pool.slots[i];
        if (!s.active) continue;
        const float dx = s.origin[0] - center[0];
        const float dy = s.origin[1] - center[1];
        const float dz = s.origin[2] - center[2];
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (distSq <= rSq) {
            hits.push_back(DistanceCandidate{distSq, i});
        }
    }

    std::sort(hits.begin(), hits.end(), [](const DistanceCandidate& a, const DistanceCandidate& b) noexcept {
        if (a.distSq != b.distSq) return a.distSq < b.distSq;
        return a.slotIndex < b.slotIndex;
    });

    if (!outEntityIds || maxResults == 0u) {
        return static_cast<std::uint32_t>(hits.size());
    }

    const std::uint32_t count = static_cast<std::uint32_t>(
        (std::min)(static_cast<std::size_t>(maxResults), hits.size()));
    for (std::uint32_t i = 0u; i < count; ++i) {
        const std::uint32_t slotIdx = hits[i].slotIndex;
        outEntityIds[i] = EncodeHandle(slotIdx, g_pool.slots[slotIdx].generation);
    }
    return count;
}

void ResetAll() {
    std::lock_guard<std::mutex> lock(g_pool.mutex);
    if (!g_pool.initialized) {
        EnsureInitializedLocked();
        g_atomicActiveCount.store(0u, std::memory_order_release);
        return;
    }

    g_pool.freeSlots.clear();
    for (std::uint32_t idx = 0u; idx < static_cast<std::uint32_t>(kMaxClientEnts); ++idx) {
        ClientEntSlot& slot = g_pool.slots[idx];
        if (slot.active) {
            // Bump generation so stale pre-reset handles are strictly rejected
            slot.generation = NextGeneration(slot.generation);
            slot.active = false;
        }
        slot.ClearPayload();
        g_pool.freeSlots.push_back(idx);
    }

    g_pool.activeCount = 0u;
    g_atomicActiveCount.store(0u, std::memory_order_release);
}

} // namespace se::client_ents
