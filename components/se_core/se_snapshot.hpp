#pragma once

#include "../../sdk/include/lmse/lmse_snapshot.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace se::snapshot {

// =========================================================================
// Verified Retail BlackOps.exe (0x00400000) Struct Layout Offsets
// =========================================================================
namespace offsets {

// g_clients (0x01C08B40, stride 0x1D28, 4 clients in SP/ZM)
constexpr std::size_t kClientStride        = 0x1D28u;
constexpr std::size_t kPsPmFlags           = 0x000Cu; // int32_t
constexpr std::size_t kPsOrigin            = 0x0024u; // float[3]
constexpr std::size_t kPsVelocity          = 0x0030u; // float[3]
constexpr std::size_t kPsEFlags            = 0x00E0u; // int32_t (bit 0x2 = EF_TELEPORT_BIT)
constexpr std::size_t kPsOffHandIndex      = 0x0134u; // int32_t
constexpr std::size_t kPsWeapon            = 0x0144u; // uint8_t
constexpr std::size_t kPsWeaponState       = 0x0158u; // int32_t
constexpr std::size_t kPsViewAngles        = 0x0180u; // float[3]
constexpr std::size_t kPsViewHeightCurrent = 0x0190u; // float
constexpr std::size_t kPsStatsHealth       = 0x01C4u; // int32_t (ps.stats[0])
constexpr std::size_t kPsHeldWeapons       = 0x01DCu; // PlayerHeldWeapon[15], stride 0x18
constexpr std::size_t kPsHeldWeaponStride  = 0x0018u;
constexpr std::size_t kPsAmmoNotInClip     = 0x0344u; // AmmoPool[15] { int32 ammoIndex; int32 count; }
constexpr std::size_t kPsAmmoInClip        = 0x03BCu; // AmmoClip[15] { int32 clipIndex; int32 count; }
constexpr std::size_t kPsAmmoSlotStride    = 0x0008u;
constexpr std::size_t kPsPerks0            = 0x04FCu; // uint32_t
constexpr std::size_t kClientSessPerks0    = 0x1B64u; // uint32_t (mirror of ps.perks[0])
constexpr std::size_t kClientScore         = 0x1B88u; // int32_t
constexpr std::size_t kClientKills         = 0x1B8Cu; // int32_t
constexpr std::size_t kClientDowns         = 0x1BA4u; // int32_t
constexpr std::size_t kClientRevives       = 0x1BA8u; // int32_t
constexpr std::size_t kClientHeadshots     = 0x1BACu; // int32_t

constexpr std::int32_t kEfTeleportBit      = 0x0002;

// g_entities (0x01A796F8, stride 0x34C, 1024 entities)
constexpr std::size_t kEntStride           = 0x034Cu;
constexpr std::size_t kEntEType            = 0x00BEu; // int16_t
constexpr std::size_t kEntInUse            = 0x00DDu; // uint8_t
constexpr std::size_t kEntCurrentOrigin    = 0x011Cu; // float[3]
constexpr std::size_t kEntCurrentAngles    = 0x0128u; // float[3]
constexpr std::size_t kEntClientPtr        = 0x013Cu; // gclient_s*
constexpr std::size_t kEntActorPtr         = 0x0140u; // actor_s*
constexpr std::size_t kEntSentientPtr      = 0x0144u; // sentient_s*
constexpr std::size_t kEntHealth           = 0x0184u; // int32_t
constexpr std::size_t kEntMaxHealth        = 0x0188u; // int32_t

// actor_s
constexpr std::size_t kActorSentientPtr    = 0x0004u; // sentient_s*
constexpr std::size_t kActorEState         = 0x0B94u; // int32_t[6]
constexpr std::size_t kActorStateLevel     = 0x0BC4u; // uint32_t (0..5)
constexpr std::size_t kActorMoveMode       = 0x0DDCu; // uint8_t
constexpr std::size_t kActorAnimMode       = 0x0DE4u; // int32_t
constexpr std::size_t kActorPathGoalPos    = 0x1948u; // float[3]
constexpr std::size_t kActorScriptGoalPos  = 0x1A28u; // float[3]
constexpr std::size_t kActorMinBufferSize  = 0x1A34u;
constexpr std::uint32_t kActorMaxStateLevels = 6u;

// sentient_s
constexpr std::size_t kSentientClaimedNode = 0x005Cu; // pathnode_t* (32-bit in retail x86)
constexpr std::size_t kSentientMinBufferSize = 0x0060u;

} // namespace offsets

// =========================================================================
// Lock-Free SV_Frame Pause / Single-Step Fence State
// =========================================================================

// Exported atomic flag for zero-overhead inline fast path in hk_SV_Frame.
extern std::atomic<bool> g_serverPaused;

inline bool IsServerPaused() noexcept {
    return g_serverPaused.load(std::memory_order_acquire);
}

void SetServerPaused(bool paused) noexcept;
bool RequestSingleStep() noexcept;
bool HasPendingStep() noexcept;
bool ConsumeSingleStep() noexcept;
void RecordStepExecuted() noexcept;

// Guarantees paused = false, clears pending steps, and clears stored slots.
void ResetAll() noexcept;

// =========================================================================
// Diagnostics Telemetry
// =========================================================================

struct SnapshotTelemetry {
    bool          paused = false;
    std::uint32_t pauseTransitions = 0u;
    std::uint32_t unpauseTransitions = 0u;
    std::uint32_t stepsRequested = 0u;
    std::uint32_t stepsExecuted = 0u;
    std::uint32_t playerCaptures = 0u;
    std::uint32_t playerRestores = 0u;
    std::uint32_t actorCaptures = 0u;
    std::uint32_t actorRestores = 0u;
    std::uint32_t clockCaptures = 0u;
    std::uint32_t clockRestores = 0u;
};

void RecordPlayerCapture() noexcept;
void RecordPlayerRestore() noexcept;
void RecordActorCapture() noexcept;
void RecordActorRestore() noexcept;
void RecordClockCapture() noexcept;
void RecordClockRestore() noexcept;
SnapshotTelemetry GetTelemetry() noexcept;

// =========================================================================
// Pure Snapshot Validation Helpers
// =========================================================================

bool ValidatePlayerSnapshot(const LmsePlayerSnapshot* snap,
                            int maxClients = static_cast<int>(LMSE_SNAPSHOT_MAX_CLIENTS)) noexcept;
bool ValidateActorSnapshot(const LmseActorSnapshot* snap,
                           int maxEntities = static_cast<int>(LMSE_SNAPSHOT_MAX_GENTITIES)) noexcept;
bool ValidateClockSnapshot(const LmseClockSnapshot* snap) noexcept;

// =========================================================================
// Pure Memory-Buffer Capture / Restore Codec (Shared by Live Bridge & Tests)
// =========================================================================

bool CapturePlayerFromMemory(int clientNum,
                             const std::uint8_t* clientBuf, std::size_t clientBufSize,
                             const std::uint8_t* entBuf, std::size_t entBufSize,
                             LmsePlayerSnapshot* out) noexcept;

bool RestorePlayerToMemory(const LmsePlayerSnapshot* in,
                           std::uint8_t* clientBuf, std::size_t clientBufSize,
                           std::uint8_t* entBuf, std::size_t entBufSize,
                           bool writeOriginAndAnglesDirectly = true) noexcept;

bool CaptureActorFromMemory(int entNum,
                            const std::uint8_t* entBuf, std::size_t entBufSize,
                            const std::uint8_t* actorBuf, std::size_t actorBufSize,
                            const std::uint8_t* sentientBuf, std::size_t sentientBufSize,
                            bool isFrozen,
                            LmseActorSnapshot* out) noexcept;

bool RestoreActorToMemory(const LmseActorSnapshot* in,
                          std::uint8_t* entBuf, std::size_t entBufSize,
                          std::uint8_t* actorBuf, std::size_t actorBufSize) noexcept;

struct ClockMemoryPointers {
    std::int32_t*  levelTime = nullptr;
    std::int32_t*  levelPreviousTime = nullptr;
    std::int32_t*  levelFrameTime = nullptr;
    std::int32_t*  levelFramenum = nullptr;
    std::int32_t*  bgTimeCur = nullptr;
    std::int32_t*  bgTimeDup = nullptr;
    std::int32_t*  bgFrameTime = nullptr;
    std::int32_t*  svsTime = nullptr;
    std::uint32_t* rngSeed = nullptr;
};

bool CaptureClockFromPointers(const ClockMemoryPointers& ptrs,
                              LmseClockSnapshot* out) noexcept;

bool RestoreClockToPointers(const LmseClockSnapshot* in,
                            const ClockMemoryPointers& ptrs) noexcept;

// =========================================================================
// Portable JSON & Binary Serialization Helpers (Testing & Diagnostics)
// =========================================================================

std::string SerializePlayerSnapshotJson(const LmsePlayerSnapshot& snap);
std::string SerializeActorSnapshotJson(const LmseActorSnapshot& snap);
std::string SerializeClockSnapshotJson(const LmseClockSnapshot& snap);

bool SerializePlayerSnapshotBytes(const LmsePlayerSnapshot& snap,
                                  std::vector<std::uint8_t>& outBytes);
bool DeserializePlayerSnapshotBytes(const std::uint8_t* data, std::size_t size,
                                    LmsePlayerSnapshot* outSnap) noexcept;

bool SerializeActorSnapshotBytes(const LmseActorSnapshot& snap,
                                 std::vector<std::uint8_t>& outBytes);
bool DeserializeActorSnapshotBytes(const std::uint8_t* data, std::size_t size,
                                   LmseActorSnapshot* outSnap) noexcept;

bool SerializeClockSnapshotBytes(const LmseClockSnapshot& snap,
                                 std::vector<std::uint8_t>& outBytes);
bool DeserializeClockSnapshotBytes(const std::uint8_t* data, std::size_t size,
                                   LmseClockSnapshot* outSnap) noexcept;

// =========================================================================
// Named In-Memory Snapshot Slot Store (Cleared on ResetAll)
// =========================================================================

bool StorePlayerSlot(std::string_view slotKey, const LmsePlayerSnapshot& snap);
bool LoadPlayerSlot(std::string_view slotKey, LmsePlayerSnapshot& outSnap);
bool StoreActorSlot(std::string_view slotKey, const LmseActorSnapshot& snap);
bool LoadActorSlot(std::string_view slotKey, LmseActorSnapshot& outSnap);
bool StoreClockSlot(std::string_view slotKey, const LmseClockSnapshot& snap);
bool LoadClockSlot(std::string_view slotKey, LmseClockSnapshot& outSnap);

} // namespace se::snapshot
