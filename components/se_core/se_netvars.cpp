#include "se_netvars.hpp"

#include "se_gameplay_state.hpp"
#include "se_json.hpp"
#include "se_manifest.hpp"
#include "se_sha256.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace se::netvars {
namespace {

bool FloatEq(float a, float b) noexcept {
    if (!std::isfinite(a) || !std::isfinite(b)) return false;
    return std::fabs(a - b) <= 1e-5f;
}

bool DoubleEq(double a, double b) noexcept {
    if (!std::isfinite(a) || !std::isfinite(b)) return false;
    return std::fabs(a - b) <= 1e-9;
}

std::string ToLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0u; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool ReadJsonU64(const se::json::JsonValue& obj, std::string_view key, std::uint64_t& out) {
    const auto* v = obj.FindKey(key);
    if (!v || v->type != se::json::Type::Int || v->intVal < 0) {
        return false;
    }
    out = static_cast<std::uint64_t>(v->intVal);
    return true;
}

bool ReadJsonInt(const se::json::JsonValue& obj, std::string_view key, int& out, int defVal = 0) {
    const auto* v = obj.FindKey(key);
    if (!v) {
        out = defVal;
        return false;
    }
    if (v->type == se::json::Type::Int) {
        out = static_cast<int>(v->intVal);
        return true;
    }
    if (v->type == se::json::Type::Double && std::isfinite(v->doubleVal)) {
        out = static_cast<int>(v->doubleVal);
        return true;
    }
    out = defVal;
    return false;
}

bool ReadJsonFloat(const se::json::JsonValue& obj, std::string_view key, float& out, float defVal = 0.0f) {
    const auto* v = obj.FindKey(key);
    if (!v) {
        out = defVal;
        return false;
    }
    if (v->type == se::json::Type::Double && std::isfinite(v->doubleVal)) {
        out = static_cast<float>(v->doubleVal);
        return true;
    }
    if (v->type == se::json::Type::Int) {
        out = static_cast<float>(v->intVal);
        return true;
    }
    out = defVal;
    return false;
}

bool ReadJsonBool(const se::json::JsonValue& obj, std::string_view key, bool& out, bool defVal = false) {
    const auto* v = obj.FindKey(key);
    if (!v) {
        out = defVal;
        return false;
    }
    if (v->type == se::json::Type::Bool) {
        out = v->boolVal;
        return true;
    }
    if (v->type == se::json::Type::Int) {
        out = (v->intVal != 0);
        return true;
    }
    out = defVal;
    return false;
}

bool ReadJsonString(const se::json::JsonValue& obj, std::string_view key, std::string& out) {
    const auto* v = obj.FindKey(key);
    if (!v || v->type != se::json::Type::String) {
        out.clear();
        return false;
    }
    out = v->strVal;
    return true;
}

se::json::JsonValue MakeVec3Json(const std::array<float, 3>& v) {
    auto arr = se::json::JsonValue::MakeArray();
    arr.arrayVal.reserve(3u);
    arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(static_cast<double>(v[0])));
    arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(static_cast<double>(v[1])));
    arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(static_cast<double>(v[2])));
    return arr;
}

bool ReadVec3Json(const se::json::JsonValue& jv, std::array<float, 3>& out) {
    if (jv.type != se::json::Type::Array || jv.arrayVal.size() != 3u) return false;
    for (std::size_t i = 0u; i < 3u; ++i) {
        const auto& elem = jv.arrayVal[i];
        if (elem.type == se::json::Type::Double && std::isfinite(elem.doubleVal)) {
            out[i] = static_cast<float>(elem.doubleVal);
        } else if (elem.type == se::json::Type::Int) {
            out[i] = static_cast<float>(elem.intVal);
        } else {
            return false;
        }
    }
    return true;
}

bool ReadVec3Field(const se::json::JsonValue& obj, std::string_view key, std::array<float, 3>& out) {
    const auto* v = obj.FindKey(key);
    if (!v) return false;
    return ReadVec3Json(*v, out);
}

se::json::JsonValue EncodeNetVarTuple(int entNum, const std::string& key, const NetVarValue& val) {
    using se::json::JsonValue;
    JsonValue tuple = JsonValue::MakeArray();
    tuple.arrayVal.reserve(4u);
    tuple.arrayVal.push_back(JsonValue::MakeInt(static_cast<std::int64_t>(entNum)));
    tuple.arrayVal.push_back(JsonValue::MakeString(key));
    switch (val.type) {
    case ValueType::Bool:
        tuple.arrayVal.push_back(JsonValue::MakeString("b"));
        tuple.arrayVal.push_back(JsonValue::MakeBool(val.boolVal));
        break;
    case ValueType::Int:
        tuple.arrayVal.push_back(JsonValue::MakeString("i"));
        tuple.arrayVal.push_back(JsonValue::MakeInt(val.intVal));
        break;
    case ValueType::Float:
        tuple.arrayVal.push_back(JsonValue::MakeString("f"));
        tuple.arrayVal.push_back(JsonValue::MakeDouble(val.floatVal));
        break;
    case ValueType::String:
        tuple.arrayVal.push_back(JsonValue::MakeString("s"));
        tuple.arrayVal.push_back(JsonValue::MakeString(val.strVal));
        break;
    case ValueType::Vec3:
        tuple.arrayVal.push_back(JsonValue::MakeString("v"));
        tuple.arrayVal.push_back(MakeVec3Json(val.vec3Val));
        break;
    case ValueType::Undefined:
    default:
        tuple.arrayVal.push_back(JsonValue::MakeString("u"));
        tuple.arrayVal.push_back(JsonValue::MakeNull());
        break;
    }
    return tuple;
}

bool DecodeNetVarTuple(const se::json::JsonValue& tuple, int& outEntNum,
                       std::string& outKey, NetVarValue& outVal) {
    if (tuple.type != se::json::Type::Array || tuple.arrayVal.size() != 4u) return false;
    const auto& jEnt = tuple.arrayVal[0];
    const auto& jKey = tuple.arrayVal[1];
    const auto& jType = tuple.arrayVal[2];
    const auto& jVal = tuple.arrayVal[3];

    if (jEnt.type != se::json::Type::Int) return false;
    if (jKey.type != se::json::Type::String) return false;
    if (jType.type != se::json::Type::String || jType.strVal.size() != 1u) return false;

    const int entNum = static_cast<int>(jEnt.intVal);
    if (!IsValidScope(entNum) || !IsValidKey(jKey.strVal)) return false;

    NetVarValue val{};
    const char tc = jType.strVal[0];
    if (tc == 'b') {
        if (jVal.type == se::json::Type::Bool) {
            val = NetVarValue::MakeBool(jVal.boolVal);
        } else if (jVal.type == se::json::Type::Int) {
            val = NetVarValue::MakeBool(jVal.intVal != 0);
        } else {
            return false;
        }
    } else if (tc == 'i') {
        if (jVal.type != se::json::Type::Int) return false;
        val = NetVarValue::MakeInt(jVal.intVal);
    } else if (tc == 'f') {
        if (jVal.type == se::json::Type::Double && std::isfinite(jVal.doubleVal)) {
            val = NetVarValue::MakeFloat(jVal.doubleVal);
        } else if (jVal.type == se::json::Type::Int) {
            val = NetVarValue::MakeFloat(static_cast<double>(jVal.intVal));
        } else {
            return false;
        }
    } else if (tc == 's') {
        if (jVal.type != se::json::Type::String) return false;
        val = NetVarValue::MakeString(jVal.strVal);
    } else if (tc == 'v') {
        std::array<float, 3> vec{};
        if (!ReadVec3Json(jVal, vec)) return false;
        val = NetVarValue::MakeVec3(vec[0], vec[1], vec[2]);
    } else {
        return false;
    }

    if (!IsValidValue(val)) return false;
    outEntNum = entNum;
    outKey = jKey.strVal;
    outVal = std::move(val);
    return true;
}

se::json::JsonValue EncodeAbilityConfigJson(const AbilityPmoveConfig& cfg) {
    using se::json::JsonValue;
    const AbilityPmoveConfig def{};
    JsonValue obj = JsonValue::MakeObject();

    if (cfg.enabled != def.enabled) obj.SetKey("en", JsonValue::MakeBool(cfg.enabled));
    if (!FloatEq(cfg.airAccel, def.airAccel)) obj.SetKey("aa", JsonValue::MakeDouble(cfg.airAccel));
    if (!FloatEq(cfg.airSpeedCap, def.airSpeedCap)) obj.SetKey("asc", JsonValue::MakeDouble(cfg.airSpeedCap));
    if (!FloatEq(cfg.groundFrictionScale, def.groundFrictionScale)) obj.SetKey("gfs", JsonValue::MakeDouble(cfg.groundFrictionScale));
    if (!FloatEq(cfg.stopSpeed, def.stopSpeed)) obj.SetKey("ss", JsonValue::MakeDouble(cfg.stopSpeed));
    if (cfg.jumpSlowdownDisable != def.jumpSlowdownDisable) obj.SetKey("jsd", JsonValue::MakeBool(cfg.jumpSlowdownDisable));
    if (cfg.autoBhop != def.autoBhop) obj.SetKey("ab", JsonValue::MakeBool(cfg.autoBhop));
    if (cfg.surfEnabled != def.surfEnabled) obj.SetKey("sf", JsonValue::MakeBool(cfg.surfEnabled));
    if (cfg.crouchSlideEnabled != def.crouchSlideEnabled) obj.SetKey("cs", JsonValue::MakeBool(cfg.crouchSlideEnabled));
    if (!FloatEq(cfg.slideBoostSpeed, def.slideBoostSpeed)) obj.SetKey("sbs", JsonValue::MakeDouble(cfg.slideBoostSpeed));
    if (!FloatEq(cfg.slideFrictionScale, def.slideFrictionScale)) obj.SetKey("sfs", JsonValue::MakeDouble(cfg.slideFrictionScale));
    if (!FloatEq(cfg.slideMinSpeed, def.slideMinSpeed)) obj.SetKey("sms", JsonValue::MakeDouble(cfg.slideMinSpeed));
    if (cfg.slideDurationMs != def.slideDurationMs) obj.SetKey("sdm", JsonValue::MakeInt(cfg.slideDurationMs));
    if (cfg.doubleJumpMax != def.doubleJumpMax) obj.SetKey("djm", JsonValue::MakeInt(cfg.doubleJumpMax));
    if (!FloatEq(cfg.doubleJumpVelocity, def.doubleJumpVelocity)) obj.SetKey("djv", JsonValue::MakeDouble(cfg.doubleJumpVelocity));
    if (!FloatEq(cfg.gravityScale, def.gravityScale)) obj.SetKey("gs", JsonValue::MakeDouble(cfg.gravityScale));
    if (cfg.hasGravityVec) {
        obj.SetKey("hgv", JsonValue::MakeBool(true));
        obj.SetKey("gv", MakeVec3Json(cfg.gravityVec));
    }
    if (!FloatEq(cfg.moveSpeedScale, def.moveSpeedScale)) obj.SetKey("mss", JsonValue::MakeDouble(cfg.moveSpeedScale));
    if (cfg.dynamicMantle != def.dynamicMantle) obj.SetKey("dm", JsonValue::MakeBool(cfg.dynamicMantle));
    if (!FloatEq(cfg.mantleMaxHeight, def.mantleMaxHeight)) obj.SetKey("mmxh", JsonValue::MakeDouble(cfg.mantleMaxHeight));
    if (!FloatEq(cfg.mantleMinHeight, def.mantleMinHeight)) obj.SetKey("mmnh", JsonValue::MakeDouble(cfg.mantleMinHeight));
    if (!FloatEq(cfg.mantleRange, def.mantleRange)) obj.SetKey("mr", JsonValue::MakeDouble(cfg.mantleRange));
    if (!FloatEq(cfg.mantleSpeed, def.mantleSpeed)) obj.SetKey("msp", JsonValue::MakeDouble(cfg.mantleSpeed));

    if (cfg.dashEnabled != def.dashEnabled) obj.SetKey("de", JsonValue::MakeBool(cfg.dashEnabled));
    if (!FloatEq(cfg.dashSpeed, def.dashSpeed)) obj.SetKey("ds", JsonValue::MakeDouble(cfg.dashSpeed));
    if (cfg.dashDurationMs != def.dashDurationMs) obj.SetKey("ddm", JsonValue::MakeInt(cfg.dashDurationMs));
    if (cfg.dashCooldownMs != def.dashCooldownMs) obj.SetKey("dcm", JsonValue::MakeInt(cfg.dashCooldownMs));

    if (cfg.wallrunEnabled != def.wallrunEnabled) obj.SetKey("we", JsonValue::MakeBool(cfg.wallrunEnabled));
    if (!FloatEq(cfg.wallrunSpeed, def.wallrunSpeed)) obj.SetKey("ws", JsonValue::MakeDouble(cfg.wallrunSpeed));
    if (!FloatEq(cfg.wallrunGravityScale, def.wallrunGravityScale)) obj.SetKey("wgs", JsonValue::MakeDouble(cfg.wallrunGravityScale));
    if (cfg.wallrunMaxDurationMs != def.wallrunMaxDurationMs) obj.SetKey("wdm", JsonValue::MakeInt(cfg.wallrunMaxDurationMs));

    if (cfg.grappleEnabled != def.grappleEnabled) obj.SetKey("ge", JsonValue::MakeBool(cfg.grappleEnabled));
    if (!FloatEq(cfg.grappleMaxRange, def.grappleMaxRange)) obj.SetKey("gmr", JsonValue::MakeDouble(cfg.grappleMaxRange));
    if (!FloatEq(cfg.grapplePullSpeed, def.grapplePullSpeed)) obj.SetKey("gps", JsonValue::MakeDouble(cfg.grapplePullSpeed));

    if (cfg.jetpackEnabled != def.jetpackEnabled) obj.SetKey("je", JsonValue::MakeBool(cfg.jetpackEnabled));
    if (!FloatEq(cfg.jetpackThrust, def.jetpackThrust)) obj.SetKey("jt", JsonValue::MakeDouble(cfg.jetpackThrust));
    if (!FloatEq(cfg.jetpackMaxFuel, def.jetpackMaxFuel)) obj.SetKey("jf", JsonValue::MakeDouble(cfg.jetpackMaxFuel));

    return obj;
}

bool DecodeAbilityConfigJson(const se::json::JsonValue& obj, AbilityPmoveConfig& out) {
    if (obj.type != se::json::Type::Object) return false;
    out = AbilityPmoveConfig{};

    ReadJsonBool(obj, "en", out.enabled, out.enabled);
    ReadJsonFloat(obj, "aa", out.airAccel, out.airAccel);
    ReadJsonFloat(obj, "asc", out.airSpeedCap, out.airSpeedCap);
    ReadJsonFloat(obj, "gfs", out.groundFrictionScale, out.groundFrictionScale);
    ReadJsonFloat(obj, "ss", out.stopSpeed, out.stopSpeed);
    ReadJsonBool(obj, "jsd", out.jumpSlowdownDisable, out.jumpSlowdownDisable);
    ReadJsonBool(obj, "ab", out.autoBhop, out.autoBhop);
    ReadJsonBool(obj, "sf", out.surfEnabled, out.surfEnabled);
    ReadJsonBool(obj, "cs", out.crouchSlideEnabled, out.crouchSlideEnabled);
    ReadJsonFloat(obj, "sbs", out.slideBoostSpeed, out.slideBoostSpeed);
    ReadJsonFloat(obj, "sfs", out.slideFrictionScale, out.slideFrictionScale);
    ReadJsonFloat(obj, "sms", out.slideMinSpeed, out.slideMinSpeed);
    ReadJsonInt(obj, "sdm", out.slideDurationMs, out.slideDurationMs);
    ReadJsonInt(obj, "djm", out.doubleJumpMax, out.doubleJumpMax);
    ReadJsonFloat(obj, "djv", out.doubleJumpVelocity, out.doubleJumpVelocity);
    ReadJsonFloat(obj, "gs", out.gravityScale, out.gravityScale);
    ReadJsonBool(obj, "hgv", out.hasGravityVec, out.hasGravityVec);
    if (out.hasGravityVec) {
        if (!ReadVec3Field(obj, "gv", out.gravityVec)) return false;
    }
    ReadJsonFloat(obj, "mss", out.moveSpeedScale, out.moveSpeedScale);
    ReadJsonBool(obj, "dm", out.dynamicMantle, out.dynamicMantle);
    ReadJsonFloat(obj, "mmxh", out.mantleMaxHeight, out.mantleMaxHeight);
    ReadJsonFloat(obj, "mmnh", out.mantleMinHeight, out.mantleMinHeight);
    ReadJsonFloat(obj, "mr", out.mantleRange, out.mantleRange);
    ReadJsonFloat(obj, "msp", out.mantleSpeed, out.mantleSpeed);

    ReadJsonBool(obj, "de", out.dashEnabled, out.dashEnabled);
    ReadJsonFloat(obj, "ds", out.dashSpeed, out.dashSpeed);
    ReadJsonInt(obj, "ddm", out.dashDurationMs, out.dashDurationMs);
    ReadJsonInt(obj, "dcm", out.dashCooldownMs, out.dashCooldownMs);

    ReadJsonBool(obj, "we", out.wallrunEnabled, out.wallrunEnabled);
    ReadJsonFloat(obj, "ws", out.wallrunSpeed, out.wallrunSpeed);
    ReadJsonFloat(obj, "wgs", out.wallrunGravityScale, out.wallrunGravityScale);
    ReadJsonInt(obj, "wdm", out.wallrunMaxDurationMs, out.wallrunMaxDurationMs);

    ReadJsonBool(obj, "ge", out.grappleEnabled, out.grappleEnabled);
    ReadJsonFloat(obj, "gmr", out.grappleMaxRange, out.grappleMaxRange);
    ReadJsonFloat(obj, "gps", out.grapplePullSpeed, out.grapplePullSpeed);

    ReadJsonBool(obj, "je", out.jetpackEnabled, out.jetpackEnabled);
    ReadJsonFloat(obj, "jt", out.jetpackThrust, out.jetpackThrust);
    ReadJsonFloat(obj, "jf", out.jetpackMaxFuel, out.jetpackMaxFuel);

    return true;
}

se::json::JsonValue EncodeZoneJson(const PhysicsZoneConfig& z) {
    using se::json::JsonValue;
    JsonValue obj = JsonValue::MakeObject();
    obj.SetKey("id", JsonValue::MakeString(z.id));
    obj.SetKey("sh", JsonValue::MakeInt(static_cast<std::int64_t>(z.shape)));
    obj.SetKey("mn", MakeVec3Json(z.mins));
    obj.SetKey("mx", MakeVec3Json(z.maxs));
    if (!FloatEq(z.gravityScale, 1.0f)) obj.SetKey("gs", JsonValue::MakeDouble(z.gravityScale));
    if (z.hasGravityVec) {
        obj.SetKey("hgv", JsonValue::MakeBool(true));
        obj.SetKey("gv", MakeVec3Json(z.gravityVec));
    }
    if (!FloatEq(z.frictionScale, 1.0f)) obj.SetKey("fs", JsonValue::MakeDouble(z.frictionScale));
    if (!FloatEq(z.airAccelOverride, -1.0f)) obj.SetKey("aa", JsonValue::MakeDouble(z.airAccelOverride));
    if (!FloatEq(z.speedScale, 1.0f)) obj.SetKey("sp", JsonValue::MakeDouble(z.speedScale));
    if (!FloatEq(z.pushVelocity[0], 0.0f) || !FloatEq(z.pushVelocity[1], 0.0f) ||
        !FloatEq(z.pushVelocity[2], 0.0f)) {
        obj.SetKey("pv", MakeVec3Json(z.pushVelocity));
    }
    if (!z.enabled) obj.SetKey("en", JsonValue::MakeBool(false));
    return obj;
}

bool DecodeZoneJson(const se::json::JsonValue& obj, PhysicsZoneConfig& out) {
    if (obj.type != se::json::Type::Object) return false;
    out = PhysicsZoneConfig{};
    if (!ReadJsonString(obj, "id", out.id) || out.id.empty() || out.id.size() > kMaxKeyBytes) {
        return false;
    }
    int shapeInt = 0;
    if (!ReadJsonInt(obj, "sh", shapeInt, 0) || shapeInt < 0 || shapeInt > 2) return false;
    out.shape = static_cast<PhysicsZoneShape>(shapeInt);
    if (!ReadVec3Field(obj, "mn", out.mins)) return false;
    if (!ReadVec3Field(obj, "mx", out.maxs)) return false;
    ReadJsonFloat(obj, "gs", out.gravityScale, 1.0f);
    ReadJsonBool(obj, "hgv", out.hasGravityVec, false);
    if (out.hasGravityVec) {
        if (!ReadVec3Field(obj, "gv", out.gravityVec)) return false;
    }
    ReadJsonFloat(obj, "fs", out.frictionScale, 1.0f);
    ReadJsonFloat(obj, "aa", out.airAccelOverride, -1.0f);
    ReadJsonFloat(obj, "sp", out.speedScale, 1.0f);
    ReadVec3Field(obj, "pv", out.pushVelocity);
    ReadJsonBool(obj, "en", out.enabled, true);
    return true;
}

// =========================================================================
// Process-Wide Registries (Handshake, Ability Sync, Listeners, Stores)
// =========================================================================

struct GlobalState {
    NetVarStore serverStore;
    NetVarStore clientStore;

    // Handshake registry
    std::mutex handshakeMutex;
    HandshakeInfo localHandshakeInfo{};
    std::array<HandshakeResult, kMaxCoopClients> clientHandshakes{};
    std::atomic<bool> handshakeActive{false};

    // Ability sync registry
    std::mutex abilityMutex;
    AbilitySyncState abilityState{};
    std::atomic<bool> abilityActive{false};
    std::atomic<bool> abilityDirty{false};

    // Script change listeners (server=0, client=1)
    std::mutex listenerMutex;
    std::uint32_t nextListenerId = 1u;
    std::array<std::vector<ChangeListener>, 2u> listeners;
    std::array<std::atomic<std::size_t>, 2u> listenerCounts{0u, 0u};
};

GlobalState& State() {
    static GlobalState g;
    return g;
}

} // namespace

// =========================================================================
// NetVarValue & Validation
// =========================================================================

bool NetVarValue::Equals(const NetVarValue& other) const noexcept {
    if (type != other.type) return false;
    switch (type) {
    case ValueType::Undefined:
        return true;
    case ValueType::Bool:
        return boolVal == other.boolVal;
    case ValueType::Int:
        return intVal == other.intVal;
    case ValueType::Float:
        return DoubleEq(floatVal, other.floatVal);
    case ValueType::String:
        return strVal == other.strVal;
    case ValueType::Vec3:
        return FloatEq(vec3Val[0], other.vec3Val[0]) &&
               FloatEq(vec3Val[1], other.vec3Val[1]) &&
               FloatEq(vec3Val[2], other.vec3Val[2]);
    }
    return false;
}

bool IsValidScope(int entNum) noexcept {
    return entNum == kGlobalEntNum || (entNum >= kMinEntNum && entNum <= kMaxEntNum);
}

bool IsValidKey(std::string_view key) noexcept {
    if (key.empty() || key.size() > kMaxKeyBytes) return false;
    for (unsigned char c : key) {
        if (c < 0x20u || c >= 0x7Fu) return false;
    }
    return true;
}

bool IsValidValue(const NetVarValue& val) noexcept {
    switch (val.type) {
    case ValueType::Bool:
    case ValueType::Int:
        return true;
    case ValueType::Float:
        return std::isfinite(val.floatVal);
    case ValueType::String:
        if (val.strVal.size() > kMaxStringValueBytes) return false;
        for (unsigned char c : val.strVal) {
            if (c == 0u) return false;
        }
        return true;
    case ValueType::Vec3:
        return std::isfinite(val.vec3Val[0]) &&
               std::isfinite(val.vec3Val[1]) &&
               std::isfinite(val.vec3Val[2]);
    case ValueType::Undefined:
    default:
        return false;
    }
}

bool MatchesKeyFilter(std::string_view filter, std::string_view key) noexcept {
    if (filter.empty() || filter == "*") return true;
    if (filter.back() == '*') {
        const std::string_view prefix = filter.substr(0u, filter.size() - 1u);
        return key.size() >= prefix.size() && key.compare(0u, prefix.size(), prefix) == 0;
    }
    return filter == key;
}

// =========================================================================
// NetVarStore Implementation
// =========================================================================

std::size_t NetVarStore::VarKeyHash::operator()(const VarKey& k) const noexcept {
    const std::size_t h1 = std::hash<int>{}(k.entNum);
    const std::size_t h2 = std::hash<std::string>{}(k.key);
    std::size_t golden = 0u;
    if constexpr (sizeof(std::size_t) >= 8u) {
        golden = static_cast<std::size_t>(0x9E3779B97F4A7C15ULL);
    } else {
        golden = static_cast<std::size_t>(0x9E3779B9u);
    }
    return h1 ^ (h2 + golden + (h1 << 6u) + (h1 >> 2u));
}

void NetVarStore::ResetSnapshotTrackingLocked() noexcept {
    snapshotInProgress_ = false;
    snapshotBaseRev_ = 0u;
    snapshotExpectedPages_ = 0u;
    snapshotReceivedPages_.clear();
    snapshotReceivedCount_ = 0u;
    snapshotInterleavedDeltas_ = 0u;
    snapshotPendingDeletes_.clear();
}

void NetVarStore::PruneTombstonesLocked() {
    if (tombstones_.size() <= kMaxTombstones) return;
    const std::size_t excess = tombstones_.size() - kMaxTombstones;
    if (excess > 0u) {
        oldestRetainedTombstoneRev_ = tombstones_[excess - 1u].revision;
        tombstones_.erase(tombstones_.begin(), tombstones_.begin() + static_cast<std::ptrdiff_t>(excess));
    }
}

void NetVarStore::EraseTombstoneLocked(int entNum, std::string_view key) {
    tombstones_.erase(
        std::remove_if(tombstones_.begin(), tombstones_.end(),
                       [entNum, key](const Tombstone& ts) {
                           return ts.entNum == entNum && ts.key == key;
                       }),
        tombstones_.end());
}

void NetVarStore::RecordTombstoneLocked(int entNum, std::string key, std::uint64_t rev) {
    EraseTombstoneLocked(entNum, key);
    tombstones_.push_back(Tombstone{entNum, std::move(key), rev});
    PruneTombstonesLocked();
}

void NetVarStore::RefreshAtomicFlagsLocked() noexcept {
    const bool hasAny = !vars_.empty() || !tombstones_.empty() || stateRevision_ > 0u;
    active_.store(hasAny, std::memory_order_release);
    dirty_.store(stateRevision_ > lastFlushedRevision_, std::memory_order_release);
}

bool NetVarStore::Set(int entNum, std::string_view key, const NetVarValue& val,
                      NetVarChangeEvent* outEvent) {
    if (!IsValidScope(entNum) || !IsValidKey(key) || !IsValidValue(val)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    VarKey vk{entNum, std::string(key)};
    auto it = vars_.find(vk);
    if (it != vars_.end()) {
        if (it->second.value == val) {
            if (outEvent) *outEvent = NetVarChangeEvent{};
            return true;
        }
        const NetVarValue prev = it->second.value;
        ++stateRevision_;
        it->second.value = val;
        it->second.revision = stateRevision_;
        EraseTombstoneLocked(entNum, key);
        RefreshAtomicFlagsLocked();
        if (outEvent) {
            outEvent->entNum = entNum;
            outEvent->key = std::string(key);
            outEvent->oldVal = prev;
            outEvent->newVal = val;
            outEvent->revision = stateRevision_;
            outEvent->deleted = false;
        }
        return true;
    }

    if (vars_.size() >= kMaxNetVars) {
        return false;
    }

    ++stateRevision_;
    VarEntry entry{};
    entry.value = val;
    entry.revision = stateRevision_;
    vars_.emplace(std::move(vk), std::move(entry));
    EraseTombstoneLocked(entNum, key);
    RefreshAtomicFlagsLocked();

    if (outEvent) {
        outEvent->entNum = entNum;
        outEvent->key = std::string(key);
        outEvent->oldVal = NetVarValue::MakeUndefined();
        outEvent->newVal = val;
        outEvent->revision = stateRevision_;
        outEvent->deleted = false;
    }
    return true;
}

bool NetVarStore::Get(int entNum, std::string_view key, NetVarValue& outVal,
                      std::uint64_t* outRevision) const {
    if (!HasActiveState() || !IsValidScope(entNum) || !IsValidKey(key)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const VarKey vk{entNum, std::string(key)};
    const auto it = vars_.find(vk);
    if (it == vars_.end()) {
        return false;
    }
    outVal = it->second.value;
    if (outRevision) *outRevision = it->second.revision;
    return true;
}

bool NetVarStore::Has(int entNum, std::string_view key) const {
    if (!HasActiveState() || !IsValidScope(entNum) || !IsValidKey(key)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const VarKey vk{entNum, std::string(key)};
    return vars_.find(vk) != vars_.end();
}

bool NetVarStore::Delete(int entNum, std::string_view key, NetVarChangeEvent* outEvent) {
    if (!HasActiveState() || !IsValidScope(entNum) || !IsValidKey(key)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const VarKey vk{entNum, std::string(key)};
    const auto it = vars_.find(vk);
    if (it == vars_.end()) {
        return false;
    }
    const NetVarValue prev = it->second.value;
    vars_.erase(it);
    ++stateRevision_;
    RecordTombstoneLocked(entNum, std::string(key), stateRevision_);
    RefreshAtomicFlagsLocked();

    if (outEvent) {
        outEvent->entNum = entNum;
        outEvent->key = std::string(key);
        outEvent->oldVal = prev;
        outEvent->newVal = NetVarValue::MakeUndefined();
        outEvent->revision = stateRevision_;
        outEvent->deleted = true;
    }
    return true;
}

std::size_t NetVarStore::ClearScope(int entNum, std::vector<NetVarChangeEvent>* outEvents) {
    if (!HasActiveState() || !IsValidScope(entNum)) return 0u;
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t removed = 0u;
    for (auto it = vars_.begin(); it != vars_.end(); ) {
        if (it->first.entNum == entNum) {
            ++stateRevision_;
            std::string keyCopy = it->first.key;
            NetVarValue prev = std::move(it->second.value);
            it = vars_.erase(it);
            RecordTombstoneLocked(entNum, keyCopy, stateRevision_);
            if (outEvents) {
                NetVarChangeEvent ev{};
                ev.entNum = entNum;
                ev.key = std::move(keyCopy);
                ev.oldVal = std::move(prev);
                ev.newVal = NetVarValue::MakeUndefined();
                ev.revision = stateRevision_;
                ev.deleted = true;
                outEvents->push_back(std::move(ev));
            }
            ++removed;
        } else {
            ++it;
        }
    }
    if (removed > 0u) {
        RefreshAtomicFlagsLocked();
    }
    return removed;
}

std::size_t NetVarStore::ClearAllScopes(std::vector<NetVarChangeEvent>* outEvents) {
    if (!HasActiveState()) return 0u;
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t removed = 0u;
    for (auto& kv : vars_) {
        ++stateRevision_;
        RecordTombstoneLocked(kv.first.entNum, kv.first.key, stateRevision_);
        if (outEvents) {
            NetVarChangeEvent ev{};
            ev.entNum = kv.first.entNum;
            ev.key = kv.first.key;
            ev.oldVal = std::move(kv.second.value);
            ev.newVal = NetVarValue::MakeUndefined();
            ev.revision = stateRevision_;
            ev.deleted = true;
            outEvents->push_back(std::move(ev));
        }
        ++removed;
    }
    vars_.clear();
    if (removed > 0u) {
        RefreshAtomicFlagsLocked();
    }
    return removed;
}

bool NetVarStore::BuildDeltaPayload(std::uint64_t sinceRevision, std::string& outPayload,
                                    std::uint64_t& outNewRevision,
                                    std::size_t maxPayloadBytes) const {
    outPayload.clear();
    outNewRevision = sinceRevision;

    std::lock_guard<std::mutex> lock(mutex_);
    if (stateRevision_ <= sinceRevision) {
        tombstoneFallbackPages_.clear();
        tombstoneFallbackSnapRev_ = 0u;
        tombstoneFallbackExpectedSinceRev_ = 0u;
        tombstoneFallbackMaxBytes_ = 0u;
        tombstoneFallbackNextPage_ = 0u;
        return false;
    }

    // Continue emitting paginated snapshot pages if tombstone wrap triggered multi-page fallback.
    if (!tombstoneFallbackPages_.empty() &&
        tombstoneFallbackNextPage_ < tombstoneFallbackPages_.size() &&
        sinceRevision == tombstoneFallbackExpectedSinceRev_ &&
        maxPayloadBytes == tombstoneFallbackMaxBytes_) {
        const std::size_t pageIdx = tombstoneFallbackNextPage_++;
        outPayload = tombstoneFallbackPages_[pageIdx];
        if (tombstoneFallbackNextPage_ >= tombstoneFallbackPages_.size()) {
            outNewRevision = tombstoneFallbackSnapRev_;
            tombstoneFallbackPages_.clear();
            tombstoneFallbackSnapRev_ = 0u;
            tombstoneFallbackExpectedSinceRev_ = 0u;
            tombstoneFallbackMaxBytes_ = 0u;
            tombstoneFallbackNextPage_ = 0u;
        } else {
            const std::uint64_t nextStep =
                (sinceRevision + 1u < tombstoneFallbackSnapRev_)
                    ? (sinceRevision + 1u)
                    : sinceRevision;
            outNewRevision = nextStep;
            tombstoneFallbackExpectedSinceRev_ = nextStep;
        }
        return true;
    }

    // Any other delta request invalidates stale cached fallback pages.
    tombstoneFallbackPages_.clear();
    tombstoneFallbackSnapRev_ = 0u;
    tombstoneFallbackExpectedSinceRev_ = 0u;
    tombstoneFallbackMaxBytes_ = 0u;
    tombstoneFallbackNextPage_ = 0u;

    if (sinceRevision > 0u && oldestRetainedTombstoneRev_ > sinceRevision) {
        // Tombstone history wrapped; emit full snapshot (paginated if > maxPayloadBytes)
        // so clients cannot miss deletions and BuildDeltaPayload never wedges.
        std::vector<std::string> pages;
        std::uint64_t snapRev = 0u;
        if (!BuildFullSnapshotPagesLocked(pages, snapRev, maxPayloadBytes) || pages.empty()) {
            return false;
        }
        if (pages.size() == 1u) {
            outPayload = std::move(pages[0]);
            outNewRevision = snapRev;
            return true;
        }
        outPayload = pages[0];
        tombstoneFallbackPages_ = std::move(pages);
        tombstoneFallbackSnapRev_ = snapRev;
        tombstoneFallbackMaxBytes_ = maxPayloadBytes;
        tombstoneFallbackNextPage_ = 1u;
        const std::uint64_t nextStep =
            (sinceRevision + 1u < snapRev) ? (sinceRevision + 1u) : sinceRevision;
        tombstoneFallbackExpectedSinceRev_ = nextStep;
        outNewRevision = nextStep;
        return true;
    }

    struct DeltaItem {
        std::uint64_t rev = 0u;
        bool isDelete = false;
        int entNum = kGlobalEntNum;
        std::string key;
        NetVarValue val;
    };

    std::vector<DeltaItem> items;
    items.reserve(vars_.size() + tombstones_.size());
    for (const auto& kv : vars_) {
        if (kv.second.revision > sinceRevision) {
            DeltaItem di{};
            di.rev = kv.second.revision;
            di.isDelete = false;
            di.entNum = kv.first.entNum;
            di.key = kv.first.key;
            di.val = kv.second.value;
            items.push_back(std::move(di));
        }
    }
    for (const auto& ts : tombstones_) {
        if (ts.revision > sinceRevision) {
            DeltaItem di{};
            di.rev = ts.revision;
            di.isDelete = true;
            di.entNum = ts.entNum;
            di.key = ts.key;
            items.push_back(std::move(di));
        }
    }

    if (items.empty()) {
        return false;
    }

    std::sort(items.begin(), items.end(),
              [](const DeltaItem& a, const DeltaItem& b) { return a.rev < b.rev; });

    using se::json::JsonValue;
    JsonValue sets = JsonValue::MakeArray();
    JsonValue dels = JsonValue::MakeArray();

    // Conservative envelope overhead: {"v":1,"k":"d","b":...,"r":...,"s":[...],"x":[...]}
    constexpr std::size_t kEnvelopeOverhead = 96u;
    std::size_t approxBytes = kEnvelopeOverhead;
    std::uint64_t highestRev = sinceRevision;
    std::size_t includedCount = 0u;

    for (const auto& di : items) {
        JsonValue elem = di.isDelete
            ? [&]() {
                  JsonValue arr = JsonValue::MakeArray();
                  arr.arrayVal.push_back(JsonValue::MakeInt(static_cast<std::int64_t>(di.entNum)));
                  arr.arrayVal.push_back(JsonValue::MakeString(di.key));
                  return arr;
              }()
            : EncodeNetVarTuple(di.entNum, di.key, di.val);

        const std::string elemStr = se::json::Stringify(elem, false);
        const std::size_t elemCost = elemStr.size() + 1u;
        if (includedCount > 0u && (approxBytes + elemCost) > maxPayloadBytes) {
            break;
        }
        if (includedCount == 0u && (kEnvelopeOverhead + elemCost) > maxPayloadBytes) {
            return false;
        }

        if (di.isDelete) {
            dels.arrayVal.push_back(std::move(elem));
        } else {
            sets.arrayVal.push_back(std::move(elem));
        }
        approxBytes += elemCost;
        highestRev = di.rev;
        ++includedCount;
    }

    if (includedCount == 0u) return false;

    const std::uint64_t finalRev = (includedCount == items.size()) ? stateRevision_ : highestRev;
    JsonValue root = JsonValue::MakeObject();
    root.SetKey("v", JsonValue::MakeInt(1));
    root.SetKey("k", JsonValue::MakeString("d"));
    root.SetKey("b", JsonValue::MakeInt(static_cast<std::int64_t>(sinceRevision)));
    root.SetKey("r", JsonValue::MakeInt(static_cast<std::int64_t>(finalRev)));
    if (!sets.arrayVal.empty()) {
        root.SetKey("s", std::move(sets));
    }
    if (!dels.arrayVal.empty()) {
        root.SetKey("x", std::move(dels));
    }

    outPayload = se::json::Stringify(root, false);
    if (outPayload.size() > maxPayloadBytes) {
        outPayload.clear();
        return false;
    }
    outNewRevision = finalRev;
    return true;
}

bool NetVarStore::BuildFullSnapshotPayload(std::string& outPayload,
                                           std::uint64_t& outRevision,
                                           std::size_t maxPayloadBytes) const {
    outPayload.clear();
    outRevision = 0u;

    std::lock_guard<std::mutex> lock(mutex_);
    using se::json::JsonValue;

    std::vector<const std::pair<const VarKey, VarEntry>*> sorted;
    sorted.reserve(vars_.size());
    for (const auto& kv : vars_) {
        sorted.push_back(&kv);
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) {
        if (a->first.entNum != b->first.entNum) return a->first.entNum < b->first.entNum;
        return a->first.key < b->first.key;
    });

    JsonValue root = JsonValue::MakeObject();
    root.SetKey("v", JsonValue::MakeInt(1));
    root.SetKey("k", JsonValue::MakeString("f"));
    root.SetKey("r", JsonValue::MakeInt(static_cast<std::int64_t>(stateRevision_)));

    JsonValue sets = JsonValue::MakeArray();
    sets.arrayVal.reserve(sorted.size());
    for (const auto* kv : sorted) {
        sets.arrayVal.push_back(EncodeNetVarTuple(kv->first.entNum, kv->first.key, kv->second.value));
    }
    root.SetKey("s", std::move(sets));

    std::string encoded = se::json::Stringify(root, false);
    if (encoded.size() > maxPayloadBytes) {
        return false;
    }
    outPayload = std::move(encoded);
    outRevision = stateRevision_;
    return true;
}

bool NetVarStore::BuildFullSnapshotPagesLocked(std::vector<std::string>& outPayloads,
                                               std::uint64_t& outRevision,
                                               std::size_t maxPayloadBytes) const {
    outPayloads.clear();
    outRevision = 0u;
    if (maxPayloadBytes < 256u) return false;

    using se::json::JsonValue;

    std::vector<const std::pair<const VarKey, VarEntry>*> sorted;
    sorted.reserve(vars_.size());
    for (const auto& kv : vars_) {
        sorted.push_back(&kv);
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) {
        if (a->first.entNum != b->first.entNum) return a->first.entNum < b->first.entNum;
        return a->first.key < b->first.key;
    });

    outRevision = stateRevision_;
    if (sorted.empty()) {
        JsonValue root = JsonValue::MakeObject();
        root.SetKey("v", JsonValue::MakeInt(1));
        root.SetKey("k", JsonValue::MakeString("f"));
        root.SetKey("r", JsonValue::MakeInt(static_cast<std::int64_t>(stateRevision_)));
        root.SetKey("p", JsonValue::MakeInt(0));
        root.SetKey("n", JsonValue::MakeInt(1));
        root.SetKey("s", JsonValue::MakeArray());
        std::string page = se::json::Stringify(root, false);
        if (page.size() > maxPayloadBytes) return false;
        outPayloads.push_back(std::move(page));
        return true;
    }

    // Account for {"v":1,"k":"f","r":...,"p":...,"n":...,"s":[...]}
    constexpr std::size_t kEnvelopeOverhead = 112u;
    std::vector<JsonValue> pageSets;
    std::size_t idx = 0u;
    while (idx < sorted.size()) {
        JsonValue sets = JsonValue::MakeArray();
        std::size_t approxBytes = kEnvelopeOverhead;
        while (idx < sorted.size()) {
            const auto* kv = sorted[idx];
            JsonValue tuple = EncodeNetVarTuple(kv->first.entNum, kv->first.key, kv->second.value);
            const std::string tStr = se::json::Stringify(tuple, false);
            const std::size_t cost = tStr.size() + 1u;
            if (!sets.arrayVal.empty() && (approxBytes + cost) > maxPayloadBytes) {
                break;
            }
            if (sets.arrayVal.empty() && (kEnvelopeOverhead + cost) > maxPayloadBytes) {
                outPayloads.clear();
                return false;
            }
            sets.arrayVal.push_back(std::move(tuple));
            approxBytes += cost;
            ++idx;
        }
        pageSets.push_back(std::move(sets));
    }

    const std::size_t totalPages = pageSets.size();
    outPayloads.reserve(totalPages);
    for (std::size_t pi = 0u; pi < totalPages; ++pi) {
        JsonValue root = JsonValue::MakeObject();
        root.SetKey("v", JsonValue::MakeInt(1));
        root.SetKey("k", JsonValue::MakeString(pi == 0u ? "f" : "c"));
        root.SetKey("r", JsonValue::MakeInt(static_cast<std::int64_t>(stateRevision_)));
        root.SetKey("p", JsonValue::MakeInt(static_cast<std::int64_t>(pi)));
        root.SetKey("n", JsonValue::MakeInt(static_cast<std::int64_t>(totalPages)));
        root.SetKey("s", std::move(pageSets[pi]));
        std::string page = se::json::Stringify(root, false);
        if (page.size() > maxPayloadBytes) {
            outPayloads.clear();
            return false;
        }
        outPayloads.push_back(std::move(page));
    }
    return true;
}

bool NetVarStore::BuildFullSnapshotPages(std::vector<std::string>& outPayloads,
                                         std::uint64_t& outRevision,
                                         std::size_t maxPayloadBytes) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return BuildFullSnapshotPagesLocked(outPayloads, outRevision, maxPayloadBytes);
}

bool NetVarStore::ApplyIncomingPayload(std::string_view payload,
                                       std::vector<NetVarChangeEvent>& outChanges) {
    const ApplyStatus st = ApplyIncomingPayloadEx(payload, outChanges);
    return st == ApplyStatus::Applied || st == ApplyStatus::DuplicateIgnored;
}

ApplyStatus NetVarStore::ApplyIncomingPayloadEx(std::string_view payload,
                                                std::vector<NetVarChangeEvent>& outChanges) {
    outChanges.clear();
    se::json::JsonValue root;
    if (!se::json::Parse(payload, root) || root.type != se::json::Type::Object) {
        return ApplyStatus::Malformed;
    }

    int protoVer = 0;
    if (!ReadJsonInt(root, "v", protoVer, 0) || protoVer != 1) {
        return ApplyStatus::Malformed;
    }
    std::string kind;
    if (!ReadJsonString(root, "k", kind)) {
        return ApplyStatus::Malformed;
    }
    std::uint64_t incomingRev = 0u;
    if (!ReadJsonU64(root, "r", incomingRev)) {
        return ApplyStatus::Malformed;
    }

    struct ParsedSet {
        int entNum = kGlobalEntNum;
        std::string key;
        NetVarValue val;
    };
    struct ParsedDel {
        int entNum = kGlobalEntNum;
        std::string key;
    };

    std::vector<ParsedSet> parsedSets;
    if (const auto* jSets = root.FindKey("s")) {
        if (jSets->type != se::json::Type::Array) return ApplyStatus::Malformed;
        if (jSets->arrayVal.size() > kMaxNetVars) return ApplyStatus::Malformed;
        parsedSets.reserve(jSets->arrayVal.size());
        for (const auto& elem : jSets->arrayVal) {
            ParsedSet ps{};
            if (!DecodeNetVarTuple(elem, ps.entNum, ps.key, ps.val)) {
                return ApplyStatus::Malformed;
            }
            parsedSets.push_back(std::move(ps));
        }
    }

    std::vector<ParsedDel> parsedDels;
    if (const auto* jDels = root.FindKey("x")) {
        if (jDels->type != se::json::Type::Array) return ApplyStatus::Malformed;
        parsedDels.reserve(jDels->arrayVal.size());
        for (const auto& elem : jDels->arrayVal) {
            if (elem.type != se::json::Type::Array || elem.arrayVal.size() != 2u) {
                return ApplyStatus::Malformed;
            }
            if (elem.arrayVal[0].type != se::json::Type::Int ||
                elem.arrayVal[1].type != se::json::Type::String) {
                return ApplyStatus::Malformed;
            }
            const int entNum = static_cast<int>(elem.arrayVal[0].intVal);
            if (!IsValidScope(entNum) || !IsValidKey(elem.arrayVal[1].strVal)) {
                return ApplyStatus::Malformed;
            }
            parsedDels.push_back(ParsedDel{entNum, elem.arrayVal[1].strVal});
        }
    }

    bool hasPageMeta = false;
    std::uint32_t pageIdx = 0u;
    std::uint32_t totalPages = 1u;
    const bool hasP = (root.FindKey("p") != nullptr);
    const bool hasN = (root.FindKey("n") != nullptr);
    if (hasP || hasN) {
        if (!hasP || !hasN) return ApplyStatus::Malformed;
        int pInt = -1;
        int nInt = 0;
        if (!ReadJsonInt(root, "p", pInt, -1) || !ReadJsonInt(root, "n", nInt, 0)) {
            return ApplyStatus::Malformed;
        }
        if (nInt < 1 || nInt > 4096 || pInt < 0 || pInt >= nInt) {
            return ApplyStatus::Malformed;
        }
        hasPageMeta = true;
        pageIdx = static_cast<std::uint32_t>(pInt);
        totalPages = static_cast<std::uint32_t>(nInt);
    }

    std::lock_guard<std::mutex> lock(mutex_);

    if (kind == "f") {
        if (hasPageMeta && pageIdx != 0u) {
            return ApplyStatus::Malformed;
        }
        // Full snapshot: ignore stale older snapshot
        if (incomingRev < appliedRevision_) {
            return ApplyStatus::DuplicateIgnored;
        }

        std::unordered_map<VarKey, VarEntry, VarKeyHash> nextVars;
        nextVars.reserve(parsedSets.size());
        for (auto& ps : parsedSets) {
            VarKey vk{ps.entNum, ps.key};
            VarEntry ve{};
            ve.value = ps.val;
            ve.revision = incomingRev;
            nextVars[std::move(vk)] = std::move(ve);
        }

        // Emit deletion events for keys removed in this snapshot
        for (const auto& oldKv : vars_) {
            if (nextVars.find(oldKv.first) == nextVars.end()) {
                NetVarChangeEvent ev{};
                ev.entNum = oldKv.first.entNum;
                ev.key = oldKv.first.key;
                ev.oldVal = oldKv.second.value;
                ev.newVal = NetVarValue::MakeUndefined();
                ev.revision = incomingRev;
                ev.deleted = true;
                outChanges.push_back(std::move(ev));
            }
        }

        // Emit addition/modification events
        for (const auto& newKv : nextVars) {
            const auto oldIt = vars_.find(newKv.first);
            if (oldIt == vars_.end()) {
                NetVarChangeEvent ev{};
                ev.entNum = newKv.first.entNum;
                ev.key = newKv.first.key;
                ev.oldVal = NetVarValue::MakeUndefined();
                ev.newVal = newKv.second.value;
                ev.revision = incomingRev;
                ev.deleted = false;
                outChanges.push_back(std::move(ev));
            } else if (oldIt->second.value != newKv.second.value) {
                NetVarChangeEvent ev{};
                ev.entNum = newKv.first.entNum;
                ev.key = newKv.first.key;
                ev.oldVal = oldIt->second.value;
                ev.newVal = newKv.second.value;
                ev.revision = incomingRev;
                ev.deleted = false;
                outChanges.push_back(std::move(ev));
            }
        }

        vars_ = std::move(nextVars);
        tombstones_.clear();
        appliedRevision_ = incomingRev;
        stateRevision_ = incomingRev;
        lastFlushedRevision_ = incomingRev;

        ResetSnapshotTrackingLocked();
        if (hasPageMeta && totalPages > 1u) {
            snapshotInProgress_ = true;
            snapshotBaseRev_ = incomingRev;
            snapshotExpectedPages_ = totalPages;
            snapshotReceivedPages_.assign(totalPages, 0u);
            snapshotReceivedPages_[0] = 1u;
            snapshotReceivedCount_ = 1u;
        }
        RefreshAtomicFlagsLocked();
        return ApplyStatus::Applied;
    }

    if (kind == "c") {
        if (hasPageMeta && (pageIdx == 0u || totalPages < 2u)) {
            return ApplyStatus::Malformed;
        }

        if (snapshotInProgress_) {
            if (incomingRev < snapshotBaseRev_) {
                return ApplyStatus::DuplicateIgnored;
            }
            if (incomingRev > snapshotBaseRev_) {
                // Missed the opening "f" page of a newer snapshot.
                ResetSnapshotTrackingLocked();
                return ApplyStatus::NeedsFullResync;
            }
            if (hasPageMeta) {
                if (totalPages != snapshotExpectedPages_) {
                    ResetSnapshotTrackingLocked();
                    return ApplyStatus::NeedsFullResync;
                }
                if (snapshotReceivedPages_[pageIdx] != 0u) {
                    return ApplyStatus::DuplicateIgnored;
                }
                // If this is the final page but earlier continuation pages never arrived, trigger resync.
                if (pageIdx + 1u == snapshotExpectedPages_ &&
                    snapshotReceivedCount_ + 1u < snapshotExpectedPages_) {
                    ResetSnapshotTrackingLocked();
                    return ApplyStatus::NeedsFullResync;
                }
            }
        } else {
            if (hasPageMeta) {
                if (incomingRev < appliedRevision_) {
                    return ApplyStatus::DuplicateIgnored;
                }
                // Continuation page arrived without an opening "f" page.
                return ApplyStatus::NeedsFullResync;
            }
            if (incomingRev < appliedRevision_) {
                return ApplyStatus::DuplicateIgnored;
            }
        }

        auto isDeletedByInterleavedDelta = [this, incomingRev](int entNum, std::string_view key) -> bool {
            for (const auto& ts : snapshotPendingDeletes_) {
                if (ts.entNum == entNum && ts.key == key && ts.revision > incomingRev) {
                    return true;
                }
            }
            return false;
        };

        for (auto& ps : parsedSets) {
            if (snapshotInProgress_ && isDeletedByInterleavedDelta(ps.entNum, ps.key)) {
                continue;
            }
            VarKey vk{ps.entNum, ps.key};
            auto it = vars_.find(vk);
            if (it == vars_.end()) {
                if (vars_.size() >= kMaxNetVars) continue;
                VarEntry ve{};
                ve.value = ps.val;
                ve.revision = incomingRev;
                vars_.emplace(std::move(vk), std::move(ve));
                NetVarChangeEvent ev{};
                ev.entNum = ps.entNum;
                ev.key = ps.key;
                ev.oldVal = NetVarValue::MakeUndefined();
                ev.newVal = ps.val;
                ev.revision = incomingRev;
                ev.deleted = false;
                outChanges.push_back(std::move(ev));
            } else if (it->second.revision > incomingRev) {
                // Interleaved newer delta already updated this key; preserve newer value.
                continue;
            } else if (it->second.value != ps.val) {
                NetVarChangeEvent ev{};
                ev.entNum = ps.entNum;
                ev.key = ps.key;
                ev.oldVal = it->second.value;
                ev.newVal = ps.val;
                ev.revision = incomingRev;
                ev.deleted = false;
                it->second.value = ps.val;
                it->second.revision = incomingRev;
                outChanges.push_back(std::move(ev));
            }
        }

        if (snapshotInProgress_ && hasPageMeta) {
            snapshotReceivedPages_[pageIdx] = 1u;
            ++snapshotReceivedCount_;
            if (snapshotReceivedCount_ >= snapshotExpectedPages_) {
                ResetSnapshotTrackingLocked();
            }
        }

        if (incomingRev > appliedRevision_) {
            appliedRevision_ = incomingRev;
            stateRevision_ = incomingRev;
            lastFlushedRevision_ = incomingRev;
        }
        RefreshAtomicFlagsLocked();
        return ApplyStatus::Applied;
    }

    if (kind == "d") {
        std::uint64_t baseRev = 0u;
        if (!ReadJsonU64(root, "b", baseRev)) {
            return ApplyStatus::Malformed;
        }
        if (incomingRev <= appliedRevision_) {
            return ApplyStatus::DuplicateIgnored;
        }
        if (baseRev > appliedRevision_) {
            // Missed one or more intermediate deltas; caller should request full snapshot resync.
            return ApplyStatus::NeedsFullResync;
        }

        if (snapshotInProgress_) {
            ++snapshotInterleavedDeltas_;
            // If many deltas arrive while tail continuation pages are still missing, request resync.
            if (snapshotInterleavedDeltas_ > 8u) {
                ResetSnapshotTrackingLocked();
                return ApplyStatus::NeedsFullResync;
            }
        }

        // Apply deletions first, then sets (in case a key was deleted and recreated in same batch)
        for (const auto& pd : parsedDels) {
            if (snapshotInProgress_) {
                snapshotPendingDeletes_.push_back(Tombstone{pd.entNum, pd.key, incomingRev});
            }
            const VarKey vk{pd.entNum, pd.key};
            const auto it = vars_.find(vk);
            if (it != vars_.end()) {
                NetVarChangeEvent ev{};
                ev.entNum = pd.entNum;
                ev.key = pd.key;
                ev.oldVal = it->second.value;
                ev.newVal = NetVarValue::MakeUndefined();
                ev.revision = incomingRev;
                ev.deleted = true;
                vars_.erase(it);
                outChanges.push_back(std::move(ev));
            }
        }

        for (auto& ps : parsedSets) {
            if (snapshotInProgress_ && !snapshotPendingDeletes_.empty()) {
                snapshotPendingDeletes_.erase(
                    std::remove_if(snapshotPendingDeletes_.begin(), snapshotPendingDeletes_.end(),
                                   [&ps](const Tombstone& ts) {
                                       return ts.entNum == ps.entNum && ts.key == ps.key;
                                   }),
                    snapshotPendingDeletes_.end());
            }
            VarKey vk{ps.entNum, ps.key};
            auto it = vars_.find(vk);
            if (it == vars_.end()) {
                if (vars_.size() >= kMaxNetVars) continue;
                VarEntry ve{};
                ve.value = ps.val;
                ve.revision = incomingRev;
                vars_.emplace(std::move(vk), std::move(ve));
                NetVarChangeEvent ev{};
                ev.entNum = ps.entNum;
                ev.key = ps.key;
                ev.oldVal = NetVarValue::MakeUndefined();
                ev.newVal = ps.val;
                ev.revision = incomingRev;
                ev.deleted = false;
                outChanges.push_back(std::move(ev));
            } else if (it->second.value != ps.val) {
                NetVarChangeEvent ev{};
                ev.entNum = ps.entNum;
                ev.key = ps.key;
                ev.oldVal = it->second.value;
                ev.newVal = ps.val;
                ev.revision = incomingRev;
                ev.deleted = false;
                it->second.value = ps.val;
                it->second.revision = incomingRev;
                outChanges.push_back(std::move(ev));
            } else {
                it->second.revision = incomingRev;
            }
        }

        appliedRevision_ = incomingRev;
        stateRevision_ = incomingRev;
        lastFlushedRevision_ = incomingRev;
        RefreshAtomicFlagsLocked();
        return ApplyStatus::Applied;
    }

    return ApplyStatus::Malformed;
}

std::uint64_t NetVarStore::CurrentRevision() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return stateRevision_;
}

std::uint64_t NetVarStore::LastFlushedRevision() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastFlushedRevision_;
}

void NetVarStore::MarkFlushed(std::uint64_t rev) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (rev > lastFlushedRevision_) {
        lastFlushedRevision_ = rev;
    }
    dirty_.store(stateRevision_ > lastFlushedRevision_, std::memory_order_release);
}

std::size_t NetVarStore::VarCount() const {
    if (!HasActiveState()) return 0u;
    std::lock_guard<std::mutex> lock(mutex_);
    return vars_.size();
}

std::size_t NetVarStore::TombstoneCount() const {
    if (!HasActiveState()) return 0u;
    std::lock_guard<std::mutex> lock(mutex_);
    return tombstones_.size();
}

void NetVarStore::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    vars_.clear();
    tombstones_.clear();
    stateRevision_ = 0u;
    appliedRevision_ = 0u;
    lastFlushedRevision_ = 0u;
    oldestRetainedTombstoneRev_ = 0u;
    ResetSnapshotTrackingLocked();
    tombstoneFallbackSnapRev_ = 0u;
    tombstoneFallbackExpectedSinceRev_ = 0u;
    tombstoneFallbackMaxBytes_ = 0u;
    tombstoneFallbackNextPage_ = 0u;
    tombstoneFallbackPages_.clear();
    active_.store(false, std::memory_order_release);
    dirty_.store(false, std::memory_order_release);
}

// =========================================================================
// Resync Request Helpers
// =========================================================================

std::string BuildResyncRequestPayload(std::uint64_t clientRevision) {
    using se::json::JsonValue;
    JsonValue obj = JsonValue::MakeObject();
    obj.SetKey("v", JsonValue::MakeInt(1));
    obj.SetKey("k", JsonValue::MakeString("req"));
    obj.SetKey("r", JsonValue::MakeInt(static_cast<std::int64_t>(clientRevision)));
    return se::json::Stringify(obj, false);
}

bool ParseResyncRequestPayload(std::string_view payload, std::uint64_t& outClientRevision) {
    outClientRevision = 0u;
    se::json::JsonValue root;
    if (!se::json::Parse(payload, root) || root.type != se::json::Type::Object) return false;
    int v = 0;
    std::string k;
    if (!ReadJsonInt(root, "v", v, 0) || v != 1) return false;
    if (!ReadJsonString(root, "k", k) || k != "req") return false;
    return ReadJsonU64(root, "r", outClientRevision);
}

// =========================================================================
// Co-op Join Handshake
// =========================================================================

void EvaluateHandshake(const HandshakeInfo& host, const HandshakeInfo& client,
                       HandshakeResult& out) {
    out = HandshakeResult{};
    out.verified = true;
    out.peer_info = client;

    if (client.lmse_version.empty() || client.api_version == 0u) {
        out.compatible = false;
        out.mismatch_reason =
            "Client sent an incomplete LinkerMod-SE join handshake. Ensure LinkerMod-SE is loaded on the client.";
        return;
    }

    if (host.api_version != client.api_version) {
        out.compatible = false;
        out.mismatch_reason =
            "LinkerMod-SE API version mismatch: host uses API v" +
            std::to_string(host.api_version) + " (" + host.lmse_version +
            "), client uses API v" + std::to_string(client.api_version) +
            " (" + client.lmse_version +
            "). Install matching LinkerMod-SE versions to play co-op.";
        return;
    }

    int hMaj = 0, hMin = 0, hPat = 0;
    int cMaj = 0, cMin = 0, cPat = 0;
    const bool hParsed = se::manifest::ParseSemverTriplet(host.lmse_version, hMaj, hMin, hPat);
    const bool cParsed = se::manifest::ParseSemverTriplet(client.lmse_version, cMaj, cMin, cPat);
    if (!hParsed || !cParsed || hMaj != cMaj || hMin != cMin) {
        out.compatible = false;
        out.mismatch_reason =
            "LinkerMod-SE version mismatch: host is running " + host.lmse_version +
            ", client is running " + client.lmse_version +
            ". Major and minor versions must match.";
        return;
    }

    if (!EqualsIgnoreCase(host.mod_name, client.mod_name)) {
        out.compatible = false;
        out.mismatch_reason =
            "Active mod mismatch: host is running '" +
            (host.mod_name.empty() ? std::string("vanilla") : host.mod_name) +
            "', client is running '" +
            (client.mod_name.empty() ? std::string("vanilla") : client.mod_name) + "'.";
        return;
    }

    if (host.mod_version != client.mod_version) {
        out.compatible = false;
        out.mismatch_reason =
            "Mod version mismatch for '" +
            (host.mod_name.empty() ? std::string("vanilla") : host.mod_name) +
            "': host has version '" + host.mod_version +
            "', client has version '" + client.mod_version + "'.";
        return;
    }

    if (!EqualsIgnoreCase(host.plugins_digest, client.plugins_digest)) {
        const std::string hShort = host.plugins_digest.empty()
            ? std::string("none")
            : host.plugins_digest.substr(0u, (std::min)(host.plugins_digest.size(), std::size_t{12u}));
        const std::string cShort = client.plugins_digest.empty()
            ? std::string("none")
            : client.plugins_digest.substr(0u, (std::min)(client.plugins_digest.size(), std::size_t{12u}));
        out.compatible = false;
        out.mismatch_reason =
            "Native plugin set mismatch for '" +
            (host.mod_name.empty() ? std::string("vanilla") : host.mod_name) +
            "': client plugins do not match host plugins (host digest " + hShort +
            ", client digest " + cShort + ").";
        return;
    }

    out.compatible = true;
    out.mismatch_reason = "Compatible";
}

std::string ComputePluginsDigest(
    const std::vector<std::pair<std::string, std::string>>& pluginNamesAndSha256) {
    if (pluginNamesAndSha256.empty()) {
        return {};
    }
    std::vector<std::pair<std::string, std::string>> sorted;
    sorted.reserve(pluginNamesAndSha256.size());
    for (const auto& p : pluginNamesAndSha256) {
        sorted.emplace_back(ToLowerAscii(p.first), ToLowerAscii(p.second));
    }
    std::sort(sorted.begin(), sorted.end());

    std::string canonical;
    for (const auto& p : sorted) {
        canonical.append(p.first);
        canonical.push_back('=');
        canonical.append(p.second);
        canonical.push_back('\n');
    }
    return se::Sha256Hex(canonical.data(), canonical.size());
}

bool BuildHandshakePayload(const HandshakeInfo& info, bool isResponse,
                           bool compatible, std::string_view reason,
                           std::string& outPayload) {
    using se::json::JsonValue;
    JsonValue obj = JsonValue::MakeObject();
    obj.SetKey("v", JsonValue::MakeInt(1));
    obj.SetKey("op", JsonValue::MakeString(isResponse ? "resp" : "hello"));
    obj.SetKey("lv", JsonValue::MakeString(info.lmse_version));
    obj.SetKey("av", JsonValue::MakeInt(static_cast<std::int64_t>(info.api_version)));
    obj.SetKey("mn", JsonValue::MakeString(info.mod_name));
    obj.SetKey("mv", JsonValue::MakeString(info.mod_version));
    obj.SetKey("pd", JsonValue::MakeString(info.plugins_digest));
    if (isResponse) {
        obj.SetKey("ok", JsonValue::MakeBool(compatible));
        obj.SetKey("rs", JsonValue::MakeString(std::string(reason)));
    }
    outPayload = se::json::Stringify(obj, false);
    return outPayload.size() <= kDefaultMaxPayloadBytes;
}

bool ParseHandshakePayload(std::string_view payload, HandshakeInfo& outInfo,
                           bool& outIsResponse, bool& outCompatible,
                           std::string& outReason) {
    outInfo = HandshakeInfo{};
    outIsResponse = false;
    outCompatible = false;
    outReason.clear();

    se::json::JsonValue root;
    if (!se::json::Parse(payload, root) || root.type != se::json::Type::Object) {
        return false;
    }
    int ver = 0;
    if (!ReadJsonInt(root, "v", ver, 0) || ver != 1) return false;

    std::string op;
    if (!ReadJsonString(root, "op", op)) return false;
    if (op == "hello") {
        outIsResponse = false;
    } else if (op == "resp") {
        outIsResponse = true;
    } else {
        return false;
    }

    ReadJsonString(root, "lv", outInfo.lmse_version);
    int apiVer = 0;
    if (ReadJsonInt(root, "av", apiVer, 0) && apiVer >= 0) {
        outInfo.api_version = static_cast<std::uint32_t>(apiVer);
    }
    ReadJsonString(root, "mn", outInfo.mod_name);
    ReadJsonString(root, "mv", outInfo.mod_version);
    ReadJsonString(root, "pd", outInfo.plugins_digest);

    if (outIsResponse) {
        ReadJsonBool(root, "ok", outCompatible, false);
        ReadJsonString(root, "rs", outReason);
    }
    return true;
}

void SetLocalHandshakeInfo(const HandshakeInfo& info) {
    auto& g = State();
    std::lock_guard<std::mutex> lock(g.handshakeMutex);
    g.localHandshakeInfo = info;
    // Slot 0 represents local host self-handshake
    HandshakeResult selfRes{};
    selfRes.verified = true;
    selfRes.compatible = true;
    selfRes.mismatch_reason = "Host (local)";
    selfRes.peer_info = info;
    g.clientHandshakes[0] = std::move(selfRes);
    g.handshakeActive.store(true, std::memory_order_release);
}

HandshakeInfo GetLocalHandshakeInfo() {
    auto& g = State();
    std::lock_guard<std::mutex> lock(g.handshakeMutex);
    return g.localHandshakeInfo;
}

HandshakeResult RecordClientHandshake(int clientNum, const HandshakeInfo& clientInfo) {
    auto& g = State();
    std::lock_guard<std::mutex> lock(g.handshakeMutex);
    HandshakeResult res{};
    EvaluateHandshake(g.localHandshakeInfo, clientInfo, res);
    if (clientNum >= 0 && clientNum < kMaxCoopClients) {
        g.clientHandshakes[static_cast<std::size_t>(clientNum)] = res;
        g.handshakeActive.store(true, std::memory_order_release);
    }
    return res;
}

void SetClientHandshakeResult(int clientNum, const HandshakeResult& res) {
    if (clientNum < 0 || clientNum >= kMaxCoopClients) return;
    auto& g = State();
    std::lock_guard<std::mutex> lock(g.handshakeMutex);
    g.clientHandshakes[static_cast<std::size_t>(clientNum)] = res;
    g.handshakeActive.store(true, std::memory_order_release);
}

bool GetClientHandshakeStatus(int clientNum, HandshakeResult& out) {
    out = HandshakeResult{};
    if (clientNum < 0 || clientNum >= kMaxCoopClients) return false;
    auto& g = State();
    if (!g.handshakeActive.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(g.handshakeMutex);
    out = g.clientHandshakes[static_cast<std::size_t>(clientNum)];
    return out.verified;
}

void ClearClientHandshake(int clientNum) {
    if (clientNum < 0 || clientNum >= kMaxCoopClients) return;
    auto& g = State();
    std::lock_guard<std::mutex> lock(g.handshakeMutex);
    g.clientHandshakes[static_cast<std::size_t>(clientNum)] = HandshakeResult{};
}

void ClearAllHandshakes() {
    auto& g = State();
    std::lock_guard<std::mutex> lock(g.handshakeMutex);
    g.localHandshakeInfo = HandshakeInfo{};
    for (auto& slot : g.clientHandshakes) {
        slot = HandshakeResult{};
    }
    g.handshakeActive.store(false, std::memory_order_release);
}

// =========================================================================
// Predicted Ability Config & Physics Zones Replication (BG_Pmove v2)
// =========================================================================

bool AbilityPmoveConfig::Equals(const AbilityPmoveConfig& o) const noexcept {
    return enabled == o.enabled &&
           FloatEq(airAccel, o.airAccel) &&
           FloatEq(airSpeedCap, o.airSpeedCap) &&
           FloatEq(groundFrictionScale, o.groundFrictionScale) &&
           FloatEq(stopSpeed, o.stopSpeed) &&
           jumpSlowdownDisable == o.jumpSlowdownDisable &&
           autoBhop == o.autoBhop &&
           surfEnabled == o.surfEnabled &&
           crouchSlideEnabled == o.crouchSlideEnabled &&
           FloatEq(slideBoostSpeed, o.slideBoostSpeed) &&
           FloatEq(slideFrictionScale, o.slideFrictionScale) &&
           FloatEq(slideMinSpeed, o.slideMinSpeed) &&
           slideDurationMs == o.slideDurationMs &&
           doubleJumpMax == o.doubleJumpMax &&
           FloatEq(doubleJumpVelocity, o.doubleJumpVelocity) &&
           FloatEq(gravityScale, o.gravityScale) &&
           hasGravityVec == o.hasGravityVec &&
           (!hasGravityVec || (FloatEq(gravityVec[0], o.gravityVec[0]) &&
                               FloatEq(gravityVec[1], o.gravityVec[1]) &&
                               FloatEq(gravityVec[2], o.gravityVec[2]))) &&
           FloatEq(moveSpeedScale, o.moveSpeedScale) &&
           dynamicMantle == o.dynamicMantle &&
           FloatEq(mantleMaxHeight, o.mantleMaxHeight) &&
           FloatEq(mantleMinHeight, o.mantleMinHeight) &&
           FloatEq(mantleRange, o.mantleRange) &&
           FloatEq(mantleSpeed, o.mantleSpeed) &&
           dashEnabled == o.dashEnabled &&
           FloatEq(dashSpeed, o.dashSpeed) &&
           dashDurationMs == o.dashDurationMs &&
           dashCooldownMs == o.dashCooldownMs &&
           wallrunEnabled == o.wallrunEnabled &&
           FloatEq(wallrunSpeed, o.wallrunSpeed) &&
           FloatEq(wallrunGravityScale, o.wallrunGravityScale) &&
           wallrunMaxDurationMs == o.wallrunMaxDurationMs &&
           grappleEnabled == o.grappleEnabled &&
           FloatEq(grappleMaxRange, o.grappleMaxRange) &&
           FloatEq(grapplePullSpeed, o.grapplePullSpeed) &&
           jetpackEnabled == o.jetpackEnabled &&
           FloatEq(jetpackThrust, o.jetpackThrust) &&
           FloatEq(jetpackMaxFuel, o.jetpackMaxFuel);
}

bool PhysicsZoneConfig::Equals(const PhysicsZoneConfig& o) const noexcept {
    return id == o.id &&
           shape == o.shape &&
           FloatEq(mins[0], o.mins[0]) && FloatEq(mins[1], o.mins[1]) && FloatEq(mins[2], o.mins[2]) &&
           FloatEq(maxs[0], o.maxs[0]) && FloatEq(maxs[1], o.maxs[1]) && FloatEq(maxs[2], o.maxs[2]) &&
           FloatEq(gravityScale, o.gravityScale) &&
           hasGravityVec == o.hasGravityVec &&
           (!hasGravityVec || (FloatEq(gravityVec[0], o.gravityVec[0]) &&
                               FloatEq(gravityVec[1], o.gravityVec[1]) &&
                               FloatEq(gravityVec[2], o.gravityVec[2]))) &&
           FloatEq(frictionScale, o.frictionScale) &&
           FloatEq(airAccelOverride, o.airAccelOverride) &&
           FloatEq(speedScale, o.speedScale) &&
           FloatEq(pushVelocity[0], o.pushVelocity[0]) &&
           FloatEq(pushVelocity[1], o.pushVelocity[1]) &&
           FloatEq(pushVelocity[2], o.pushVelocity[2]) &&
           enabled == o.enabled;
}

bool AbilitySyncState::EqualsConfig(const AbilitySyncState& o) const noexcept {
    if (globalConfig != o.globalConfig) return false;
    if (perClientConfigs != o.perClientConfigs) return false;
    if (zones != o.zones) return false;
    return true;
}

bool BuildAbilitySyncPayload(const AbilitySyncState& state, std::string& outPayload,
                             std::size_t maxPayloadBytes) {
    outPayload.clear();
    if (state.zones.size() > kMaxPhysicsZones) return false;

    using se::json::JsonValue;
    JsonValue root = JsonValue::MakeObject();
    root.SetKey("v", JsonValue::MakeInt(1));
    root.SetKey("k", JsonValue::MakeString("ab"));
    root.SetKey("r", JsonValue::MakeInt(static_cast<std::int64_t>(state.revision)));
    root.SetKey("g", EncodeAbilityConfigJson(state.globalConfig));

    if (!state.perClientConfigs.empty()) {
        JsonValue pc = JsonValue::MakeObject();
        std::vector<int> ids;
        ids.reserve(state.perClientConfigs.size());
        for (const auto& kv : state.perClientConfigs) {
            if (kv.first >= 0 && kv.first < kMaxCoopClients) {
                ids.push_back(kv.first);
            }
        }
        std::sort(ids.begin(), ids.end());
        for (int cid : ids) {
            const auto it = state.perClientConfigs.find(cid);
            if (it != state.perClientConfigs.end()) {
                pc.SetKey(std::to_string(cid), EncodeAbilityConfigJson(it->second));
            }
        }
        root.SetKey("p", std::move(pc));
    }

    if (!state.zones.empty()) {
        JsonValue zArr = JsonValue::MakeArray();
        zArr.arrayVal.reserve(state.zones.size());
        for (const auto& z : state.zones) {
            if (z.id.empty() || z.id.size() > kMaxKeyBytes) return false;
            zArr.arrayVal.push_back(EncodeZoneJson(z));
        }
        root.SetKey("z", std::move(zArr));
    }

    std::string encoded = se::json::Stringify(root, false);
    if (encoded.size() > maxPayloadBytes) return false;
    outPayload = std::move(encoded);
    return true;
}

bool ApplyAbilitySyncPayload(std::string_view payload, AbilitySyncState& outState) {
    outState = AbilitySyncState{};
    se::json::JsonValue root;
    if (!se::json::Parse(payload, root) || root.type != se::json::Type::Object) {
        return false;
    }

    int ver = 0;
    std::string kind;
    if (!ReadJsonInt(root, "v", ver, 0) || ver != 1) return false;
    if (!ReadJsonString(root, "k", kind) || kind != "ab") return false;
    if (!ReadJsonU64(root, "r", outState.revision)) return false;

    const auto* jGlobal = root.FindKey("g");
    if (!jGlobal || !DecodeAbilityConfigJson(*jGlobal, outState.globalConfig)) {
        return false;
    }

    if (const auto* jPc = root.FindKey("p")) {
        if (jPc->type != se::json::Type::Object) return false;
        for (const auto& kv : jPc->objectVal) {
            if (kv.first.size() != 1u || kv.first[0] < '0' || kv.first[0] > '3') {
                return false;
            }
            const int cid = kv.first[0] - '0';
            AbilityPmoveConfig cfg{};
            if (!DecodeAbilityConfigJson(kv.second, cfg)) return false;
            outState.perClientConfigs[cid] = std::move(cfg);
        }
    }

    if (const auto* jZones = root.FindKey("z")) {
        if (jZones->type != se::json::Type::Array || jZones->arrayVal.size() > kMaxPhysicsZones) {
            return false;
        }
        outState.zones.reserve(jZones->arrayVal.size());
        for (const auto& jz : jZones->arrayVal) {
            PhysicsZoneConfig z{};
            if (!DecodeZoneJson(jz, z)) return false;
            outState.zones.push_back(std::move(z));
        }
    }

    return true;
}

AbilityPmoveConfig AbilityConfigFromGameplayProfile(
    const se::gameplay::MovePhysicsProfile& prof) {
    AbilityPmoveConfig cfg{};
    cfg.enabled = prof.enabled;
    cfg.airAccel = prof.airAccel;
    cfg.airSpeedCap = prof.airSpeedCap;
    cfg.groundFrictionScale = prof.groundFrictionScale;
    cfg.stopSpeed = prof.stopSpeed;
    cfg.jumpSlowdownDisable = prof.jumpSlowdownDisable;
    cfg.autoBhop = prof.autoBhop;
    cfg.surfEnabled = prof.surfEnabled;
    cfg.crouchSlideEnabled = prof.crouchSlideEnabled;
    cfg.slideBoostSpeed = prof.slideBoostSpeed;
    cfg.slideFrictionScale = prof.slideFrictionScale;
    cfg.slideMinSpeed = prof.slideMinSpeed;
    cfg.slideDurationMs = prof.slideDurationMs;
    cfg.doubleJumpMax = prof.doubleJumpMax;
    cfg.doubleJumpVelocity = prof.doubleJumpVelocity;
    cfg.gravityScale = prof.gravityScale;
    cfg.hasGravityVec = prof.hasGravityVec;
    cfg.gravityVec = prof.gravityVec;
    cfg.moveSpeedScale = prof.moveSpeedScale;
    cfg.dynamicMantle = prof.dynamicMantle;
    cfg.mantleMaxHeight = prof.mantleMaxHeight;
    cfg.mantleMinHeight = prof.mantleMinHeight;
    cfg.mantleRange = prof.mantleRange;
    cfg.mantleSpeed = prof.mantleSpeed;
    return cfg;
}

void ApplyAbilityConfigToGameplay(const AbilityPmoveConfig& cfg, int clientNum) {
    auto applyProp = [clientNum](std::string_view prop, float value) {
        if (clientNum < 0) {
            se::gameplay::SetGlobalMoveProp(prop, value);
        } else {
            se::gameplay::SetPlayerMoveProp(clientNum, prop, value);
        }
    };

    if (!cfg.enabled) {
        if (clientNum >= 0) {
            se::gameplay::ClearPlayerMoveProps(clientNum);
        } else {
            se::gameplay::SetGlobalMoveProp("enabled", 0.0f);
        }
        return;
    }

    applyProp("air_accel", cfg.airAccel);
    applyProp("air_speed_cap", cfg.airSpeedCap);
    applyProp("friction_scale", cfg.groundFrictionScale);
    applyProp("stop_speed", cfg.stopSpeed);
    applyProp("jump_slowdown_disable", cfg.jumpSlowdownDisable ? 1.0f : 0.0f);
    applyProp("auto_bhop", cfg.autoBhop ? 1.0f : 0.0f);
    applyProp("surf_enabled", cfg.surfEnabled ? 1.0f : 0.0f);
    applyProp("crouch_slide", cfg.crouchSlideEnabled ? 1.0f : 0.0f);
    applyProp("slide_boost_speed", cfg.slideBoostSpeed);
    applyProp("slide_friction_scale", cfg.slideFrictionScale);
    applyProp("slide_min_speed", cfg.slideMinSpeed);
    applyProp("slide_duration_ms", static_cast<float>(cfg.slideDurationMs));
    applyProp("double_jump", static_cast<float>(cfg.doubleJumpMax));
    applyProp("double_jump_velocity", cfg.doubleJumpVelocity);
    applyProp("gravity_scale", cfg.gravityScale);
    applyProp("move_speed_scale", cfg.moveSpeedScale);
    applyProp("dynamic_mantle", cfg.dynamicMantle ? 1.0f : 0.0f);
    applyProp("mantle_max_height", cfg.mantleMaxHeight);
    applyProp("mantle_min_height", cfg.mantleMinHeight);
    applyProp("mantle_range", cfg.mantleRange);
    applyProp("mantle_speed", cfg.mantleSpeed);
    if (cfg.hasGravityVec) {
        if (clientNum < 0) {
            se::gameplay::SetGlobalMoveGravityVec(cfg.gravityVec[0], cfg.gravityVec[1], cfg.gravityVec[2]);
        } else {
            se::gameplay::SetPlayerMoveGravityVec(clientNum, cfg.gravityVec[0], cfg.gravityVec[1], cfg.gravityVec[2]);
        }
    }
    applyProp("enabled", 1.0f);
}

void SetActiveAbilitySyncState(const AbilitySyncState& state, bool markDirty) {
    auto& g = State();
    std::lock_guard<std::mutex> lock(g.abilityMutex);
    const std::uint64_t nextRev = (state.revision > g.abilityState.revision)
        ? state.revision
        : (g.abilityState.revision + 1u);
    g.abilityState = state;
    g.abilityState.revision = nextRev;
    g.abilityActive.store(true, std::memory_order_release);
    if (markDirty) {
        g.abilityDirty.store(true, std::memory_order_release);
    }
}

AbilitySyncState GetActiveAbilitySyncState() {
    auto& g = State();
    if (!g.abilityActive.load(std::memory_order_acquire)) {
        return AbilitySyncState{};
    }
    std::lock_guard<std::mutex> lock(g.abilityMutex);
    return g.abilityState;
}

bool HasDirtyAbilitySync() noexcept {
    return State().abilityDirty.load(std::memory_order_acquire);
}

bool ConsumeDirtyAbilitySyncPayload(std::string& outPayload) {
    auto& g = State();
    if (!g.abilityDirty.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(g.abilityMutex);
    if (!g.abilityDirty.load(std::memory_order_relaxed)) return false;
    if (!BuildAbilitySyncPayload(g.abilityState, outPayload)) return false;
    g.abilityDirty.store(false, std::memory_order_release);
    return true;
}

bool BuildCurrentAbilitySyncPayload(std::string& outPayload) {
    auto& g = State();
    if (!g.abilityActive.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(g.abilityMutex);
    return BuildAbilitySyncPayload(g.abilityState, outPayload);
}

// =========================================================================
// Script Change Listeners
// =========================================================================

std::uint32_t AddChangeListener(int inst, std::uint32_t funcHandle,
                                std::string_view keyFilter) {
    if ((inst != kServerInstance && inst != kClientInstance) || funcHandle == 0u) {
        return 0u;
    }
    auto& g = State();
    std::lock_guard<std::mutex> lock(g.listenerMutex);
    const std::uint32_t id = g.nextListenerId++;
    if (g.nextListenerId == 0u) g.nextListenerId = 1u;
    auto& vec = g.listeners[static_cast<std::size_t>(inst)];
    vec.push_back(ChangeListener{id, inst, funcHandle, std::string(keyFilter)});
    g.listenerCounts[static_cast<std::size_t>(inst)].store(vec.size(), std::memory_order_release);
    return id;
}

bool RemoveChangeListener(std::uint32_t id) {
    if (id == 0u) return false;
    auto& g = State();
    std::lock_guard<std::mutex> lock(g.listenerMutex);
    for (std::size_t i = 0u; i < g.listeners.size(); ++i) {
        auto& vec = g.listeners[i];
        const auto prevSize = vec.size();
        vec.erase(std::remove_if(vec.begin(), vec.end(),
                                 [id](const ChangeListener& l) { return l.id == id; }),
                  vec.end());
        if (vec.size() != prevSize) {
            g.listenerCounts[i].store(vec.size(), std::memory_order_release);
            return true;
        }
    }
    return false;
}

bool HasChangeListeners(int inst) noexcept {
    if (inst != kServerInstance && inst != kClientInstance) return false;
    return State().listenerCounts[static_cast<std::size_t>(inst)].load(std::memory_order_acquire) > 0u;
}

std::vector<ChangeListener> SnapshotChangeListeners(int inst, std::string_view key) {
    std::vector<ChangeListener> out;
    if (!HasChangeListeners(inst)) return out;
    auto& g = State();
    std::lock_guard<std::mutex> lock(g.listenerMutex);
    const auto& vec = g.listeners[static_cast<std::size_t>(inst)];
    for (const auto& l : vec) {
        if (MatchesKeyFilter(l.keyFilter, key)) {
            out.push_back(l);
        }
    }
    return out;
}

void ClearChangeListeners(int inst) {
    if (inst != kServerInstance && inst != kClientInstance) return;
    auto& g = State();
    std::lock_guard<std::mutex> lock(g.listenerMutex);
    g.listeners[static_cast<std::size_t>(inst)].clear();
    g.listenerCounts[static_cast<std::size_t>(inst)].store(0u, std::memory_order_release);
}

// =========================================================================
// Global Store Accessors & Lifecycle Reset
// =========================================================================

NetVarStore& ServerStore() { return State().serverStore; }
NetVarStore& ClientStore() { return State().clientStore; }

NetVarStore& StoreForInstance(int inst) {
    return (inst == kClientInstance) ? State().clientStore : State().serverStore;
}

bool HasActiveState() noexcept {
    const auto& g = State();
    return g.serverStore.HasActiveState() ||
           g.clientStore.HasActiveState() ||
           g.handshakeActive.load(std::memory_order_acquire) ||
           g.abilityActive.load(std::memory_order_acquire) ||
           g.listenerCounts[0].load(std::memory_order_acquire) > 0u ||
           g.listenerCounts[1].load(std::memory_order_acquire) > 0u;
}

void ResetInstance(int inst) {
    auto& g = State();
    if (inst == kServerInstance) {
        g.serverStore.Reset();
        ClearChangeListeners(kServerInstance);
        ClearAllHandshakes();
        {
            std::lock_guard<std::mutex> lock(g.abilityMutex);
            g.abilityState = AbilitySyncState{};
            g.abilityActive.store(false, std::memory_order_release);
            g.abilityDirty.store(false, std::memory_order_release);
        }
    } else if (inst == kClientInstance) {
        g.clientStore.Reset();
        ClearChangeListeners(kClientInstance);
        {
            std::lock_guard<std::mutex> lock(g.handshakeMutex);
            g.clientHandshakes[0] = HandshakeResult{};
            bool anyVerified = false;
            for (const auto& slot : g.clientHandshakes) {
                if (slot.verified) {
                    anyVerified = true;
                    break;
                }
            }
            g.handshakeActive.store(anyVerified, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> lock(g.abilityMutex);
            g.abilityState = AbilitySyncState{};
            g.abilityActive.store(false, std::memory_order_release);
            g.abilityDirty.store(false, std::memory_order_release);
        }
    }
}

void ResetAll() {
    ResetInstance(kServerInstance);
    ResetInstance(kClientInstance);
}

} // namespace se::netvars
