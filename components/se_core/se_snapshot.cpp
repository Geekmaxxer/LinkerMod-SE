#include "se_snapshot.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace se::snapshot {

std::atomic<bool> g_serverPaused{false};

namespace {

std::atomic_flag           g_pauseStateLock = ATOMIC_FLAG_INIT;
std::atomic<bool>          g_stepPending{false};

struct PauseStateGuard {
    PauseStateGuard() noexcept {
        while (g_pauseStateLock.test_and_set(std::memory_order_acquire)) {
        }
    }
    ~PauseStateGuard() noexcept {
        g_pauseStateLock.clear(std::memory_order_release);
    }
    PauseStateGuard(const PauseStateGuard&) = delete;
    PauseStateGuard& operator=(const PauseStateGuard&) = delete;
};

double SafeJsonDouble(float v) noexcept {
    return std::isfinite(v) ? static_cast<double>(v) : 0.0;
}
std::atomic<std::uint32_t> g_pauseTransitions{0u};
std::atomic<std::uint32_t> g_unpauseTransitions{0u};
std::atomic<std::uint32_t> g_stepsRequested{0u};
std::atomic<std::uint32_t> g_stepsExecuted{0u};
std::atomic<std::uint32_t> g_playerCaptures{0u};
std::atomic<std::uint32_t> g_playerRestores{0u};
std::atomic<std::uint32_t> g_actorCaptures{0u};
std::atomic<std::uint32_t> g_actorRestores{0u};
std::atomic<std::uint32_t> g_clockCaptures{0u};
std::atomic<std::uint32_t> g_clockRestores{0u};

std::mutex g_slotMutex;
std::unordered_map<std::string, LmsePlayerSnapshot> g_playerSlots;
std::unordered_map<std::string, LmseActorSnapshot>  g_actorSlots;
std::unordered_map<std::string, LmseClockSnapshot>  g_clockSlots;

constexpr std::size_t kMaxStoredSlots = 64u;
constexpr std::uint32_t kBlobMagic = 0x504E534Cu; // 'LSNP'
constexpr std::uint32_t kBlobVersion = 1u;

enum class BlobKind : std::uint32_t {
    Player = 1u,
    Actor  = 2u,
    Clock  = 3u
};

struct BlobHeader {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t kind;
    std::uint32_t payloadSize;
    std::uint32_t checksum;
};

static_assert(sizeof(BlobHeader) == 20u, "BlobHeader must be 20 bytes");

std::uint32_t Fnv1a32(const std::uint8_t* data, std::size_t size) noexcept {
    std::uint32_t h = 2166136261u;
    for (std::size_t i = 0u; i < size; ++i) {
        h ^= static_cast<std::uint32_t>(data[i]);
        h *= 16777619u;
    }
    return h;
}

template <typename T>
T ReadAt(const std::uint8_t* buf, std::size_t offset) noexcept {
    T v{};
    std::memcpy(&v, buf + offset, sizeof(T));
    return v;
}

template <typename T>
void WriteAt(std::uint8_t* buf, std::size_t offset, const T& v) noexcept {
    std::memcpy(buf + offset, &v, sizeof(T));
}

bool IsFiniteVec3(const float v[3]) noexcept {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

template <typename T>
bool SerializeBlob(BlobKind kind, const T& payload, std::vector<std::uint8_t>& outBytes) {
    outBytes.clear();
    const auto* raw = reinterpret_cast<const std::uint8_t*>(&payload);
    BlobHeader hdr{};
    hdr.magic = kBlobMagic;
    hdr.version = kBlobVersion;
    hdr.kind = static_cast<std::uint32_t>(kind);
    hdr.payloadSize = static_cast<std::uint32_t>(sizeof(T));
    hdr.checksum = Fnv1a32(raw, sizeof(T));

    outBytes.resize(sizeof(BlobHeader) + sizeof(T));
    std::memcpy(outBytes.data(), &hdr, sizeof(BlobHeader));
    std::memcpy(outBytes.data() + sizeof(BlobHeader), raw, sizeof(T));
    return true;
}

template <typename T>
bool DeserializeBlob(BlobKind expectedKind, const std::uint8_t* data, std::size_t size,
                     T* outPayload) noexcept {
    if (!data || !outPayload || size != sizeof(BlobHeader) + sizeof(T)) {
        return false;
    }
    BlobHeader hdr{};
    std::memcpy(&hdr, data, sizeof(BlobHeader));
    if (hdr.magic != kBlobMagic ||
        hdr.version != kBlobVersion ||
        hdr.kind != static_cast<std::uint32_t>(expectedKind) ||
        hdr.payloadSize != static_cast<std::uint32_t>(sizeof(T))) {
        return false;
    }
    const std::uint8_t* payloadPtr = data + sizeof(BlobHeader);
    if (Fnv1a32(payloadPtr, sizeof(T)) != hdr.checksum) {
        return false;
    }
    std::memcpy(outPayload, payloadPtr, sizeof(T));
    return true;
}

} // namespace

// =========================================================================
// Lock-Free SV_Frame Pause / Single-Step Fence State
// =========================================================================

void SetServerPaused(bool paused) noexcept {
    PauseStateGuard guard;
    // Always clear any pending single-step on both pause and unpause transitions.
    g_stepPending.store(false, std::memory_order_release);
    const bool prev = g_serverPaused.exchange(paused, std::memory_order_acq_rel);
    if (paused && !prev) {
        g_pauseTransitions.fetch_add(1u, std::memory_order_relaxed);
    } else if (!paused && prev) {
        g_unpauseTransitions.fetch_add(1u, std::memory_order_relaxed);
    }
}

bool RequestSingleStep() noexcept {
    PauseStateGuard guard;
    if (!g_serverPaused.load(std::memory_order_acquire)) {
        return false;
    }
    bool expected = false;
    if (!g_stepPending.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return false;
    }
    g_stepsRequested.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

bool HasPendingStep() noexcept {
    PauseStateGuard guard;
    return g_serverPaused.load(std::memory_order_acquire) &&
           g_stepPending.load(std::memory_order_acquire);
}

bool ConsumeSingleStep() noexcept {
    PauseStateGuard guard;
    if (!g_serverPaused.load(std::memory_order_acquire)) {
        g_stepPending.store(false, std::memory_order_release);
        return false;
    }
    const bool wasPending = g_stepPending.exchange(false, std::memory_order_acq_rel);
    if (wasPending) {
        g_stepsExecuted.fetch_add(1u, std::memory_order_relaxed);
    }
    return wasPending;
}

void RecordStepExecuted() noexcept {
    g_stepsRequested.fetch_add(1u, std::memory_order_relaxed);
    g_stepsExecuted.fetch_add(1u, std::memory_order_relaxed);
}

void ResetAll() noexcept {
    // Unpause FIRST so SV_Frame can never remain wedged on map shutdown / disconnect.
    {
        PauseStateGuard guard;
        g_stepPending.store(false, std::memory_order_release);
        g_serverPaused.store(false, std::memory_order_release);
    }

    g_pauseTransitions.store(0u, std::memory_order_relaxed);
    g_unpauseTransitions.store(0u, std::memory_order_relaxed);
    g_stepsRequested.store(0u, std::memory_order_relaxed);
    g_stepsExecuted.store(0u, std::memory_order_relaxed);
    g_playerCaptures.store(0u, std::memory_order_relaxed);
    g_playerRestores.store(0u, std::memory_order_relaxed);
    g_actorCaptures.store(0u, std::memory_order_relaxed);
    g_actorRestores.store(0u, std::memory_order_relaxed);
    g_clockCaptures.store(0u, std::memory_order_relaxed);
    g_clockRestores.store(0u, std::memory_order_relaxed);

    try {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        g_playerSlots.clear();
        g_actorSlots.clear();
        g_clockSlots.clear();
    } catch (...) {
        // noexcept guarantee on shutdown path
    }
}

void RecordPlayerCapture() noexcept { g_playerCaptures.fetch_add(1u, std::memory_order_relaxed); }
void RecordPlayerRestore() noexcept { g_playerRestores.fetch_add(1u, std::memory_order_relaxed); }
void RecordActorCapture() noexcept  { g_actorCaptures.fetch_add(1u, std::memory_order_relaxed); }
void RecordActorRestore() noexcept  { g_actorRestores.fetch_add(1u, std::memory_order_relaxed); }
void RecordClockCapture() noexcept  { g_clockCaptures.fetch_add(1u, std::memory_order_relaxed); }
void RecordClockRestore() noexcept  { g_clockRestores.fetch_add(1u, std::memory_order_relaxed); }

SnapshotTelemetry GetTelemetry() noexcept {
    SnapshotTelemetry t{};
    t.paused             = IsServerPaused();
    t.pauseTransitions   = g_pauseTransitions.load(std::memory_order_relaxed);
    t.unpauseTransitions = g_unpauseTransitions.load(std::memory_order_relaxed);
    t.stepsRequested     = g_stepsRequested.load(std::memory_order_relaxed);
    t.stepsExecuted      = g_stepsExecuted.load(std::memory_order_relaxed);
    t.playerCaptures     = g_playerCaptures.load(std::memory_order_relaxed);
    t.playerRestores     = g_playerRestores.load(std::memory_order_relaxed);
    t.actorCaptures      = g_actorCaptures.load(std::memory_order_relaxed);
    t.actorRestores      = g_actorRestores.load(std::memory_order_relaxed);
    t.clockCaptures      = g_clockCaptures.load(std::memory_order_relaxed);
    t.clockRestores      = g_clockRestores.load(std::memory_order_relaxed);
    return t;
}

// =========================================================================
// Pure Snapshot Validation Helpers
// =========================================================================

bool ValidatePlayerSnapshot(const LmsePlayerSnapshot* snap, int maxClients) noexcept {
    if (!snap) return false;
    if (snap->structSize != sizeof(LmsePlayerSnapshot)) return false;
    if (maxClients <= 0 || maxClients > 18) return false;
    if (snap->clientNum < 0 || snap->clientNum >= maxClients) return false;
    if (!IsFiniteVec3(snap->origin)) return false;
    if (!IsFiniteVec3(snap->viewangles)) return false;
    if (!IsFiniteVec3(snap->velocity)) return false;
    if (!std::isfinite(snap->viewHeightCurrent)) return false;
    if (snap->maxHealth < 0) return false;
    if (snap->activeWeapon > 255u) return false;
    if (snap->heldWeaponCount > LMSE_SNAPSHOT_MAX_HELD_WEAPONS) return false;

    for (std::size_t i = 0u; i < LMSE_SNAPSHOT_MAX_CLIP_SLOTS; ++i) {
        if (snap->clipAmmo[i][0] < 0 || snap->clipAmmo[i][1] < 0) {
            return false;
        }
    }
    for (std::size_t i = 0u; i < LMSE_SNAPSHOT_MAX_STOCK_SLOTS; ++i) {
        if (snap->stockAmmo[i][0] < 0 || snap->stockAmmo[i][1] < 0) {
            return false;
        }
    }
    return true;
}

bool ValidateActorSnapshot(const LmseActorSnapshot* snap, int maxEntities) noexcept {
    if (!snap) return false;
    if (snap->structSize != sizeof(LmseActorSnapshot)) return false;
    if (maxEntities <= 0 || maxEntities > static_cast<int>(LMSE_SNAPSHOT_MAX_GENTITIES)) return false;
    if (snap->entNum < 0 || snap->entNum >= maxEntities) return false;
    if (!IsFiniteVec3(snap->origin)) return false;
    if (!IsFiniteVec3(snap->angles)) return false;
    if (!IsFiniteVec3(snap->goalPos)) return false;
    if (snap->maxHealth < 0) return false;
    if (snap->moveMode < 0 || snap->moveMode > 255) return false;
    return true;
}

bool ValidateClockSnapshot(const LmseClockSnapshot* snap) noexcept {
    if (!snap) return false;
    if (snap->structSize != sizeof(LmseClockSnapshot)) return false;
    if (snap->levelTime < 0 || snap->levelPreviousTime < 0) return false;
    if (snap->levelFramenum < 0 || snap->svsTime < 0) return false;
    if (snap->levelPreviousTime > snap->levelTime) return false;
    return true;
}

// =========================================================================
// Pure Memory-Buffer Capture / Restore Codec
// =========================================================================

bool CapturePlayerFromMemory(int clientNum,
                             const std::uint8_t* clientBuf, std::size_t clientBufSize,
                             const std::uint8_t* entBuf, std::size_t entBufSize,
                             LmsePlayerSnapshot* out) noexcept {
    if (!clientBuf || !entBuf || !out) return false;
    if (clientBufSize < offsets::kClientStride || entBufSize < offsets::kEntStride) return false;
    if (clientNum < 0 || clientNum >= 18) return false;

    std::memset(out, 0, sizeof(LmsePlayerSnapshot));
    out->structSize = static_cast<std::uint32_t>(sizeof(LmsePlayerSnapshot));
    out->clientNum  = clientNum;

    for (std::size_t i = 0u; i < 3u; ++i) {
        out->origin[i]     = ReadAt<float>(clientBuf, offsets::kPsOrigin + i * sizeof(float));
        out->viewangles[i] = ReadAt<float>(clientBuf, offsets::kPsViewAngles + i * sizeof(float));
        out->velocity[i]   = ReadAt<float>(clientBuf, offsets::kPsVelocity + i * sizeof(float));
    }

    out->pmFlags           = ReadAt<std::int32_t>(clientBuf, offsets::kPsPmFlags);
    out->viewHeightCurrent = ReadAt<float>(clientBuf, offsets::kPsViewHeightCurrent);
    out->health            = ReadAt<std::int32_t>(entBuf, offsets::kEntHealth);
    out->maxHealth         = ReadAt<std::int32_t>(entBuf, offsets::kEntMaxHealth);

    out->score             = ReadAt<std::int32_t>(clientBuf, offsets::kClientScore);
    out->kills             = ReadAt<std::int32_t>(clientBuf, offsets::kClientKills);
    out->downs             = ReadAt<std::int32_t>(clientBuf, offsets::kClientDowns);
    out->revives           = ReadAt<std::int32_t>(clientBuf, offsets::kClientRevives);
    out->headshots         = ReadAt<std::int32_t>(clientBuf, offsets::kClientHeadshots);

    out->perksMask0        = ReadAt<std::uint32_t>(clientBuf, offsets::kPsPerks0);
    out->activeWeapon      = static_cast<std::uint32_t>(ReadAt<std::uint8_t>(clientBuf, offsets::kPsWeapon));
    out->offHandIndex      = ReadAt<std::int32_t>(clientBuf, offsets::kPsOffHandIndex);
    out->weaponState       = ReadAt<std::int32_t>(clientBuf, offsets::kPsWeaponState);

    std::uint32_t heldCount = 0u;
    for (std::size_t i = 0u; i < LMSE_SNAPSHOT_MAX_HELD_WEAPONS; ++i) {
        const std::size_t off = offsets::kPsHeldWeapons + i * offsets::kPsHeldWeaponStride;
        const std::uint32_t weap = ReadAt<std::uint32_t>(clientBuf, off);
        out->heldWeapons[i] = weap;
        if (weap != 0u) {
            ++heldCount;
        }
    }
    out->heldWeaponCount = heldCount;

    for (std::size_t i = 0u; i < LMSE_SNAPSHOT_MAX_CLIP_SLOTS; ++i) {
        const std::size_t off = offsets::kPsAmmoInClip + i * offsets::kPsAmmoSlotStride;
        out->clipAmmo[i][0] = ReadAt<std::int32_t>(clientBuf, off);
        out->clipAmmo[i][1] = ReadAt<std::int32_t>(clientBuf, off + sizeof(std::int32_t));
    }

    for (std::size_t i = 0u; i < LMSE_SNAPSHOT_MAX_STOCK_SLOTS; ++i) {
        const std::size_t off = offsets::kPsAmmoNotInClip + i * offsets::kPsAmmoSlotStride;
        out->stockAmmo[i][0] = ReadAt<std::int32_t>(clientBuf, off);
        out->stockAmmo[i][1] = ReadAt<std::int32_t>(clientBuf, off + sizeof(std::int32_t));
    }

    return ValidatePlayerSnapshot(out, 18);
}

bool RestorePlayerToMemory(const LmsePlayerSnapshot* in,
                           std::uint8_t* clientBuf, std::size_t clientBufSize,
                           std::uint8_t* entBuf, std::size_t entBufSize,
                           bool writeOriginAndAnglesDirectly) noexcept {
    if (!ValidatePlayerSnapshot(in, 18)) return false;
    if (!clientBuf || !entBuf) return false;
    if (clientBufSize < offsets::kClientStride || entBufSize < offsets::kEntStride) return false;

    if (writeOriginAndAnglesDirectly) {
        for (std::size_t i = 0u; i < 3u; ++i) {
            WriteAt<float>(clientBuf, offsets::kPsOrigin + i * sizeof(float), in->origin[i]);
            WriteAt<float>(entBuf, offsets::kEntCurrentOrigin + i * sizeof(float), in->origin[i]);
            WriteAt<float>(clientBuf, offsets::kPsViewAngles + i * sizeof(float), in->viewangles[i]);
            WriteAt<float>(entBuf, offsets::kEntCurrentAngles + i * sizeof(float), in->viewangles[i]);
        }
    }

    // Set EF_TELEPORT_BIT (0x2) on pose restore to suppress interpolation smear.
    std::int32_t eFlags = ReadAt<std::int32_t>(clientBuf, offsets::kPsEFlags);
    eFlags |= offsets::kEfTeleportBit;
    WriteAt<std::int32_t>(clientBuf, offsets::kPsEFlags, eFlags);

    for (std::size_t i = 0u; i < 3u; ++i) {
        WriteAt<float>(clientBuf, offsets::kPsVelocity + i * sizeof(float), in->velocity[i]);
    }

    WriteAt<std::int32_t>(clientBuf, offsets::kPsPmFlags, in->pmFlags);
    WriteAt<float>(clientBuf, offsets::kPsViewHeightCurrent, in->viewHeightCurrent);

    // Mirror health to both gentity_s::health (+0x184) and ps.stats[0] (+0x1C4).
    WriteAt<std::int32_t>(entBuf, offsets::kEntHealth, in->health);
    WriteAt<std::int32_t>(clientBuf, offsets::kPsStatsHealth, in->health);
    WriteAt<std::int32_t>(entBuf, offsets::kEntMaxHealth, in->maxHealth);

    WriteAt<std::int32_t>(clientBuf, offsets::kClientScore, in->score);
    WriteAt<std::int32_t>(clientBuf, offsets::kClientKills, in->kills);
    WriteAt<std::int32_t>(clientBuf, offsets::kClientDowns, in->downs);
    WriteAt<std::int32_t>(clientBuf, offsets::kClientRevives, in->revives);
    WriteAt<std::int32_t>(clientBuf, offsets::kClientHeadshots, in->headshots);

    // Mirror perksMask0 to both ps.perks[0] (+0x4FC) and gclient.sess.cs.perks[0] (+0x1B64).
    WriteAt<std::uint32_t>(clientBuf, offsets::kPsPerks0, in->perksMask0);
    WriteAt<std::uint32_t>(clientBuf, offsets::kClientSessPerks0, in->perksMask0);

    WriteAt<std::uint8_t>(clientBuf, offsets::kPsWeapon, static_cast<std::uint8_t>(in->activeWeapon & 0xFFu));
    WriteAt<std::int32_t>(clientBuf, offsets::kPsOffHandIndex, in->offHandIndex);
    WriteAt<std::int32_t>(clientBuf, offsets::kPsWeaponState, in->weaponState);

    for (std::size_t i = 0u; i < LMSE_SNAPSHOT_MAX_HELD_WEAPONS; ++i) {
        const std::size_t off = offsets::kPsHeldWeapons + i * offsets::kPsHeldWeaponStride;
        WriteAt<std::uint32_t>(clientBuf, off, in->heldWeapons[i]);
    }

    for (std::size_t i = 0u; i < LMSE_SNAPSHOT_MAX_CLIP_SLOTS; ++i) {
        const std::size_t off = offsets::kPsAmmoInClip + i * offsets::kPsAmmoSlotStride;
        WriteAt<std::int32_t>(clientBuf, off, in->clipAmmo[i][0]);
        WriteAt<std::int32_t>(clientBuf, off + sizeof(std::int32_t), in->clipAmmo[i][1]);
    }

    for (std::size_t i = 0u; i < LMSE_SNAPSHOT_MAX_STOCK_SLOTS; ++i) {
        const std::size_t off = offsets::kPsAmmoNotInClip + i * offsets::kPsAmmoSlotStride;
        WriteAt<std::int32_t>(clientBuf, off, in->stockAmmo[i][0]);
        WriteAt<std::int32_t>(clientBuf, off + sizeof(std::int32_t), in->stockAmmo[i][1]);
    }

    return true;
}

bool CaptureActorFromMemory(int entNum,
                            const std::uint8_t* entBuf, std::size_t entBufSize,
                            const std::uint8_t* actorBuf, std::size_t actorBufSize,
                            const std::uint8_t* sentientBuf, std::size_t sentientBufSize,
                            bool isFrozen,
                            LmseActorSnapshot* out) noexcept {
    if (!entBuf || !out) return false;
    if (entBufSize < offsets::kEntStride) return false;
    if (entNum < 0 || entNum >= static_cast<int>(LMSE_SNAPSHOT_MAX_GENTITIES)) return false;
    if (ReadAt<std::uint8_t>(entBuf, offsets::kEntInUse) == 0u) return false;

    std::memset(out, 0, sizeof(LmseActorSnapshot));
    out->structSize = static_cast<std::uint32_t>(sizeof(LmseActorSnapshot));
    out->entNum     = entNum;
    out->inuse      = 1;
    out->eType      = static_cast<std::int32_t>(ReadAt<std::int16_t>(entBuf, offsets::kEntEType));

    for (std::size_t i = 0u; i < 3u; ++i) {
        out->origin[i] = ReadAt<float>(entBuf, offsets::kEntCurrentOrigin + i * sizeof(float));
        out->angles[i] = ReadAt<float>(entBuf, offsets::kEntCurrentAngles + i * sizeof(float));
    }

    out->health    = ReadAt<std::int32_t>(entBuf, offsets::kEntHealth);
    out->maxHealth = ReadAt<std::int32_t>(entBuf, offsets::kEntMaxHealth);

    if (actorBuf && actorBufSize >= offsets::kActorMinBufferSize) {
        out->moveMode = static_cast<std::int32_t>(ReadAt<std::uint8_t>(actorBuf, offsets::kActorMoveMode));
        out->animMode = ReadAt<std::int32_t>(actorBuf, offsets::kActorAnimMode);

        std::uint32_t level = ReadAt<std::uint32_t>(actorBuf, offsets::kActorStateLevel);
        if (level >= offsets::kActorMaxStateLevels) {
            level = 0u;
        }
        out->activeState = ReadAt<std::int32_t>(actorBuf, offsets::kActorEState + level * sizeof(std::int32_t));

        for (std::size_t i = 0u; i < 3u; ++i) {
            out->goalPos[i] = ReadAt<float>(actorBuf, offsets::kActorScriptGoalPos + i * sizeof(float));
        }
    }

    if (sentientBuf && sentientBufSize >= offsets::kSentientMinBufferSize) {
        const std::uint32_t claimedPtr = ReadAt<std::uint32_t>(sentientBuf, offsets::kSentientClaimedNode);
        out->hasClaimedNode = (claimedPtr != 0u) ? 1 : 0;
    }

    out->frozen = isFrozen ? 1 : 0;
    return ValidateActorSnapshot(out);
}

bool RestoreActorToMemory(const LmseActorSnapshot* in,
                          std::uint8_t* entBuf, std::size_t entBufSize,
                          std::uint8_t* actorBuf, std::size_t actorBufSize) noexcept {
    if (!ValidateActorSnapshot(in)) return false;
    if (!entBuf || entBufSize < offsets::kEntStride) return false;
    if (ReadAt<std::uint8_t>(entBuf, offsets::kEntInUse) == 0u) return false;

    for (std::size_t i = 0u; i < 3u; ++i) {
        WriteAt<float>(entBuf, offsets::kEntCurrentOrigin + i * sizeof(float), in->origin[i]);
        WriteAt<float>(entBuf, offsets::kEntCurrentAngles + i * sizeof(float), in->angles[i]);
    }

    WriteAt<std::int32_t>(entBuf, offsets::kEntHealth, in->health);
    WriteAt<std::int32_t>(entBuf, offsets::kEntMaxHealth, in->maxHealth);

    if (actorBuf && actorBufSize >= offsets::kActorMinBufferSize) {
        WriteAt<std::uint8_t>(actorBuf, offsets::kActorMoveMode,
                              static_cast<std::uint8_t>(in->moveMode & 0xFF));
        WriteAt<std::int32_t>(actorBuf, offsets::kActorAnimMode, in->animMode);

        std::uint32_t level = ReadAt<std::uint32_t>(actorBuf, offsets::kActorStateLevel);
        if (level >= offsets::kActorMaxStateLevels) {
            level = 0u;
            WriteAt<std::uint32_t>(actorBuf, offsets::kActorStateLevel, level);
        }
        WriteAt<std::int32_t>(actorBuf, offsets::kActorEState + level * sizeof(std::int32_t),
                              in->activeState);

        for (std::size_t i = 0u; i < 3u; ++i) {
            WriteAt<float>(actorBuf, offsets::kActorScriptGoalPos + i * sizeof(float), in->goalPos[i]);
            WriteAt<float>(actorBuf, offsets::kActorPathGoalPos + i * sizeof(float), in->goalPos[i]);
        }
    }

    return true;
}

bool CaptureClockFromPointers(const ClockMemoryPointers& ptrs,
                              LmseClockSnapshot* out) noexcept {
    if (!out || !ptrs.levelTime || !ptrs.levelPreviousTime ||
        !ptrs.levelFramenum || !ptrs.svsTime || !ptrs.rngSeed) {
        return false;
    }

    std::memset(out, 0, sizeof(LmseClockSnapshot));
    out->structSize        = static_cast<std::uint32_t>(sizeof(LmseClockSnapshot));
    out->levelTime         = *ptrs.levelTime;
    out->levelPreviousTime = *ptrs.levelPreviousTime;
    out->levelFramenum     = *ptrs.levelFramenum;
    out->svsTime           = *ptrs.svsTime;
    out->rngSeed           = *ptrs.rngSeed;

    return ValidateClockSnapshot(out);
}

bool RestoreClockToPointers(const LmseClockSnapshot* in,
                            const ClockMemoryPointers& ptrs) noexcept {
    if (!ValidateClockSnapshot(in)) return false;
    if (!ptrs.levelTime || !ptrs.levelPreviousTime ||
        !ptrs.levelFramenum || !ptrs.svsTime || !ptrs.rngSeed) {
        return false;
    }

    const std::int32_t frameTime = in->levelTime - in->levelPreviousTime;

    *ptrs.levelFramenum     = in->levelFramenum;
    *ptrs.levelTime         = in->levelTime;
    *ptrs.levelPreviousTime = in->levelPreviousTime;
    if (ptrs.levelFrameTime) *ptrs.levelFrameTime = frameTime;
    if (ptrs.bgTimeCur)      *ptrs.bgTimeCur      = in->levelTime;
    if (ptrs.bgTimeDup)      *ptrs.bgTimeDup      = in->levelTime;
    if (ptrs.bgFrameTime)    *ptrs.bgFrameTime    = frameTime;
    *ptrs.svsTime           = in->svsTime;
    *ptrs.rngSeed           = in->rngSeed;
    return true;
}

// =========================================================================
// Portable JSON & Binary Serialization Helpers
// =========================================================================

std::string SerializePlayerSnapshotJson(const LmsePlayerSnapshot& s) {
    static constexpr const char* kFmt =
        "{\"clientNum\":%d,"
        "\"origin\":[%.3f,%.3f,%.3f],"
        "\"viewangles\":[%.3f,%.3f,%.3f],"
        "\"velocity\":[%.3f,%.3f,%.3f],"
        "\"pmFlags\":%d,\"viewHeightCurrent\":%.3f,"
        "\"health\":%d,\"maxHealth\":%d,"
        "\"score\":%d,\"kills\":%d,\"downs\":%d,\"revives\":%d,\"headshots\":%d,"
        "\"perksMask0\":%u,\"activeWeapon\":%u,\"offHandIndex\":%d,"
        "\"weaponState\":%d,\"heldWeaponCount\":%u}";
    const int needed = std::snprintf(
        nullptr, 0u, kFmt,
        s.clientNum,
        SafeJsonDouble(s.origin[0]), SafeJsonDouble(s.origin[1]), SafeJsonDouble(s.origin[2]),
        SafeJsonDouble(s.viewangles[0]), SafeJsonDouble(s.viewangles[1]), SafeJsonDouble(s.viewangles[2]),
        SafeJsonDouble(s.velocity[0]), SafeJsonDouble(s.velocity[1]), SafeJsonDouble(s.velocity[2]),
        s.pmFlags, SafeJsonDouble(s.viewHeightCurrent),
        s.health, s.maxHealth,
        s.score, s.kills, s.downs, s.revives, s.headshots,
        s.perksMask0, s.activeWeapon, s.offHandIndex,
        s.weaponState, s.heldWeaponCount);
    if (needed <= 0) return "{}";
    std::string out(static_cast<std::size_t>(needed), '\0');
    std::snprintf(
        out.data(), out.size() + 1u, kFmt,
        s.clientNum,
        SafeJsonDouble(s.origin[0]), SafeJsonDouble(s.origin[1]), SafeJsonDouble(s.origin[2]),
        SafeJsonDouble(s.viewangles[0]), SafeJsonDouble(s.viewangles[1]), SafeJsonDouble(s.viewangles[2]),
        SafeJsonDouble(s.velocity[0]), SafeJsonDouble(s.velocity[1]), SafeJsonDouble(s.velocity[2]),
        s.pmFlags, SafeJsonDouble(s.viewHeightCurrent),
        s.health, s.maxHealth,
        s.score, s.kills, s.downs, s.revives, s.headshots,
        s.perksMask0, s.activeWeapon, s.offHandIndex,
        s.weaponState, s.heldWeaponCount);
    return out;
}

std::string SerializeActorSnapshotJson(const LmseActorSnapshot& s) {
    static constexpr const char* kFmt =
        "{\"entNum\":%d,\"inuse\":%d,\"eType\":%d,"
        "\"origin\":[%.3f,%.3f,%.3f],"
        "\"angles\":[%.3f,%.3f,%.3f],"
        "\"health\":%d,\"maxHealth\":%d,"
        "\"moveMode\":%d,\"animMode\":%d,\"activeState\":%d,"
        "\"goalPos\":[%.3f,%.3f,%.3f],"
        "\"hasClaimedNode\":%d,\"frozen\":%d}";
    const int needed = std::snprintf(
        nullptr, 0u, kFmt,
        s.entNum, s.inuse, s.eType,
        SafeJsonDouble(s.origin[0]), SafeJsonDouble(s.origin[1]), SafeJsonDouble(s.origin[2]),
        SafeJsonDouble(s.angles[0]), SafeJsonDouble(s.angles[1]), SafeJsonDouble(s.angles[2]),
        s.health, s.maxHealth,
        s.moveMode, s.animMode, s.activeState,
        SafeJsonDouble(s.goalPos[0]), SafeJsonDouble(s.goalPos[1]), SafeJsonDouble(s.goalPos[2]),
        s.hasClaimedNode, s.frozen);
    if (needed <= 0) return "{}";
    std::string out(static_cast<std::size_t>(needed), '\0');
    std::snprintf(
        out.data(), out.size() + 1u, kFmt,
        s.entNum, s.inuse, s.eType,
        SafeJsonDouble(s.origin[0]), SafeJsonDouble(s.origin[1]), SafeJsonDouble(s.origin[2]),
        SafeJsonDouble(s.angles[0]), SafeJsonDouble(s.angles[1]), SafeJsonDouble(s.angles[2]),
        s.health, s.maxHealth,
        s.moveMode, s.animMode, s.activeState,
        SafeJsonDouble(s.goalPos[0]), SafeJsonDouble(s.goalPos[1]), SafeJsonDouble(s.goalPos[2]),
        s.hasClaimedNode, s.frozen);
    return out;
}

std::string SerializeClockSnapshotJson(const LmseClockSnapshot& s) {
    char buf[256];
    std::snprintf(buf, sizeof(buf),
        "{\"levelTime\":%d,\"levelPreviousTime\":%d,\"levelFramenum\":%d,"
        "\"svsTime\":%d,\"rngSeed\":%u}",
        s.levelTime, s.levelPreviousTime, s.levelFramenum, s.svsTime, s.rngSeed);
    return std::string(buf);
}

bool SerializePlayerSnapshotBytes(const LmsePlayerSnapshot& snap,
                                  std::vector<std::uint8_t>& outBytes) {
    if (!ValidatePlayerSnapshot(&snap, 18)) return false;
    return SerializeBlob(BlobKind::Player, snap, outBytes);
}

bool DeserializePlayerSnapshotBytes(const std::uint8_t* data, std::size_t size,
                                    LmsePlayerSnapshot* outSnap) noexcept {
    LmsePlayerSnapshot tmp{};
    if (!DeserializeBlob(BlobKind::Player, data, size, &tmp)) return false;
    if (!ValidatePlayerSnapshot(&tmp, 18)) return false;
    *outSnap = tmp;
    return true;
}

bool SerializeActorSnapshotBytes(const LmseActorSnapshot& snap,
                                 std::vector<std::uint8_t>& outBytes) {
    if (!ValidateActorSnapshot(&snap)) return false;
    return SerializeBlob(BlobKind::Actor, snap, outBytes);
}

bool DeserializeActorSnapshotBytes(const std::uint8_t* data, std::size_t size,
                                   LmseActorSnapshot* outSnap) noexcept {
    LmseActorSnapshot tmp{};
    if (!DeserializeBlob(BlobKind::Actor, data, size, &tmp)) return false;
    if (!ValidateActorSnapshot(&tmp)) return false;
    *outSnap = tmp;
    return true;
}

bool SerializeClockSnapshotBytes(const LmseClockSnapshot& snap,
                                 std::vector<std::uint8_t>& outBytes) {
    if (!ValidateClockSnapshot(&snap)) return false;
    return SerializeBlob(BlobKind::Clock, snap, outBytes);
}

bool DeserializeClockSnapshotBytes(const std::uint8_t* data, std::size_t size,
                                   LmseClockSnapshot* outSnap) noexcept {
    LmseClockSnapshot tmp{};
    if (!DeserializeBlob(BlobKind::Clock, data, size, &tmp)) return false;
    if (!ValidateClockSnapshot(&tmp)) return false;
    *outSnap = tmp;
    return true;
}

// =========================================================================
// Named In-Memory Snapshot Slot Store
// =========================================================================

bool StorePlayerSlot(std::string_view slotKey, const LmsePlayerSnapshot& snap) {
    if (slotKey.empty() || !ValidatePlayerSnapshot(&snap, 18)) return false;
    std::lock_guard<std::mutex> lock(g_slotMutex);
    const std::string key(slotKey);
    if (g_playerSlots.find(key) == g_playerSlots.end() && g_playerSlots.size() >= kMaxStoredSlots) {
        return false;
    }
    g_playerSlots[key] = snap;
    return true;
}

bool LoadPlayerSlot(std::string_view slotKey, LmsePlayerSnapshot& outSnap) {
    if (slotKey.empty()) return false;
    std::lock_guard<std::mutex> lock(g_slotMutex);
    const auto it = g_playerSlots.find(std::string(slotKey));
    if (it == g_playerSlots.end()) return false;
    outSnap = it->second;
    return true;
}

bool StoreActorSlot(std::string_view slotKey, const LmseActorSnapshot& snap) {
    if (slotKey.empty() || !ValidateActorSnapshot(&snap)) return false;
    std::lock_guard<std::mutex> lock(g_slotMutex);
    const std::string key(slotKey);
    if (g_actorSlots.find(key) == g_actorSlots.end() && g_actorSlots.size() >= kMaxStoredSlots) {
        return false;
    }
    g_actorSlots[key] = snap;
    return true;
}

bool LoadActorSlot(std::string_view slotKey, LmseActorSnapshot& outSnap) {
    if (slotKey.empty()) return false;
    std::lock_guard<std::mutex> lock(g_slotMutex);
    const auto it = g_actorSlots.find(std::string(slotKey));
    if (it == g_actorSlots.end()) return false;
    outSnap = it->second;
    return true;
}

bool StoreClockSlot(std::string_view slotKey, const LmseClockSnapshot& snap) {
    if (slotKey.empty() || !ValidateClockSnapshot(&snap)) return false;
    std::lock_guard<std::mutex> lock(g_slotMutex);
    const std::string key(slotKey);
    if (g_clockSlots.find(key) == g_clockSlots.end() && g_clockSlots.size() >= kMaxStoredSlots) {
        return false;
    }
    g_clockSlots[key] = snap;
    return true;
}

bool LoadClockSlot(std::string_view slotKey, LmseClockSnapshot& outSnap) {
    if (slotKey.empty()) return false;
    std::lock_guard<std::mutex> lock(g_slotMutex);
    const auto it = g_clockSlots.find(std::string(slotKey));
    if (it == g_clockSlots.end()) return false;
    outSnap = it->second;
    return true;
}

} // namespace se::snapshot
