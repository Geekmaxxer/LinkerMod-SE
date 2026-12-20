#include "se_script_registry.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace se::script_reg {
namespace {

constexpr std::size_t kDomainCount = static_cast<std::size_t>(Domain::Count);

struct RegistryState {
    std::mutex mutex;
    std::array<std::unordered_map<std::string, BuiltinEntry>, kDomainCount> domains;
    std::unordered_set<std::string> features;
    std::unordered_set<std::string> plugins;

    RegistryState() {
        SeedDefaultFeaturesUnlocked();
    }

    void SeedDefaultFeaturesUnlocked() {
        static constexpr const char* kDefaultFeatures[] = {
            "script_extender",
            "replacefunc",
            "hookfunc",
            "autoload",
            "event_bus",
            "predamage",
            "coop_netbus",
            "vm_provenance",
            "pool_expansion",
            "manifest",
        };
        for (const char* f : kDefaultFeatures) {
            features.emplace(f);
        }
    }
};

RegistryState& State() {
    static RegistryState s;
    return s;
}

std::size_t DomainIndex(Domain d) {
    const auto idx = static_cast<std::size_t>(d);
    return (idx < kDomainCount) ? idx : 0u;
}

} // namespace

std::string NormalizeName(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (unsigned char ch : name) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

bool IsValidBuiltinName(std::string_view name) {
    if (name.empty() || name.size() > 128u) return false;
    const unsigned char first = static_cast<unsigned char>(name[0]);
    if (!std::isalpha(first) && first != '_') return false;
    for (unsigned char ch : name) {
        if (!std::isalnum(ch) && ch != '_') return false;
    }
    return true;
}

bool Register(Domain domain, std::string_view name, void* fn,
              bool developer_only, std::string_view owner) {
    if (!fn || !IsValidBuiltinName(name)) return false;
    const std::string key = NormalizeName(name);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& tbl = st.domains[DomainIndex(domain)];
    if (tbl.find(key) != tbl.end()) {
        return false;
    }
    BuiltinEntry entry{};
    entry.name = key;
    entry.fn = fn;
    entry.developer_only = developer_only;
    entry.owner = owner.empty() ? "lmse" : std::string(owner);
    tbl.emplace(key, std::move(entry));
    return true;
}

bool RegisterOrUpdate(Domain domain, std::string_view name, void* fn,
                      bool developer_only, std::string_view owner) {
    if (!fn || !IsValidBuiltinName(name)) return false;
    const std::string key = NormalizeName(name);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& tbl = st.domains[DomainIndex(domain)];
    BuiltinEntry entry{};
    entry.name = key;
    entry.fn = fn;
    entry.developer_only = developer_only;
    entry.owner = owner.empty() ? "lmse" : std::string(owner);
    tbl[key] = std::move(entry);
    return true;
}

const BuiltinEntry* Find(Domain domain, std::string_view name) {
    if (name.empty()) return nullptr;
    const std::string key = NormalizeName(name);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto& tbl = st.domains[DomainIndex(domain)];
    const auto it = tbl.find(key);
    if (it == tbl.end()) return nullptr;
    return &it->second;
}

bool Exists(Domain domain, std::string_view name) {
    return Find(domain, name) != nullptr;
}

std::vector<std::string> ListNames(Domain domain) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto& tbl = st.domains[DomainIndex(domain)];
    std::vector<std::string> out;
    out.reserve(tbl.size());
    for (const auto& kv : tbl) {
        out.push_back(kv.first);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::size_t Count(Domain domain) {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    return st.domains[DomainIndex(domain)].size();
}

void ClearAll() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    for (auto& tbl : st.domains) {
        tbl.clear();
    }
    st.features.clear();
    st.plugins.clear();
    st.SeedDefaultFeaturesUnlocked();
}

void RegisterFeature(std::string_view name) {
    if (name.empty()) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.features.emplace(NormalizeName(name));
}

bool HasFeature(std::string_view name) {
    if (name.empty()) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    return st.features.find(NormalizeName(name)) != st.features.end();
}

std::vector<std::string> ListFeatures() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    std::vector<std::string> out(st.features.begin(), st.features.end());
    std::sort(out.begin(), out.end());
    return out;
}

void RegisterPluginName(std::string_view name) {
    if (name.empty()) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.plugins.emplace(NormalizeName(name));
}

void ClearPlugins() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.plugins.clear();
}

bool HasPlugin(std::string_view name) {
    if (name.empty()) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    return st.plugins.find(NormalizeName(name)) != st.plugins.end();
}

} // namespace se::script_reg
