#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace se::gameplay {
struct MovePhysicsProfile;
}

namespace se::netvars {

// =========================================================================
// Protocol Constants & Bounded Caps
// =========================================================================

inline constexpr const char* kNetVarChannel = "__lmse_nv";
inline constexpr const char* kHandshakeChannel = "__lmse_hs";
inline constexpr const char* kAbilityChannel = "__lmse_ab";

inline constexpr int kGlobalEntNum = -1;
inline constexpr int kMinEntNum = 0;
inline constexpr int kMaxEntNum = 1023;
inline constexpr int kMaxCoopClients = 4;

inline constexpr std::size_t kMaxNetVars = 4096u;
inline constexpr std::size_t kMaxKeyBytes = 128u;
inline constexpr std::size_t kMaxStringValueBytes = 512u;
inline constexpr std::size_t kMaxTombstones = 8192u;
inline constexpr std::size_t kMaxPhysicsZones = 64u;
inline constexpr std::size_t kDefaultMaxPayloadBytes = 60000u; // Safely below Wave 9 65,536-byte cap

inline constexpr int kServerInstance = 0;
inline constexpr int kClientInstance = 1;

// =========================================================================
// NetVar Value Model
// =========================================================================

enum class ValueType : std::uint8_t {
    Undefined = 0,
    Bool = 1,
    Int = 2,
    Float = 3,
    String = 4,
    Vec3 = 5
};

struct NetVarValue {
    ValueType type = ValueType::Undefined;
    bool boolVal = false;
    std::int64_t intVal = 0;
    double floatVal = 0.0;
    std::string strVal;
    std::array<float, 3> vec3Val{0.0f, 0.0f, 0.0f};

    static NetVarValue MakeUndefined() { return NetVarValue{}; }
    static NetVarValue MakeBool(bool v) {
        NetVarValue out;
        out.type = ValueType::Bool;
        out.boolVal = v;
        return out;
    }
    static NetVarValue MakeInt(std::int64_t v) {
        NetVarValue out;
        out.type = ValueType::Int;
        out.intVal = v;
        return out;
    }
    static NetVarValue MakeFloat(double v) {
        NetVarValue out;
        out.type = ValueType::Float;
        out.floatVal = v;
        return out;
    }
    static NetVarValue MakeString(std::string v) {
        NetVarValue out;
        out.type = ValueType::String;
        out.strVal = std::move(v);
        return out;
    }
    static NetVarValue MakeVec3(float x, float y, float z) {
        NetVarValue out;
        out.type = ValueType::Vec3;
        out.vec3Val = {x, y, z};
        return out;
    }

    bool Equals(const NetVarValue& other) const noexcept;
    bool operator==(const NetVarValue& other) const noexcept { return Equals(other); }
    bool operator!=(const NetVarValue& other) const noexcept { return !Equals(other); }
};

struct NetVarChangeEvent {
    int entNum = kGlobalEntNum;
    std::string key;
    NetVarValue oldVal;
    NetVarValue newVal;
    std::uint64_t revision = 0u;
    bool deleted = false;
};

enum class ApplyStatus : std::uint8_t {
    Applied = 0,
    DuplicateIgnored = 1,
    NeedsFullResync = 2,
    Malformed = 3
};

// =========================================================================
// Validation Helpers
// =========================================================================

bool IsValidScope(int entNum) noexcept;
bool IsValidKey(std::string_view key) noexcept;
bool IsValidValue(const NetVarValue& val) noexcept;
bool MatchesKeyFilter(std::string_view filter, std::string_view key) noexcept;

// =========================================================================
// Replicated NetVar State Store (Authoritative Host or Replicated Client)
// =========================================================================

class NetVarStore {
public:
    NetVarStore() = default;

    // Lock-free atomic fast-paths (zero overhead when inactive / clean)
    bool HasActiveState() const noexcept { return active_.load(std::memory_order_acquire); }
    bool HasDirtyDelta() const noexcept { return dirty_.load(std::memory_order_acquire); }

    bool Set(int entNum, std::string_view key, const NetVarValue& val,
             NetVarChangeEvent* outEvent = nullptr);
    bool Get(int entNum, std::string_view key, NetVarValue& outVal,
             std::uint64_t* outRevision = nullptr) const;
    bool Has(int entNum, std::string_view key) const;
    bool Delete(int entNum, std::string_view key, NetVarChangeEvent* outEvent = nullptr);
    std::size_t ClearScope(int entNum, std::vector<NetVarChangeEvent>* outEvents = nullptr);
    std::size_t ClearAllScopes(std::vector<NetVarChangeEvent>* outEvents = nullptr);

    // Compact JSON delta & full snapshot encoding (fits inside Wave 9 64 KiB NetBus)
    bool BuildDeltaPayload(std::uint64_t sinceRevision, std::string& outPayload,
                           std::uint64_t& outNewRevision,
                           std::size_t maxPayloadBytes = kDefaultMaxPayloadBytes) const;

    bool BuildFullSnapshotPayload(std::string& outPayload, std::uint64_t& outRevision,
                                  std::size_t maxPayloadBytes = kDefaultMaxPayloadBytes) const;

    bool BuildFullSnapshotPages(std::vector<std::string>& outPayloads,
                                std::uint64_t& outRevision,
                                std::size_t maxPayloadBytes = kDefaultMaxPayloadBytes) const;

    // Client-side payload application returning exact changed events
    bool ApplyIncomingPayload(std::string_view payload,
                              std::vector<NetVarChangeEvent>& outChanges);
    ApplyStatus ApplyIncomingPayloadEx(std::string_view payload,
                                       std::vector<NetVarChangeEvent>& outChanges);

    std::uint64_t CurrentRevision() const noexcept;
    std::uint64_t LastFlushedRevision() const noexcept;
    void MarkFlushed(std::uint64_t rev) noexcept;
    std::size_t VarCount() const;
    std::size_t TombstoneCount() const;

    void Reset();

private:
    struct VarKey {
        int entNum = kGlobalEntNum;
        std::string key;
        bool operator==(const VarKey& o) const noexcept {
            return entNum == o.entNum && key == o.key;
        }
    };

    struct VarKeyHash {
        std::size_t operator()(const VarKey& k) const noexcept;
    };

    struct VarEntry {
        NetVarValue value;
        std::uint64_t revision = 0u;
    };

    struct Tombstone {
        int entNum = kGlobalEntNum;
        std::string key;
        std::uint64_t revision = 0u;
    };

    void PruneTombstonesLocked();
    void EraseTombstoneLocked(int entNum, std::string_view key);
    void RecordTombstoneLocked(int entNum, std::string key, std::uint64_t rev);
    void RefreshAtomicFlagsLocked() noexcept;
    bool BuildFullSnapshotPagesLocked(std::vector<std::string>& outPayloads,
                                      std::uint64_t& outRevision,
                                      std::size_t maxPayloadBytes) const;
    void ResetSnapshotTrackingLocked() noexcept;

    mutable std::mutex mutex_;
    std::unordered_map<VarKey, VarEntry, VarKeyHash> vars_;
    std::vector<Tombstone> tombstones_;
    std::uint64_t stateRevision_ = 0u;
    std::uint64_t appliedRevision_ = 0u;
    std::uint64_t lastFlushedRevision_ = 0u;
    std::uint64_t oldestRetainedTombstoneRev_ = 0u;

    // Multi-page snapshot receive tracking (client-side)
    bool snapshotInProgress_ = false;
    std::uint64_t snapshotBaseRev_ = 0u;
    std::uint32_t snapshotExpectedPages_ = 0u;
    std::vector<std::uint8_t> snapshotReceivedPages_;
    std::uint32_t snapshotReceivedCount_ = 0u;
    std::uint32_t snapshotInterleavedDeltas_ = 0u;
    std::vector<Tombstone> snapshotPendingDeletes_;

    // Multi-page fallback cache when tombstone history wraps on >60 KiB stores
    mutable std::uint64_t tombstoneFallbackSnapRev_ = 0u;
    mutable std::uint64_t tombstoneFallbackExpectedSinceRev_ = 0u;
    mutable std::size_t tombstoneFallbackMaxBytes_ = 0u;
    mutable std::size_t tombstoneFallbackNextPage_ = 0u;
    mutable std::vector<std::string> tombstoneFallbackPages_;

    std::atomic<bool> active_{false};
    std::atomic<bool> dirty_{false};
};

// Resync request wire helpers for client gap recovery on __lmse_nv
std::string BuildResyncRequestPayload(std::uint64_t clientRevision);
bool ParseResyncRequestPayload(std::string_view payload, std::uint64_t& outClientRevision);

// =========================================================================
// Co-op Join Version, Mod & Plugin Handshake
// =========================================================================

struct HandshakeInfo {
    std::string lmse_version;
    std::uint32_t api_version = 0u;
    std::string mod_name;
    std::string mod_version;
    std::string plugins_digest;
};

struct HandshakeResult {
    bool verified = false;
    bool compatible = false;
    std::string mismatch_reason;
    HandshakeInfo peer_info;
};

void EvaluateHandshake(const HandshakeInfo& host, const HandshakeInfo& client,
                       HandshakeResult& out);

std::string ComputePluginsDigest(
    const std::vector<std::pair<std::string, std::string>>& pluginNamesAndSha256);

bool BuildHandshakePayload(const HandshakeInfo& info, bool isResponse,
                           bool compatible, std::string_view reason,
                           std::string& outPayload);
bool ParseHandshakePayload(std::string_view payload, HandshakeInfo& outInfo,
                           bool& outIsResponse, bool& outCompatible,
                           std::string& outReason);

// Per-client handshake registry (clients 0..3)
void SetLocalHandshakeInfo(const HandshakeInfo& info);
HandshakeInfo GetLocalHandshakeInfo();
HandshakeResult RecordClientHandshake(int clientNum, const HandshakeInfo& clientInfo);
void SetClientHandshakeResult(int clientNum, const HandshakeResult& res);
bool GetClientHandshakeStatus(int clientNum, HandshakeResult& out);
void ClearClientHandshake(int clientNum);
void ClearAllHandshakes();

// =========================================================================
// Predicted Ability Config & Physics Zones Replication (BG_Pmove v2)
// =========================================================================

struct AbilityPmoveConfig {
    bool enabled = false;
    float airAccel = 0.0f;
    float airSpeedCap = 30.0f;
    float groundFrictionScale = 1.0f;
    float stopSpeed = -1.0f;
    bool jumpSlowdownDisable = false;
    bool autoBhop = false;
    bool surfEnabled = false;
    bool crouchSlideEnabled = false;
    float slideBoostSpeed = 320.0f;
    float slideFrictionScale = 0.25f;
    float slideMinSpeed = 120.0f;
    int slideDurationMs = 750;
    int doubleJumpMax = 0;
    float doubleJumpVelocity = 270.0f;
    float gravityScale = 1.0f;
    bool hasGravityVec = false;
    std::array<float, 3> gravityVec{0.0f, 0.0f, -800.0f};
    float moveSpeedScale = 1.0f;
    bool dynamicMantle = false;
    float mantleMaxHeight = 64.0f;
    float mantleMinHeight = 18.0f;
    float mantleRange = 44.0f;
    float mantleSpeed = 220.0f;

    // BG_Pmove v2 predicted abilities
    bool dashEnabled = false;
    float dashSpeed = 650.0f;
    int dashDurationMs = 180;
    int dashCooldownMs = 1500;
    bool wallrunEnabled = false;
    float wallrunSpeed = 340.0f;
    float wallrunGravityScale = 0.15f;
    int wallrunMaxDurationMs = 2000;
    bool grappleEnabled = false;
    float grappleMaxRange = 900.0f;
    float grapplePullSpeed = 750.0f;
    bool jetpackEnabled = false;
    float jetpackThrust = 900.0f;
    float jetpackMaxFuel = 100.0f;

    bool Equals(const AbilityPmoveConfig& other) const noexcept;
    bool operator==(const AbilityPmoveConfig& other) const noexcept { return Equals(other); }
    bool operator!=(const AbilityPmoveConfig& other) const noexcept { return !Equals(other); }
};

enum class PhysicsZoneShape : std::uint8_t {
    Box = 0,
    Sphere = 1,
    Cylinder = 2
};

struct PhysicsZoneConfig {
    std::string id;
    PhysicsZoneShape shape = PhysicsZoneShape::Box;
    std::array<float, 3> mins{0.0f, 0.0f, 0.0f};
    std::array<float, 3> maxs{0.0f, 0.0f, 0.0f};
    float gravityScale = 1.0f;
    bool hasGravityVec = false;
    std::array<float, 3> gravityVec{0.0f, 0.0f, -800.0f};
    float frictionScale = 1.0f;
    float airAccelOverride = -1.0f;
    float speedScale = 1.0f;
    std::array<float, 3> pushVelocity{0.0f, 0.0f, 0.0f};
    bool enabled = true;

    bool Equals(const PhysicsZoneConfig& other) const noexcept;
    bool operator==(const PhysicsZoneConfig& other) const noexcept { return Equals(other); }
    bool operator!=(const PhysicsZoneConfig& other) const noexcept { return !Equals(other); }
};

struct AbilitySyncState {
    std::uint64_t revision = 0u;
    AbilityPmoveConfig globalConfig{};
    std::unordered_map<int, AbilityPmoveConfig> perClientConfigs;
    std::vector<PhysicsZoneConfig> zones;

    bool EqualsConfig(const AbilitySyncState& other) const noexcept;
};

bool BuildAbilitySyncPayload(const AbilitySyncState& state, std::string& outPayload,
                             std::size_t maxPayloadBytes = kDefaultMaxPayloadBytes);
bool ApplyAbilitySyncPayload(std::string_view payload, AbilitySyncState& outState);

AbilityPmoveConfig AbilityConfigFromGameplayProfile(
    const se::gameplay::MovePhysicsProfile& prof);
void ApplyAbilityConfigToGameplay(const AbilityPmoveConfig& cfg, int clientNum);

// Global ability sync state & dirty tracker
void SetActiveAbilitySyncState(const AbilitySyncState& state, bool markDirty = true);
AbilitySyncState GetActiveAbilitySyncState();
bool HasDirtyAbilitySync() noexcept;
bool ConsumeDirtyAbilitySyncPayload(std::string& outPayload);
bool BuildCurrentAbilitySyncPayload(std::string& outPayload);

// =========================================================================
// Script Change Listener Registry
// =========================================================================

struct ChangeListener {
    std::uint32_t id = 0u;
    int inst = kServerInstance;
    std::uint32_t funcHandle = 0u;
    std::string keyFilter;
};

std::uint32_t AddChangeListener(int inst, std::uint32_t funcHandle,
                                std::string_view keyFilter = "");
bool RemoveChangeListener(std::uint32_t id);
bool HasChangeListeners(int inst) noexcept;
std::vector<ChangeListener> SnapshotChangeListeners(int inst, std::string_view key);
void ClearChangeListeners(int inst);

// =========================================================================
// Global Store Accessors & Lifecycle Reset
// =========================================================================

NetVarStore& ServerStore();
NetVarStore& ClientStore();
NetVarStore& StoreForInstance(int inst);

// Lock-free atomic fast-path across stores, listeners, handshakes, and ability sync
bool HasActiveState() noexcept;

void ResetInstance(int inst);
void ResetAll();

} // namespace se::netvars
