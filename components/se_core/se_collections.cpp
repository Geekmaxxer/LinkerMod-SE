#include "se_collections.hpp"
#include "se_json.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace se::collections {
namespace {

constexpr std::uint32_t kSlotIndexBits = 10u;
constexpr std::uint32_t kSlotIndexMask = (1u << kSlotIndexBits) - 1u;
// Reserve bit 31 as 0 so handles are always strictly positive 32-bit signed ints in GSC/CSC.
constexpr std::uint32_t kMaxGeneration = (1u << (31u - kSlotIndexBits)) - 1u;

static_assert(kMaxContainers <= (kSlotIndexMask + 1u), "Slot index bits too narrow");

enum class ContainerKind : std::uint8_t {
    None = 0,
    Map,
    List,
    Set,
    PQueue
};

struct PQueueEntry {
    float priority = 0.0f;
    std::uint64_t seq = 0u;
    ColValue value;
};

struct PQueueMinCompare {
    bool operator()(const PQueueEntry& a, const PQueueEntry& b) const noexcept {
        if (a.priority != b.priority) {
            return a.priority > b.priority; // smaller priority at top of heap
        }
        return a.seq > b.seq; // earlier insertion first on equal priority
    }
};

struct ContainerSlot {
    bool inUse = false;
    ContainerKind kind = ContainerKind::None;
    std::uint32_t generation = 1u;
    int scriptInst = 0;

    std::unordered_map<std::string, ColValue> mapData;
    std::vector<ColValue> listData;
    std::unordered_set<std::string> setData;
    std::priority_queue<PQueueEntry, std::vector<PQueueEntry>, PQueueMinCompare> pqueueData;
    std::uint64_t nextSeq = 1u;

    std::size_t ElementCount() const noexcept {
        switch (kind) {
        case ContainerKind::Map: return mapData.size();
        case ContainerKind::List: return listData.size();
        case ContainerKind::Set: return setData.size();
        case ContainerKind::PQueue: return pqueueData.size();
        case ContainerKind::None: default: return 0u;
        }
    }

    void ReleasePayloads() {
        std::unordered_map<std::string, ColValue>().swap(mapData);
        std::vector<ColValue>().swap(listData);
        std::unordered_set<std::string>().swap(setData);
        decltype(pqueueData) emptyPq;
        pqueueData.swap(emptyPq);
        nextSeq = 1u;
    }
};

std::mutex g_mutex;
std::array<ContainerSlot, kMaxContainers> g_slots{};
std::atomic<std::size_t> g_activeContainers{0u};
std::atomic<std::size_t> g_totalElements{0u};

std::uint32_t EncodeHandle(std::size_t slotIndex, std::uint32_t generation) noexcept {
    return ((generation & kMaxGeneration) << kSlotIndexBits) |
           (static_cast<std::uint32_t>(slotIndex) & kSlotIndexMask);
}

std::uint32_t NextGeneration(std::uint32_t current) noexcept {
    const std::uint32_t next = current + 1u;
    return (next > kMaxGeneration || next == 0u) ? 1u : next;
}

ContainerSlot* ResolveSlotLocked(std::uint32_t handle, ContainerKind expectedKind) noexcept {
    if (handle == kInvalidHandle || (handle & 0x80000000u) != 0u) return nullptr;
    const std::size_t idx = static_cast<std::size_t>(handle & kSlotIndexMask);
    const std::uint32_t gen = handle >> kSlotIndexBits;
    if (idx >= kMaxContainers || gen == 0u || gen > kMaxGeneration) return nullptr;
    ContainerSlot& slot = g_slots[idx];
    if (!slot.inUse || slot.generation != gen || slot.kind != expectedKind) {
        return nullptr;
    }
    return &slot;
}

std::uint32_t AllocateSlotLocked(ContainerKind kind, int scriptInst) {
    for (std::size_t i = 0u; i < kMaxContainers; ++i) {
        ContainerSlot& slot = g_slots[i];
        if (!slot.inUse) {
            slot.inUse = true;
            slot.kind = kind;
            slot.scriptInst = scriptInst;
            if (slot.generation == 0u) {
                slot.generation = 1u;
            }
            slot.nextSeq = 1u;
            g_activeContainers.fetch_add(1u, std::memory_order_release);
            return EncodeHandle(i, slot.generation);
        }
    }
    return kInvalidHandle;
}

void DestroySlotLocked(ContainerSlot& slot) {
    const std::size_t elemCount = slot.ElementCount();
    slot.ReleasePayloads();
    slot.inUse = false;
    slot.kind = ContainerKind::None;
    slot.scriptInst = 0;
    slot.generation = NextGeneration(slot.generation);

    if (elemCount > 0u) {
        const std::size_t prev = g_totalElements.load(std::memory_order_relaxed);
        g_totalElements.store(prev >= elemCount ? (prev - elemCount) : 0u, std::memory_order_release);
    }
    const std::size_t prevActive = g_activeContainers.load(std::memory_order_relaxed);
    g_activeContainers.store(prevActive > 0u ? (prevActive - 1u) : 0u, std::memory_order_release);
}

void IncrementTotalElementsLocked(std::size_t delta) noexcept {
    if (delta == 0u) return;
    g_totalElements.fetch_add(delta, std::memory_order_release);
}

void DecrementTotalElementsLocked(std::size_t delta) noexcept {
    if (delta == 0u) return;
    const std::size_t prev = g_totalElements.load(std::memory_order_relaxed);
    g_totalElements.store(prev >= delta ? (prev - delta) : 0u, std::memory_order_release);
}

int CompareDoubles(double a, double b) noexcept {
    const bool aNan = std::isnan(a);
    const bool bNan = std::isnan(b);
    if (aNan && bNan) return 0;
    if (aNan) return 1;
    if (bNan) return -1;
    if (a < b) return -1;
    if (a > b) return 1;
    return 0;
}

// Exact mathematical comparison between int64_t and IEEE-754 double so strict weak
// ordering is preserved even for integers with |i| > 2^53.
int CompareIntDouble(std::int64_t i, double d) noexcept {
    if (std::isnan(d)) return -1; // Consistent with CompareDoubles: NaN sorts last.
    // -2^63 and +2^63 are exact in IEEE-754 double.
    constexpr double kMinInt64AsDouble = -9223372036854775808.0;
    constexpr double kMaxInt64Plus1AsDouble = 9223372036854775808.0;
    if (d < kMinInt64AsDouble) return 1;
    if (d >= kMaxInt64Plus1AsDouble) return -1;
    const double floorD = std::floor(d);
    const std::int64_t floorInt = static_cast<std::int64_t>(floorD);
    if (i < floorInt) return -1;
    if (i > floorInt) return 1;
    return (d > floorD) ? -1 : 0;
}

int TypeRank(ValueType t) noexcept {
    switch (t) {
    case ValueType::Null: return 0;
    case ValueType::Bool: return 1;
    case ValueType::Int:
    case ValueType::Float: return 2;
    case ValueType::String: return 3;
    case ValueType::Vec3: return 4;
    }
    return 5;
}

se::json::JsonValue ColValueToJson(const ColValue& v) {
    switch (v.type) {
    case ValueType::Null:
        return se::json::JsonValue::MakeNull();
    case ValueType::Bool:
        return se::json::JsonValue::MakeBool(v.boolVal);
    case ValueType::Int:
        return se::json::JsonValue::MakeInt(v.intVal);
    case ValueType::Float:
        return se::json::JsonValue::MakeDouble(v.floatVal);
    case ValueType::String:
        return se::json::JsonValue::MakeString(v.strVal);
    case ValueType::Vec3: {
        se::json::JsonValue arr = se::json::JsonValue::MakeArray();
        arr.arrayVal.reserve(3u);
        arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(static_cast<double>(v.vec3Val[0])));
        arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(static_cast<double>(v.vec3Val[1])));
        arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(static_cast<double>(v.vec3Val[2])));
        return arr;
    }
    }
    return se::json::JsonValue::MakeNull();
}

} // namespace

bool ColValue::operator==(const ColValue& rhs) const noexcept {
    if (type != rhs.type) return false;
    switch (type) {
    case ValueType::Null: return true;
    case ValueType::Bool: return boolVal == rhs.boolVal;
    case ValueType::Int: return intVal == rhs.intVal;
    case ValueType::Float:
        if (std::isnan(floatVal) && std::isnan(rhs.floatVal)) return true;
        return floatVal == rhs.floatVal;
    case ValueType::String: return strVal == rhs.strVal;
    case ValueType::Vec3: {
        auto eqFloat = [](float x, float y) noexcept {
            if (std::isnan(x) && std::isnan(y)) return true;
            return x == y;
        };
        return eqFloat(vec3Val[0], rhs.vec3Val[0]) &&
               eqFloat(vec3Val[1], rhs.vec3Val[1]) &&
               eqFloat(vec3Val[2], rhs.vec3Val[2]);
    }
    }
    return false;
}

int CompareColValue(const ColValue& a, const ColValue& b) noexcept {
    const int rankA = TypeRank(a.type);
    const int rankB = TypeRank(b.type);
    if (rankA != rankB) {
        return (rankA < rankB) ? -1 : 1;
    }

    switch (a.type) {
    case ValueType::Null:
        return 0;
    case ValueType::Bool:
        if (a.boolVal == b.boolVal) return 0;
        return a.boolVal ? 1 : -1;
    case ValueType::Int:
        if (b.type == ValueType::Int) {
            if (a.intVal < b.intVal) return -1;
            if (a.intVal > b.intVal) return 1;
            return 0;
        }
        return CompareIntDouble(a.intVal, b.floatVal);
    case ValueType::Float:
        if (b.type == ValueType::Int) {
            return -CompareIntDouble(b.intVal, a.floatVal);
        }
        return CompareDoubles(a.floatVal, b.floatVal);
    case ValueType::String: {
        const int cmp = a.strVal.compare(b.strVal);
        return (cmp < 0) ? -1 : ((cmp > 0) ? 1 : 0);
    }
    case ValueType::Vec3:
        for (int i = 0; i < 3; ++i) {
            const int c = CompareDoubles(static_cast<double>(a.vec3Val[i]),
                                         static_cast<double>(b.vec3Val[i]));
            if (c != 0) return c;
        }
        return 0;
    }
    return 0;
}

// =========================================================================
// Hash Map
// =========================================================================

std::uint32_t MapCreate(int scriptInst) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return AllocateSlotLocked(ContainerKind::Map, scriptInst);
}

bool MapSet(std::uint32_t handle, std::string_view key, ColValue val) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Map);
    if (!slot) return false;

    std::string keyStr(key);
    auto it = slot->mapData.find(keyStr);
    if (it != slot->mapData.end()) {
        it->second = std::move(val);
        return true;
    }
    if (slot->mapData.size() >= kMaxElementsPerContainer) {
        return false;
    }
    slot->mapData.emplace(std::move(keyStr), std::move(val));
    IncrementTotalElementsLocked(1u);
    return true;
}

bool MapGet(std::uint32_t handle, std::string_view key, ColValue& outVal) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Map);
    if (!slot) return false;

    auto it = slot->mapData.find(std::string(key));
    if (it == slot->mapData.end()) return false;
    outVal = it->second;
    return true;
}

bool MapHas(std::uint32_t handle, std::string_view key) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Map);
    if (!slot) return false;
    return slot->mapData.find(std::string(key)) != slot->mapData.end();
}

bool MapRemove(std::uint32_t handle, std::string_view key) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Map);
    if (!slot) return false;

    auto it = slot->mapData.find(std::string(key));
    if (it == slot->mapData.end()) return false;
    slot->mapData.erase(it);
    DecrementTotalElementsLocked(1u);
    return true;
}

std::vector<std::string> MapKeys(std::uint32_t handle) {
    std::vector<std::string> keys;
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return keys;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Map);
    if (!slot) return keys;

    keys.reserve(slot->mapData.size());
    for (const auto& kv : slot->mapData) {
        keys.push_back(kv.first);
    }
    return keys;
}

std::size_t MapSize(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return 0u;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Map);
    return slot ? slot->mapData.size() : 0u;
}

bool MapClear(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Map);
    if (!slot) return false;

    const std::size_t n = slot->mapData.size();
    slot->mapData.clear();
    DecrementTotalElementsLocked(n);
    return true;
}

bool MapDestroy(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Map);
    if (!slot) return false;
    DestroySlotLocked(*slot);
    return true;
}

bool MapToJson(std::uint32_t handle, std::string& outJson, bool pretty) {
    outJson.clear();
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;

    se::json::JsonValue root = se::json::JsonValue::MakeObject();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Map);
        if (!slot) return false;

        root.objectVal.reserve(slot->mapData.size());
        for (const auto& kv : slot->mapData) {
            root.objectVal.emplace_back(kv.first, ColValueToJson(kv.second));
        }
    }

    // Sort keys deterministically without holding the global container lock.
    std::sort(root.objectVal.begin(), root.objectVal.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    outJson = se::json::Stringify(root, pretty);
    return true;
}

std::string MapToJson(std::uint32_t handle) {
    std::string out;
    if (!MapToJson(handle, out, false)) {
        return {};
    }
    return out;
}

// =========================================================================
// Dynamic List
// =========================================================================

std::uint32_t ListCreate(int scriptInst) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return AllocateSlotLocked(ContainerKind::List, scriptInst);
}

bool ListPush(std::uint32_t handle, ColValue val) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::List);
    if (!slot || slot->listData.size() >= kMaxElementsPerContainer) return false;

    slot->listData.push_back(std::move(val));
    IncrementTotalElementsLocked(1u);
    return true;
}

bool ListPop(std::uint32_t handle, ColValue& outVal) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::List);
    if (!slot || slot->listData.empty()) return false;

    outVal = std::move(slot->listData.back());
    slot->listData.pop_back();
    DecrementTotalElementsLocked(1u);
    return true;
}

bool ListGet(std::uint32_t handle, std::size_t idx, ColValue& outVal) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::List);
    if (!slot || idx >= slot->listData.size()) return false;

    outVal = slot->listData[idx];
    return true;
}

bool ListSet(std::uint32_t handle, std::size_t idx, ColValue val) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::List);
    if (!slot || idx >= slot->listData.size()) return false;

    slot->listData[idx] = std::move(val);
    return true;
}

bool ListSort(std::uint32_t handle, bool descending) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::List);
    if (!slot) return false;

    std::stable_sort(slot->listData.begin(), slot->listData.end(),
                     [descending](const ColValue& a, const ColValue& b) {
                         const int c = CompareColValue(a, b);
                         return descending ? (c > 0) : (c < 0);
                     });
    return true;
}

std::vector<ColValue> ListSlice(std::uint32_t handle, std::int64_t start, std::int64_t end) {
    std::vector<ColValue> out;
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return out;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::List);
    if (!slot || slot->listData.empty()) return out;

    const std::int64_t n = static_cast<std::int64_t>(slot->listData.size());
    std::int64_t s = (start < 0) ? (n + start) : start;
    std::int64_t e = (end < 0) ? (n + end) : end;
    s = std::clamp<std::int64_t>(s, 0, n);
    e = std::clamp<std::int64_t>(e, 0, n);
    if (s >= e) return out;

    out.reserve(static_cast<std::size_t>(e - s));
    for (std::int64_t i = s; i < e; ++i) {
        out.push_back(slot->listData[static_cast<std::size_t>(i)]);
    }
    return out;
}

std::size_t ListSize(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return 0u;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::List);
    return slot ? slot->listData.size() : 0u;
}

bool ListClear(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::List);
    if (!slot) return false;

    const std::size_t n = slot->listData.size();
    slot->listData.clear();
    DecrementTotalElementsLocked(n);
    return true;
}

bool ListDestroy(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::List);
    if (!slot) return false;
    DestroySlotLocked(*slot);
    return true;
}

// =========================================================================
// String Set
// =========================================================================

std::uint32_t SetCreate(int scriptInst) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return AllocateSlotLocked(ContainerKind::Set, scriptInst);
}

bool SetAdd(std::uint32_t handle, std::string_view strKey) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Set);
    if (!slot) return false;

    std::string key(strKey);
    if (slot->setData.find(key) != slot->setData.end()) {
        return true;
    }
    if (slot->setData.size() >= kMaxElementsPerContainer) {
        return false;
    }
    slot->setData.insert(std::move(key));
    IncrementTotalElementsLocked(1u);
    return true;
}

bool SetHas(std::uint32_t handle, std::string_view strKey) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Set);
    if (!slot) return false;
    return slot->setData.find(std::string(strKey)) != slot->setData.end();
}

bool SetRemove(std::uint32_t handle, std::string_view strKey) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Set);
    if (!slot) return false;

    auto it = slot->setData.find(std::string(strKey));
    if (it == slot->setData.end()) return false;
    slot->setData.erase(it);
    DecrementTotalElementsLocked(1u);
    return true;
}

std::vector<std::string> SetToArray(std::uint32_t handle) {
    std::vector<std::string> out;
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return out;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Set);
    if (!slot) return out;

    out.reserve(slot->setData.size());
    for (const auto& s : slot->setData) {
        out.push_back(s);
    }
    return out;
}

std::size_t SetSize(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return 0u;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Set);
    return slot ? slot->setData.size() : 0u;
}

bool SetClear(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Set);
    if (!slot) return false;

    const std::size_t n = slot->setData.size();
    slot->setData.clear();
    DecrementTotalElementsLocked(n);
    return true;
}

bool SetDestroy(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::Set);
    if (!slot) return false;
    DestroySlotLocked(*slot);
    return true;
}

// =========================================================================
// Priority Queue (min-heap)
// =========================================================================

std::uint32_t PQueueCreate(int scriptInst) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return AllocateSlotLocked(ContainerKind::PQueue, scriptInst);
}

bool PQueuePush(std::uint32_t handle, float priority, ColValue val) {
    if (std::isnan(priority)) return false;
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::PQueue);
    if (!slot || slot->pqueueData.size() >= kMaxElementsPerContainer) return false;

    PQueueEntry entry;
    entry.priority = priority;
    entry.seq = slot->nextSeq++;
    entry.value = std::move(val);
    slot->pqueueData.push(std::move(entry));
    IncrementTotalElementsLocked(1u);
    return true;
}

bool PQueuePop(std::uint32_t handle, ColValue& outVal, float& outPrio) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::PQueue);
    if (!slot || slot->pqueueData.empty()) return false;

    const PQueueEntry& top = slot->pqueueData.top();
    outPrio = top.priority;
    outVal = top.value;
    slot->pqueueData.pop();
    DecrementTotalElementsLocked(1u);
    return true;
}

bool PQueuePeek(std::uint32_t handle, ColValue& outVal, float& outPrio) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::PQueue);
    if (!slot || slot->pqueueData.empty()) return false;

    const PQueueEntry& top = slot->pqueueData.top();
    outPrio = top.priority;
    outVal = top.value;
    return true;
}

std::size_t PQueueSize(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return 0u;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::PQueue);
    return slot ? slot->pqueueData.size() : 0u;
}

bool PQueueClear(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::PQueue);
    if (!slot) return false;

    const std::size_t n = slot->pqueueData.size();
    decltype(slot->pqueueData) emptyPq;
    slot->pqueueData.swap(emptyPq);
    slot->nextSeq = 1u;
    DecrementTotalElementsLocked(n);
    return true;
}

bool PQueueDestroy(std::uint32_t handle) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    ContainerSlot* slot = ResolveSlotLocked(handle, ContainerKind::PQueue);
    if (!slot) return false;
    DestroySlotLocked(*slot);
    return true;
}

// =========================================================================
// Lifecycle & Lock-Free Telemetry
// =========================================================================

void ResetAll() {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    for (ContainerSlot& slot : g_slots) {
        if (slot.inUse) {
            DestroySlotLocked(slot);
        }
    }
    g_activeContainers.store(0u, std::memory_order_release);
    g_totalElements.store(0u, std::memory_order_release);
}

void ResetInstance(int scriptInst) {
    if (g_activeContainers.load(std::memory_order_acquire) == 0u) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    for (ContainerSlot& slot : g_slots) {
        if (slot.inUse && slot.scriptInst == scriptInst) {
            DestroySlotLocked(slot);
        }
    }
}

bool HasActiveContainers() noexcept {
    return g_activeContainers.load(std::memory_order_acquire) != 0u;
}

std::size_t ActiveContainerCount() noexcept {
    return g_activeContainers.load(std::memory_order_acquire);
}

std::size_t TotalElementCount() noexcept {
    return g_totalElements.load(std::memory_order_acquire);
}

} // namespace se::collections
