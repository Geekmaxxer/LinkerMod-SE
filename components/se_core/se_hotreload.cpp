#include "se_hotreload.hpp"
#include "se_script_detours.hpp"

#include <algorithm>
#include <cctype>

namespace se::hotreload {
namespace {

bool ValidInst(int inst) {
    return inst == 0 || inst == 1;
}

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string_view TrimAscii(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

bool IsWindowsReservedSegment(std::string_view lowerSeg) {
    // Strip extension part before first dot (e.g. "con.gsc" -> "con")
    const std::size_t dot = lowerSeg.find('.');
    const std::string_view stem = (dot == std::string_view::npos) ? lowerSeg : lowerSeg.substr(0, dot);
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") {
        return true;
    }
    if (stem.size() == 4u && (stem.starts_with("com") || stem.starts_with("lpt"))) {
        const char d = stem[3];
        if (d >= '1' && d <= '9') {
            return true;
        }
    }
    return false;
}

bool ContainsForbiddenChar(char ch) {
    const unsigned char u = static_cast<unsigned char>(ch);
    if (u < 0x20u || u == 0x7Fu) return true;
    switch (ch) {
    case ':':
    case '*':
    case '?':
    case '"':
    case '<':
    case '>':
    case '|':
        return true;
    default:
        return false;
    }
}

} // namespace

NormalizedScriptPath ValidateAndNormalizeScriptPath(std::string_view rawPath) {
    NormalizedScriptPath res{};
    std::string_view trimmed = TrimAscii(rawPath);

    if (trimmed.empty()) {
        res.error_reason = "empty script path";
        return res;
    }
    if (trimmed.size() > kMaxScriptRelPathLen) {
        res.error_reason = "script path exceeds max length";
        return res;
    }

    // Reject UNC paths (\\server\share or //server/share) and absolute leading slashes
    if (trimmed.front() == '/' || trimmed.front() == '\\') {
        res.error_reason = "absolute or UNC script path rejected";
        return res;
    }

    // Reject drive letters (e.g. C:\foo.gsc or C:/foo.gsc) and NTFS alternate data streams (:)
    if (trimmed.size() >= 2u && std::isalpha(static_cast<unsigned char>(trimmed[0])) && trimmed[1] == ':') {
        res.error_reason = "drive-qualified script path rejected";
        return res;
    }

    std::string normalized;
    normalized.reserve(trimmed.size());
    for (char ch : trimmed) {
        if (ContainsForbiddenChar(ch)) {
            res.error_reason = "forbidden character in script path";
            return res;
        }
        if (ch == '\\') {
            normalized.push_back('/');
        } else {
            normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
    }

    // Reject trailing slash or empty/traversal/reserved segments
    if (normalized.back() == '/') {
        res.error_reason = "trailing slash in script path";
        return res;
    }

    std::size_t start = 0;
    while (start <= normalized.size()) {
        const std::size_t slash = normalized.find('/', start);
        const std::string_view seg = (slash == std::string::npos)
            ? std::string_view(normalized).substr(start)
            : std::string_view(normalized).substr(start, slash - start);

        if (seg.empty()) {
            res.error_reason = "empty path segment rejected";
            return res;
        }
        if (seg == "." || seg == "..") {
            res.error_reason = "path traversal segment rejected";
            return res;
        }
        if (seg.back() == ' ' || seg.back() == '.') {
            res.error_reason = "invalid trailing dot or space in path segment";
            return res;
        }
        if (IsWindowsReservedSegment(seg)) {
            res.error_reason = "reserved Windows device name rejected";
            return res;
        }

        if (slash == std::string::npos) break;
        start = slash + 1u;
    }

    // Require .gsc (server) or .csc (client) extension
    if (normalized.size() > 4u && normalized.ends_with(".gsc")) {
        res.script_instance = 0;
        res.with_ext = normalized;
        res.without_ext = normalized.substr(0, normalized.size() - 4u);
    } else if (normalized.size() > 4u && normalized.ends_with(".csc")) {
        res.script_instance = 1;
        res.with_ext = normalized;
        res.without_ext = normalized.substr(0, normalized.size() - 4u);
    } else {
        res.error_reason = "script path must end with .gsc or .csc";
        return res;
    }

    // Ensure basename before extension is non-empty (reject ".gsc" or "dir/.gsc")
    const std::size_t lastSlash = res.without_ext.rfind('/');
    const std::string_view baseStem = (lastSlash == std::string::npos)
        ? std::string_view(res.without_ext)
        : std::string_view(res.without_ext).substr(lastSlash + 1u);
    if (baseStem.empty()) {
        res.error_reason = "missing script filename stem";
        return res;
    }

    res.valid = true;
    return res;
}

std::string NormalizeScriptKey(std::string_view rawScriptName) {
    std::string_view trimmed = TrimAscii(rawScriptName);
    std::string out;
    out.reserve(trimmed.size());
    for (char ch : trimmed) {
        if (ch == '\\') {
            out.push_back('/');
        } else {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
    }
    while (!out.empty() && out.front() == '/') {
        out.erase(out.begin());
    }
    if (out.size() > 4u && (out.ends_with(".gsc") || out.ends_with(".csc"))) {
        out.resize(out.size() - 4u);
    }
    return out;
}

std::string NormalizeFuncName(std::string_view rawFuncName) {
    return ToLowerAscii(TrimAscii(rawFuncName));
}

void HotReloadManager::RecordOriginalFunction(int inst, std::string_view scriptPath,
                                              std::string_view funcName, std::uintptr_t codePos) {
    if (!ValidInst(inst) || codePos == 0) return;
    const std::string key = NormalizeScriptKey(scriptPath);
    const std::string fn = NormalizeFuncName(funcName);
    if (key.empty() || fn.empty()) return;

    std::lock_guard<std::mutex> lock(mutex_);
    auto& rec = scripts_[inst][key];
    if (rec.script_key.empty()) {
        rec.script_key = key;
        rec.script_instance = inst;
    }
    auto& entry = rec.functions[fn];
    if (entry.original_pos == 0) {
        entry.original_pos = codePos;
        entry.current_pos = codePos;
    }
}

bool HotReloadManager::HasRecordedScript(int inst, std::string_view scriptPath) const {
    if (!ValidInst(inst)) return false;
    const std::string key = NormalizeScriptKey(scriptPath);
    if (key.empty()) return false;

    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = scripts_[inst].find(key);
    return it != scripts_[inst].end() && !it->second.functions.empty();
}

std::unordered_map<std::string, std::uintptr_t> HotReloadManager::GetOriginalFunctions(
    int inst, std::string_view scriptPath) const {
    std::unordered_map<std::string, std::uintptr_t> out;
    if (!ValidInst(inst)) return out;
    const std::string key = NormalizeScriptKey(scriptPath);
    if (key.empty()) return out;

    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = scripts_[inst].find(key);
    if (it == scripts_[inst].end()) return out;
    for (const auto& kv : it->second.functions) {
        out.emplace(kv.first, kv.second.original_pos);
    }
    return out;
}

std::unordered_map<std::string, std::uintptr_t> HotReloadManager::GetCurrentFunctions(
    int inst, std::string_view scriptPath) const {
    std::unordered_map<std::string, std::uintptr_t> out;
    if (!ValidInst(inst)) return out;
    const std::string key = NormalizeScriptKey(scriptPath);
    if (key.empty()) return out;

    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = scripts_[inst].find(key);
    if (it == scripts_[inst].end()) return out;
    for (const auto& kv : it->second.functions) {
        out.emplace(kv.first, kv.second.current_pos);
    }
    return out;
}

std::uint32_t HotReloadManager::GetGeneration(int inst, std::string_view scriptPath) const {
    if (!ValidInst(inst)) return 0u;
    const std::string key = NormalizeScriptKey(scriptPath);
    if (key.empty()) return 0u;

    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = scripts_[inst].find(key);
    return (it != scripts_[inst].end()) ? it->second.generation : 0u;
}

std::string HotReloadManager::GetLastError(int inst, std::string_view scriptPath) const {
    if (!ValidInst(inst)) return {};
    const std::string key = NormalizeScriptKey(scriptPath);
    if (key.empty()) return {};

    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = scripts_[inst].find(key);
    return (it != scripts_[inst].end()) ? it->second.last_error : std::string{};
}

std::size_t HotReloadManager::RecordedScriptCount(int inst) const {
    if (!ValidInst(inst)) return 0u;
    std::lock_guard<std::mutex> lock(mutex_);
    return scripts_[inst].size();
}

ReloadResult HotReloadManager::ApplyCompiledFunctions(
    int inst, std::string_view scriptPath,
    const std::unordered_map<std::string, std::uintptr_t>& newFunctions) {
    ReloadResult res{};
    res.script_instance = inst;
    res.script_path = std::string(scriptPath);

    if (!ValidInst(inst)) {
        res.error_message = "invalid script instance";
        return res;
    }

    const std::string key = NormalizeScriptKey(scriptPath);
    if (key.empty()) {
        res.error_message = "empty script key";
        return res;
    }
    if (newFunctions.empty()) {
        return RecordCompileFailure(inst, scriptPath, "no compiled functions found in script");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto& rec = scripts_[inst][key];
    if (rec.script_key.empty()) {
        rec.script_key = key;
        rec.script_instance = inst;
    }

    // Normalize input map and validate all non-zero codePos entries before mutating state
    std::vector<std::pair<std::string, std::uintptr_t>> normalizedFuncs;
    normalizedFuncs.reserve(newFunctions.size());
    for (const auto& kv : newFunctions) {
        const std::string fn = NormalizeFuncName(kv.first);
        if (fn.empty() || kv.second == 0) continue;
        normalizedFuncs.emplace_back(fn, kv.second);
    }
    if (normalizedFuncs.empty()) {
        rec.last_error = "no valid compiled function addresses";
        res.generation = rec.generation;
        res.error_message = rec.last_error;
        return res;
    }

    for (const auto& item : normalizedFuncs) {
        const std::string& fn = item.first;
        const std::uintptr_t newPos = item.second;

        auto it = rec.functions.find(fn);
        if (it == rec.functions.end()) {
            FuncEntry added{};
            added.original_pos = newPos;
            added.current_pos = newPos;
            rec.functions.emplace(fn, std::move(added));
            ++res.added_count;
            continue;
        }

        FuncEntry& entry = it->second;
        if (newPos == entry.current_pos) {
            ++res.unchanged_count;
            continue;
        }

        // Always rebind original entry point -> newPos so repeated reloads stay O(1)
        // and chain cleanly beneath any user HookFunc wrappers on original_pos.
        if (entry.original_pos != 0 && entry.original_pos != newPos) {
            se::detours::ReplaceFunc(inst, entry.original_pos, newPos);
        }

        // Also rebind any previously active hot-reloaded versions so running loops
        // compiled in generation N immediately pick up generation N+1 calls.
        if (entry.current_pos != 0 && entry.current_pos != entry.original_pos && entry.current_pos != newPos) {
            if (std::find(entry.historical_positions.begin(), entry.historical_positions.end(),
                          entry.current_pos) == entry.historical_positions.end()) {
                entry.historical_positions.push_back(entry.current_pos);
            }
        }
        for (std::uintptr_t oldPos : entry.historical_positions) {
            if (oldPos != 0 && oldPos != newPos) {
                se::detours::ReplaceFunc(inst, oldPos, newPos);
            }
        }

        entry.current_pos = newPos;
        ++res.rebound_count;
    }

    ++rec.generation;
    rec.last_error.clear();

    res.succeeded = true;
    res.generation = rec.generation;
    return res;
}

ReloadResult HotReloadManager::RecordCompileFailure(int inst, std::string_view scriptPath,
                                                    std::string_view errorMessage) {
    ReloadResult res{};
    res.succeeded = false;
    res.script_instance = inst;
    res.script_path = std::string(scriptPath);
    res.error_message = errorMessage.empty() ? "compile error" : std::string(errorMessage);

    if (!ValidInst(inst)) {
        return res;
    }

    const std::string key = NormalizeScriptKey(scriptPath);
    if (key.empty()) {
        return res;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto& rec = scripts_[inst][key];
    if (rec.script_key.empty()) {
        rec.script_key = key;
        rec.script_instance = inst;
    }
    rec.last_error = res.error_message;
    res.generation = rec.generation;
    return res;
}

void HotReloadManager::ResetInstance(int inst) {
    if (!ValidInst(inst)) return;
    std::lock_guard<std::mutex> lock(mutex_);
    scripts_[inst].clear();
}

void HotReloadManager::ResetAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    scripts_[0].clear();
    scripts_[1].clear();
}

HotReloadManager& GlobalHotReload() {
    static HotReloadManager instance;
    return instance;
}

} // namespace se::hotreload
