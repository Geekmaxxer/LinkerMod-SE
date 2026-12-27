#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace se::collections {

inline constexpr std::size_t kMaxContainers = 512u;
inline constexpr std::size_t kMaxElementsPerContainer = 65536u;
inline constexpr std::uint32_t kInvalidHandle = 0u;

enum class ValueType : std::uint8_t {
    Null = 0,
    Bool,
    Int,
    Float,
    String,
    Vec3
};

struct ColValue {
    ValueType type = ValueType::Null;
    bool boolVal = false;
    std::int64_t intVal = 0;
    double floatVal = 0.0;
    std::string strVal;
    float vec3Val[3]{0.0f, 0.0f, 0.0f};

    static ColValue MakeNull() { return ColValue{}; }
    static ColValue MakeBool(bool v) {
        ColValue c;
        c.type = ValueType::Bool;
        c.boolVal = v;
        return c;
    }
    static ColValue MakeInt(std::int64_t v) {
        ColValue c;
        c.type = ValueType::Int;
        c.intVal = v;
        return c;
    }
    static ColValue MakeFloat(double v) {
        ColValue c;
        c.type = ValueType::Float;
        c.floatVal = v;
        return c;
    }
    static ColValue MakeString(std::string v) {
        ColValue c;
        c.type = ValueType::String;
        c.strVal = std::move(v);
        return c;
    }
    static ColValue MakeVec3(float x, float y, float z) {
        ColValue c;
        c.type = ValueType::Vec3;
        c.vec3Val[0] = x;
        c.vec3Val[1] = y;
        c.vec3Val[2] = z;
        return c;
    }
    static ColValue MakeVec3(const float v[3]) {
        if (!v) return MakeVec3(0.0f, 0.0f, 0.0f);
        return MakeVec3(v[0], v[1], v[2]);
    }

    bool operator==(const ColValue& rhs) const noexcept;
    bool operator!=(const ColValue& rhs) const noexcept { return !(*this == rhs); }
};

// Strict weak ordering comparison (-1, 0, +1) used by ListSort.
int CompareColValue(const ColValue& a, const ColValue& b) noexcept;

// =========================================================================
// Hash Map (key: std::string -> value: ColValue)
// =========================================================================

std::uint32_t MapCreate(int scriptInst = 0);
bool MapSet(std::uint32_t handle, std::string_view key, ColValue val);
bool MapGet(std::uint32_t handle, std::string_view key, ColValue& outVal);
bool MapHas(std::uint32_t handle, std::string_view key);
bool MapRemove(std::uint32_t handle, std::string_view key);
std::vector<std::string> MapKeys(std::uint32_t handle);
std::size_t MapSize(std::uint32_t handle);
bool MapClear(std::uint32_t handle);
bool MapDestroy(std::uint32_t handle);
std::string MapToJson(std::uint32_t handle);
bool MapToJson(std::uint32_t handle, std::string& outJson, bool pretty = false);

// =========================================================================
// Dynamic List (sequence of ColValue)
// =========================================================================

std::uint32_t ListCreate(int scriptInst = 0);
bool ListPush(std::uint32_t handle, ColValue val);
bool ListPop(std::uint32_t handle, ColValue& outVal);
bool ListGet(std::uint32_t handle, std::size_t idx, ColValue& outVal);
bool ListSet(std::uint32_t handle, std::size_t idx, ColValue val);
bool ListSort(std::uint32_t handle, bool descending = false);
std::vector<ColValue> ListSlice(std::uint32_t handle, std::int64_t start, std::int64_t end);
std::size_t ListSize(std::uint32_t handle);
bool ListClear(std::uint32_t handle);
bool ListDestroy(std::uint32_t handle);

// =========================================================================
// String Set (unique std::string keys)
// =========================================================================

std::uint32_t SetCreate(int scriptInst = 0);
bool SetAdd(std::uint32_t handle, std::string_view strKey);
bool SetHas(std::uint32_t handle, std::string_view strKey);
bool SetRemove(std::uint32_t handle, std::string_view strKey);
std::vector<std::string> SetToArray(std::uint32_t handle);
std::size_t SetSize(std::uint32_t handle);
bool SetClear(std::uint32_t handle);
bool SetDestroy(std::uint32_t handle);

// =========================================================================
// Priority Queue (min-heap ordered by ascending float priority, FIFO ties)
// =========================================================================

std::uint32_t PQueueCreate(int scriptInst = 0);
bool PQueuePush(std::uint32_t handle, float priority, ColValue val);
bool PQueuePop(std::uint32_t handle, ColValue& outVal, float& outPrio);
bool PQueuePeek(std::uint32_t handle, ColValue& outVal, float& outPrio);
std::size_t PQueueSize(std::uint32_t handle);
bool PQueueClear(std::uint32_t handle);
bool PQueueDestroy(std::uint32_t handle);

// =========================================================================
// Lifecycle & Lock-Free Telemetry
// =========================================================================

void ResetAll();
void ResetInstance(int scriptInst);
bool HasActiveContainers() noexcept;
std::size_t ActiveContainerCount() noexcept;
std::size_t TotalElementCount() noexcept;

} // namespace se::collections
