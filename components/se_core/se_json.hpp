#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace se::sfs {
class SandboxFileManager;
}

namespace se::json {

enum class Type : std::uint8_t {
    Null = 0,
    Bool,
    Int,
    Double,
    String,
    Array,
    Object
};

struct JsonValue {
    Type type = Type::Null;
    bool boolVal = false;
    std::int64_t intVal = 0;
    double doubleVal = 0.0;
    std::string strVal;
    std::vector<JsonValue> arrayVal;
    std::vector<std::pair<std::string, JsonValue>> objectVal;

    JsonValue() = default;
    JsonValue(const JsonValue&) = default;
    JsonValue& operator=(const JsonValue&) = default;
    JsonValue(JsonValue&&) noexcept = default;
    JsonValue& operator=(JsonValue&&) noexcept = default;
    ~JsonValue();

    static JsonValue MakeNull() { return JsonValue{}; }
    static JsonValue MakeBool(bool v) { JsonValue j; j.type = Type::Bool; j.boolVal = v; return j; }
    static JsonValue MakeInt(std::int64_t v) { JsonValue j; j.type = Type::Int; j.intVal = v; return j; }
    static JsonValue MakeDouble(double v) { JsonValue j; j.type = Type::Double; j.doubleVal = v; return j; }
    static JsonValue MakeString(std::string v) { JsonValue j; j.type = Type::String; j.strVal = std::move(v); return j; }
    static JsonValue MakeArray() { JsonValue j; j.type = Type::Array; return j; }
    static JsonValue MakeObject() { JsonValue j; j.type = Type::Object; return j; }

    const JsonValue* FindKey(std::string_view key) const;
    JsonValue* FindKey(std::string_view key);
    void SetKey(std::string key, JsonValue val);
    bool EraseKey(std::string_view key);
};

bool Parse(std::string_view text, JsonValue& out, std::string* err = nullptr, int maxDepth = 64);
std::string Stringify(const JsonValue& v, bool pretty = false, int indentSpaces = 2);

} // namespace se::json

namespace se::doc {

inline constexpr std::size_t kMaxDocs = 64u;

class DocumentStore {
public:
    int Create();
    int Parse(std::string_view jsonStr);
    int LoadFile(const se::sfs::SandboxFileManager& fs, std::string_view relPath);
    bool SaveFile(const se::sfs::SandboxFileManager& fs, int docId, std::string_view relPath, bool pretty = true) const;
    bool Stringify(int docId, bool pretty, std::string& outStr) const;

    bool Get(int docId, std::string_view path, se::json::JsonValue& outVal) const;
    bool Set(int docId, std::string_view path, se::json::JsonValue val);
    bool Has(int docId, std::string_view path) const;
    bool Delete(int docId, std::string_view path);
    bool Keys(int docId, std::string_view path, std::vector<std::string>& outKeys) const;
    int Size(int docId, std::string_view path) const;
    bool Destroy(int docId);
    void ClearAll();
    std::size_t ActiveCount() const;

private:
    struct DocSlot {
        bool inUse = false;
        se::json::JsonValue root;
    };

    mutable std::mutex mutex_;
    DocSlot slots_[kMaxDocs]{};
};

DocumentStore& GlobalDocs();

} // namespace se::doc

namespace se::storage {

bool ValidateNamespace(std::string_view ns);

class PersistentStorage {
public:
    bool Set(const se::sfs::SandboxFileManager& fs, std::string_view ns, std::string_view key, se::json::JsonValue val);
    bool Get(const se::sfs::SandboxFileManager& fs, std::string_view ns, std::string_view key, se::json::JsonValue& outVal);
    bool Has(const se::sfs::SandboxFileManager& fs, std::string_view ns, std::string_view key);
    bool Delete(const se::sfs::SandboxFileManager& fs, std::string_view ns, std::string_view key);
    bool Keys(const se::sfs::SandboxFileManager& fs, std::string_view ns, std::vector<std::string>& outKeys);
    bool Clear(const se::sfs::SandboxFileManager& fs, std::string_view ns);
    bool Flush(const se::sfs::SandboxFileManager& fs, std::string_view ns);
    bool FlushAll(const se::sfs::SandboxFileManager& fs);
    void ResetCache();

private:
    struct NamespaceEntry {
        se::json::JsonValue root;
        bool dirty = false;
        bool loaded = false;
    };

    NamespaceEntry* EnsureLoadedLocked(const se::sfs::SandboxFileManager& fs, std::string_view ns);
    static std::string NamespaceRelPath(std::string_view ns);

    mutable std::mutex mutex_;
    std::unordered_map<std::string, NamespaceEntry> namespaces_;
};

PersistentStorage& GlobalStorage();

} // namespace se::storage
