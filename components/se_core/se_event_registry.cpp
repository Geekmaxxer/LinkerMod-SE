#include "se_event_registry.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <mutex>
#include <unordered_map>

namespace se::events {
namespace {

constexpr std::size_t kEventCount = static_cast<std::size_t>(EventType::Count);

struct EventState {
    std::mutex mutex;
    std::array<std::vector<Listener>, kEventCount> buckets;
    std::array<std::atomic<bool>, kEventCount> has_any{};
    std::unordered_map<std::uint32_t, EventType> id_to_type;
    std::uint32_t next_id = 1;
};

EventState& State() {
    static EventState s;
    return s;
}

std::size_t TypeIdx(EventType t) {
    const auto idx = static_cast<std::size_t>(t);
    return (idx < kEventCount) ? idx : 0u;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string ToLowerCopy(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

int HexVal(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

} // namespace

std::uint32_t AddListener(EventType type, int inst, std::uint32_t func_handle,
                          std::string_view filter) {
    if ((inst != 0 && inst != 1) || func_handle == 0) {
        return 0;
    }
    const std::size_t idx = TypeIdx(type);
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    std::uint32_t id = st.next_id++;
    if (id == 0) id = st.next_id++;

    Listener l{};
    l.id = id;
    l.inst = inst;
    l.func_handle = func_handle;
    l.filter = std::string(filter);

    st.buckets[idx].push_back(std::move(l));
    st.id_to_type[id] = type;
    st.has_any[idx].store(true, std::memory_order_release);
    return id;
}

bool RemoveListener(std::uint32_t id) {
    if (id == 0) return false;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto it = st.id_to_type.find(id);
    if (it == st.id_to_type.end()) return false;

    const std::size_t idx = TypeIdx(it->second);
    st.id_to_type.erase(it);

    auto& bucket = st.buckets[idx];
    for (auto b_it = bucket.begin(); b_it != bucket.end(); ++b_it) {
        if (b_it->id == id) {
            bucket.erase(b_it);
            break;
        }
    }
    st.has_any[idx].store(!bucket.empty(), std::memory_order_release);
    return true;
}

void ClearInstance(int inst) {
    if (inst != 0 && inst != 1) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    for (std::size_t idx = 0; idx < kEventCount; ++idx) {
        auto& bucket = st.buckets[idx];
        for (auto it = bucket.begin(); it != bucket.end();) {
            if (it->inst == inst) {
                st.id_to_type.erase(it->id);
                it = bucket.erase(it);
            } else {
                ++it;
            }
        }
        st.has_any[idx].store(!bucket.empty(), std::memory_order_release);
    }
}

void ClearAll() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    for (std::size_t idx = 0; idx < kEventCount; ++idx) {
        st.buckets[idx].clear();
        st.has_any[idx].store(false, std::memory_order_release);
    }
    st.id_to_type.clear();
    st.next_id = 1;
}

bool HasListeners(EventType type) {
    return State().has_any[TypeIdx(type)].load(std::memory_order_acquire);
}

std::vector<Listener> SnapshotListeners(EventType type, std::string_view filter_match) {
    const std::size_t idx = TypeIdx(type);
    auto& st = State();
    if (!st.has_any[idx].load(std::memory_order_acquire)) {
        return {};
    }
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto& bucket = st.buckets[idx];
    std::vector<Listener> out;
    out.reserve(bucket.size());
    for (const auto& l : bucket) {
        if (l.filter.empty() || filter_match.empty() || EqualsIgnoreCase(l.filter, filter_match)) {
            out.push_back(l);
        }
    }
    return out;
}

std::size_t TotalListenerCount(int inst) {
    if (inst != 0 && inst != 1) return 0;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    std::size_t total = 0;
    for (const auto& bucket : st.buckets) {
        for (const auto& l : bucket) {
            if (l.inst == inst) ++total;
        }
    }
    return total;
}

bool ValidateChannelName(std::string_view channel) {
    if (channel.empty() || channel.size() > 64u) return false;
    for (unsigned char ch : channel) {
        if (!std::isalnum(ch) && ch != '_' && ch != '-' && ch != '.') {
            return false;
        }
    }
    return true;
}

bool EscapeNetPayload(std::string_view raw, std::string& out_escaped,
                      std::size_t max_encoded_len) {
    out_escaped.clear();
    out_escaped.reserve(raw.size() + 16u);
    for (unsigned char ch : raw) {
        const char* rep = nullptr;
        switch (ch) {
        case '~':  rep = "~7E"; break;
        case '%':  rep = "~25"; break;
        case '"':  rep = "~22"; break;
        case '\n': rep = "~0A"; break;
        case '\r': rep = "~0D"; break;
        case ';':  rep = "~3B"; break;
        case '\\': rep = "~5C"; break;
        default: break;
        }
        if (rep) {
            if (out_escaped.size() + 3u > max_encoded_len) return false;
            out_escaped.append(rep, 3u);
        } else {
            if (ch < 0x20u || ch >= 0x7Fu) {
                return false;
            }
            if (out_escaped.size() + 1u > max_encoded_len) return false;
            out_escaped.push_back(static_cast<char>(ch));
        }
    }
    return true;
}

std::string UnescapeNetPayload(std::string_view encoded) {
    std::string out;
    out.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '~' && i + 2u < encoded.size()) {
            const int hi = HexVal(encoded[i + 1u]);
            const int lo = HexVal(encoded[i + 2u]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2u;
                continue;
            }
        }
        out.push_back(encoded[i]);
    }
    return out;
}

bool NormalizeAutoloadScriptPath(std::string_view raw, int expected_inst,
                                 std::string& out_stripped_path) {
    out_stripped_path.clear();
    if (raw.empty() || raw.size() > 240u) return false;
    if (expected_inst != 0 && expected_inst != 1) return false;

    std::string norm;
    norm.reserve(raw.size());
    for (char ch : raw) {
        if (ch == '\0' || ch == '\r' || ch == '\n' || ch == ':') return false;
        norm.push_back(ch == '\\' ? '/' : ch);
    }

    while (norm.size() >= 2u && norm[0] == '.' && norm[1] == '/') {
        norm.erase(0, 2u);
    }
    if (norm.empty() || norm[0] == '/') return false;
    if (norm.find("..") != std::string::npos) return false;
    if (norm.find("//") != std::string::npos) return false;

    const std::string lower = ToLowerCopy(norm);
    const bool is_gsc = lower.size() > 4u && lower.compare(lower.size() - 4u, 4u, ".gsc") == 0;
    const bool is_csc = lower.size() > 4u && lower.compare(lower.size() - 4u, 4u, ".csc") == 0;

    if (expected_inst == 0) {
        if (is_csc) return false;
        if (is_gsc) {
            out_stripped_path = norm.substr(0, norm.size() - 4u);
        } else {
            out_stripped_path = norm;
        }
    } else {
        if (is_gsc) return false;
        if (!is_csc) return false;
        out_stripped_path = norm.substr(0, norm.size() - 4u);
    }

    return !out_stripped_path.empty();
}

bool IsSafeAutoDiscoveredClientScript(std::string_view rel_path) {
    std::string norm;
    norm.reserve(rel_path.size());
    for (char ch : rel_path) {
        if (ch == '\0' || ch == ':') return false;
        norm.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch == '\\' ? '/' : ch))));
    }
    while (norm.size() >= 2u && norm[0] == '.' && norm[1] == '/') {
        norm.erase(0, 2u);
    }
    if (norm.find("..") != std::string::npos) return false;
    if (norm.size() <= 4u || norm.compare(norm.size() - 4u, 4u, ".csc") != 0) return false;

    const bool in_scripts_csc = norm.rfind("scripts/csc/", 0) == 0;
    const bool in_clientscripts_autoload = norm.rfind("clientscripts/autoload/", 0) == 0;
    if (!in_scripts_csc && !in_clientscripts_autoload) {
        return false;
    }

    const std::size_t slash = norm.find_last_of('/');
    const std::string_view fname = (slash != std::string::npos)
        ? std::string_view(norm).substr(slash + 1u)
        : std::string_view(norm);
    if (fname.empty() || fname[0] == '_') return false;
    return true;
}

bool ShouldAutoloadScriptForMap(std::string_view stripped_path, std::string_view mapname) {
    if (stripped_path.empty()) return false;

    std::string baseMap;
    baseMap.reserve(mapname.size());
    for (char ch : mapname) {
        if (ch == '\0') break;
        baseMap.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch == '\\' ? '/' : ch))));
    }
    const std::size_t slash = baseMap.find_last_of('/');
    if (slash != std::string::npos) {
        baseMap.erase(0, slash + 1u);
    }
    if (baseMap.size() > 7u && baseMap.compare(baseMap.size() - 7u, 7u, ".d3dbsp") == 0) {
        baseMap.erase(baseMap.size() - 7u);
    }

    // Never autoload gameplay scripts into the interactive frontend menu map
    if (baseMap == "frontend" || baseMap == "so_narrative2_frontend") {
        return false;
    }

    std::string normScript;
    normScript.reserve(stripped_path.size());
    for (char ch : stripped_path) {
        normScript.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch == '\\' ? '/' : ch))));
    }
    while (normScript.size() >= 2u && normScript[0] == '.' && normScript[1] == '/') {
        normScript.erase(0, 2u);
    }

    // scripts/zm/ scripts depend on Zombies fastfile assets (e.g. maps/_zombiemode*) -> Zombies maps only
    if (normScript.rfind("scripts/zm/", 0) == 0) {
        const bool isZombieMap =
            (baseMap.rfind("zombie_", 0) == 0) ||
            (baseMap.rfind("zm_", 0) == 0) ||
            (baseMap.rfind("nazi_zombie_", 0) == 0);
        return isZombieMap;
    }

    return true;
}

} // namespace se::events
