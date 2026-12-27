#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace se::hotreload {

inline constexpr std::size_t kMaxScriptRelPathLen = 240u;

struct NormalizedScriptPath {
    bool valid = false;
    int script_instance = 0; // 0 = server (.gsc), 1 = client (.csc)
    std::string with_ext;    // lowercase, forward slashes, e.g. "scripts/zm/foo.gsc"
    std::string without_ext; // lowercase, forward slashes, e.g. "scripts/zm/foo"
    std::string error_reason;
};

struct ReloadResult {
    bool succeeded = false;
    int script_instance = 0;
    std::string script_path;
    std::uint32_t generation = 0;
    std::uint32_t rebound_count = 0;
    std::uint32_t added_count = 0;
    std::uint32_t unchanged_count = 0;
    std::string error_message;
};

// Strictly validates a loose script path (.gsc or .csc), normalizes slashes and casing,
// and rejects path traversal ('..'), drive letters, UNC paths, absolute paths, ADS (':'),
// control/wildcard characters, and Windows reserved device names.
NormalizedScriptPath ValidateAndNormalizeScriptPath(std::string_view rawPath);

// Normalizes an internal script identifier (forward slashes, lowercase, stripped .gsc/.csc).
std::string NormalizeScriptKey(std::string_view rawScriptName);

// Normalizes a script function name to lowercase ASCII.
std::string NormalizeFuncName(std::string_view rawFuncName);

class HotReloadManager {
public:
    HotReloadManager() = default;

    // Records a script's original function entry codePos during map script load.
    // Preserves the first recorded original codePos across repeated hot-reloads.
    void RecordOriginalFunction(int inst, std::string_view scriptPath,
                                std::string_view funcName, std::uintptr_t codePos);

    bool HasRecordedScript(int inst, std::string_view scriptPath) const;
    std::unordered_map<std::string, std::uintptr_t> GetOriginalFunctions(int inst, std::string_view scriptPath) const;
    std::unordered_map<std::string, std::uintptr_t> GetCurrentFunctions(int inst, std::string_view scriptPath) const;
    std::uint32_t GetGeneration(int inst, std::string_view scriptPath) const;
    std::string GetLastError(int inst, std::string_view scriptPath) const;
    std::size_t RecordedScriptCount(int inst) const;

    // Applies newly compiled function codePos entries for scriptPath by rebinding
    // original (and any prior hot-reloaded) codePos entries via se::detours::ReplaceFunc.
    // Chains cleanly with user ReplaceFunc / HookFunc calls.
    ReloadResult ApplyCompiledFunctions(int inst, std::string_view scriptPath,
                                        const std::unordered_map<std::string, std::uintptr_t>& newFunctions);

    // Records a compile failure without altering any existing mappings or generation.
    ReloadResult RecordCompileFailure(int inst, std::string_view scriptPath,
                                      std::string_view errorMessage);

    void ResetInstance(int inst);
    void ResetAll();

private:
    struct FuncEntry {
        std::uintptr_t original_pos = 0;
        std::uintptr_t current_pos = 0;
        std::vector<std::uintptr_t> historical_positions;
    };

    struct ScriptRecord {
        std::string script_key;
        int script_instance = 0;
        std::uint32_t generation = 0;
        std::unordered_map<std::string, FuncEntry> functions;
        std::string last_error;
    };

    mutable std::mutex mutex_;
    std::unordered_map<std::string, ScriptRecord> scripts_[2];
};

HotReloadManager& GlobalHotReload();

} // namespace se::hotreload
