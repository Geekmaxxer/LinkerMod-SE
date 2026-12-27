#include "se_runtime_assets.hpp"
#include "se_sandbox_fs.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

// Isolate vendored stb_truetype.h warnings strictly to the third-party header
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wdouble-promotion"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#pragma clang diagnostic ignored "-Wconversion"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4189 4244 4267 4456 4505)
#endif

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "../shared/stb_truetype.h"

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace se::runtime_assets {

namespace detail {
std::atomic<std::uint32_t> g_loc_count{0u};
std::atomic<std::uint32_t> g_table_count{0u};
std::atomic<std::uint32_t> g_fx_count{0u};
std::atomic<std::uint32_t> g_font_count{0u};
} // namespace detail

namespace {

bool IsAsciiSpace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string TrimAscii(std::string_view s) {
    std::size_t start = 0u;
    std::size_t end = s.size();
    while (start < end && IsAsciiSpace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    while (end > start && IsAsciiSpace(static_cast<unsigned char>(s[end - 1u]))) {
        --end;
    }
    return std::string(s.substr(start, end - start));
}

std::string NormalizeKey(std::string_view key, std::size_t maxLen = 256u) {
    std::size_t start = 0u;
    std::size_t end = key.size();
    while (start < end && IsAsciiSpace(static_cast<unsigned char>(key[start]))) {
        ++start;
    }
    while (end > start && IsAsciiSpace(static_cast<unsigned char>(key[end - 1u]))) {
        --end;
    }
    const std::string_view trimmed = key.substr(start, end - start);
    if (trimmed.empty() || trimmed.size() > maxLen) {
        return {};
    }
    std::string out;
    out.reserve(trimmed.size());
    for (unsigned char c : trimmed) {
        if (c < 0x20u || c == 0x7Fu) {
            return {};
        }
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string NormalizeTableName(std::string_view name) {
    std::string out = NormalizeKey(name, 256u);
    for (char& c : out) {
        if (c == '\\') c = '/';
    }
    return out;
}

bool HasAllowedExt(const std::filesystem::path& p, const std::vector<std::string>& allowedExts) {
    std::string ext = p.extension().string();
    for (char& c : ext) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    for (const auto& allowed : allowedExts) {
        if (ext == allowed) return true;
    }
    return false;
}

bool ReadSandboxedFileBytes(const std::filesystem::path& modRoot,
                            std::string_view relPath,
                            const std::vector<std::string>& allowedExts,
                            std::vector<std::uint8_t>& outBytes,
                            std::string* outError) {
    outBytes.clear();
    if (modRoot.empty()) {
        if (outError) *outError = "modRoot is empty";
        return false;
    }

    std::filesystem::path absPath;
    if (!se::sfs::ResolveSandboxPath(modRoot, relPath, false, absPath, outError)) {
        return false;
    }
    if (!HasAllowedExt(absPath, allowedExts)) {
        if (outError) *outError = "file extension not allowed";
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::exists(absPath, ec) || !std::filesystem::is_regular_file(absPath, ec)) {
        if (outError) *outError = "file does not exist";
        return false;
    }

    const auto fileSize = std::filesystem::file_size(absPath, ec);
    if (ec || fileSize == 0u || fileSize > se::sfs::kMaxFileBytes) {
        if (outError) *outError = "file is empty or exceeds size limit";
        return false;
    }

    std::ifstream ifs(absPath, std::ios::binary);
    if (!ifs.is_open()) {
        if (outError) *outError = "failed to open file";
        return false;
    }

    outBytes.resize(static_cast<std::size_t>(fileSize));
    if (!ifs.read(reinterpret_cast<char*>(outBytes.data()), static_cast<std::streamsize>(fileSize))) {
        outBytes.clear();
        if (outError) *outError = "failed to read file";
        return false;
    }
    return true;
}

std::string UnescapeQuoted(std::string_view raw) {
    std::string trimmed = TrimAscii(raw);
    if (trimmed.size() >= 2u && trimmed.front() == '"' && trimmed.back() == '"') {
        std::string out;
        out.reserve(trimmed.size() - 2u);
        for (std::size_t i = 1u; i + 1u < trimmed.size(); ++i) {
            if (trimmed[i] == '\\' && i + 2u < trimmed.size()) {
                const char next = trimmed[i + 1u];
                if (next == 'n') { out.push_back('\n'); ++i; continue; }
                if (next == 'r') { out.push_back('\r'); ++i; continue; }
                if (next == 't') { out.push_back('\t'); ++i; continue; }
                if (next == '"' || next == '\\') { out.push_back(next); ++i; continue; }
            }
            out.push_back(trimmed[i]);
        }
        return out;
    }
    return trimmed;
}

bool CaseInsensitiveEquals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0u; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// =========================================================================
// LocalizedString Storage
// =========================================================================

std::shared_mutex g_locMutex;
// Append-only storage keeps every returned const char* valid until ResetAll().
std::deque<std::string> g_locPool;
std::unordered_map<std::string, const char*> g_locMap;

// =========================================================================
// StringTable Storage
// =========================================================================

struct StoredStringTable {
    std::string ownedName;
    std::vector<std::string> ownedStrings;
    std::vector<RuntimeStringTableCell> cells;
    std::vector<std::int16_t> sortedIndices;
    RuntimeStringTable retail{};
};

std::shared_mutex g_tableMutex;
std::unordered_map<std::string, std::unique_ptr<StoredStringTable>> g_tables;
std::vector<std::unique_ptr<StoredStringTable>> g_retiredTables;

// RFC 4180 CSV parser
std::vector<std::vector<std::string>> ParseCsvRows(std::string_view csv) {
    std::size_t i = 0u;
    // Strip UTF-8 BOM if present
    if (csv.size() >= 3u &&
        static_cast<unsigned char>(csv[0]) == 0xEFu &&
        static_cast<unsigned char>(csv[1]) == 0xBBu &&
        static_cast<unsigned char>(csv[2]) == 0xBFu) {
        i = 3u;
    }

    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> currentRow;
    std::string field;
    bool inQuotes = false;
    bool fieldStarted = false;
    bool trailingComma = false;

    auto pushField = [&]() {
        currentRow.push_back(std::move(field));
        field.clear();
        fieldStarted = false;
        trailingComma = false;
    };

    auto pushRow = [&]() {
        if (!currentRow.empty() || fieldStarted || trailingComma) {
            pushField();
            rows.push_back(std::move(currentRow));
            currentRow.clear();
        }
    };

    while (i < csv.size()) {
        const char ch = csv[i];
        if (inQuotes) {
            if (ch == '"') {
                if (i + 1u < csv.size() && csv[i + 1u] == '"') {
                    field.push_back('"');
                    i += 2u;
                } else {
                    inQuotes = false;
                    ++i;
                }
            } else {
                field.push_back(ch);
                ++i;
            }
        } else {
            if (ch == '"' && !fieldStarted) {
                inQuotes = true;
                fieldStarted = true;
                trailingComma = false;
                ++i;
            } else if (ch == ',') {
                pushField();
                trailingComma = true;
                ++i;
            } else if (ch == '\r') {
                if (i + 1u < csv.size() && csv[i + 1u] == '\n') {
                    i += 2u;
                } else {
                    ++i;
                }
                pushRow();
            } else if (ch == '\n') {
                ++i;
                pushRow();
            } else {
                field.push_back(ch);
                fieldStarted = true;
                trailingComma = false;
                ++i;
            }
        }
    }

    pushRow();
    return rows;
}

// =========================================================================
// FX Modulation Storage
// =========================================================================

std::shared_mutex g_fxMutex;
std::unordered_map<std::string, FxModulation> g_fxOverrides;

// =========================================================================
// Font Atlas Storage
// =========================================================================

std::shared_mutex g_fontMutex;
std::unordered_map<std::string, std::shared_ptr<LoadedFontAtlas>> g_fonts;
std::vector<std::shared_ptr<LoadedFontAtlas>> g_retiredFonts;
std::atomic<std::uint64_t> g_fontGenCounter{1u};

} // namespace

// =========================================================================
// 1. LocalizedStrings Implementation
// =========================================================================

bool SetLocalizedString(std::string_view key, std::string_view utf8Text) {
    const std::string normKey = NormalizeKey(key, 256u);
    if (normKey.empty()) {
        return false;
    }

    std::unique_lock<std::shared_mutex> lock(g_locMutex);
    if (g_locMap.find(normKey) == g_locMap.end() && g_locMap.size() >= kMaxLocalizedStrings) {
        return false;
    }
    g_locPool.emplace_back(utf8Text);
    const char* stablePtr = g_locPool.back().c_str();
    g_locMap[normKey] = stablePtr;
    detail::g_loc_count.store(static_cast<std::uint32_t>(g_locMap.size()), std::memory_order_release);
    return true;
}

bool ClearLocalizedString(std::string_view key) {
    if (!HasLocalizedOverrides()) return false;
    const std::string normKey = NormalizeKey(key, 256u);
    if (normKey.empty()) return false;

    std::unique_lock<std::shared_mutex> lock(g_locMutex);
    if (g_locMap.erase(normKey) > 0u) {
        detail::g_loc_count.store(static_cast<std::uint32_t>(g_locMap.size()), std::memory_order_release);
        return true;
    }
    return false;
}

void ClearAllLocalizedStrings() {
    std::unique_lock<std::shared_mutex> lock(g_locMutex);
    g_locMap.clear();
    detail::g_loc_count.store(0u, std::memory_order_release);
}

bool LoadLocalizedText(std::string_view text, std::size_t* outLoadedCount) {
    if (outLoadedCount) *outLoadedCount = 0u;

    // Strip UTF-8 BOM if present
    if (text.size() >= 3u &&
        static_cast<unsigned char>(text[0]) == 0xEFu &&
        static_cast<unsigned char>(text[1]) == 0xBBu &&
        static_cast<unsigned char>(text[2]) == 0xBFu) {
        text.remove_prefix(3u);
    }

    std::string pendingRef;
    std::size_t loaded = 0u;
    std::size_t pos = 0u;

    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view rawLine = text.substr(pos, nl - pos);
        pos = (nl < text.size()) ? (nl + 1u) : text.size();

        std::string line = TrimAscii(rawLine);
        if (line.empty()) continue;
        if (line[0] == '#' || (line.size() >= 2u && line[0] == '/' && line[1] == '/')) {
            continue;
        }

        // Standard CoD .str directives: REFERENCE <KEY> followed by LANG_ENGLISH "<TEXT>"
        std::size_t sp = 0u;
        while (sp < line.size() && !IsAsciiSpace(static_cast<unsigned char>(line[sp]))) {
            ++sp;
        }
        const std::string_view firstTok(line.data(), sp);
        const std::string_view rest = (sp < line.size()) ? std::string_view(line).substr(sp) : std::string_view{};

        if (CaseInsensitiveEquals(firstTok, "REFERENCE")) {
            pendingRef = TrimAscii(rest);
            continue;
        }
        if (firstTok.size() >= 12u && CaseInsensitiveEquals(firstTok.substr(0u, 12u), "LANG_ENGLISH")) {
            if (!pendingRef.empty()) {
                const std::string val = UnescapeQuoted(rest);
                if (SetLocalizedString(pendingRef, val)) {
                    ++loaded;
                }
                pendingRef.clear();
            }
            continue;
        }
        if (CaseInsensitiveEquals(firstTok, "VERSION") ||
            CaseInsensitiveEquals(firstTok, "CONFIG") ||
            CaseInsensitiveEquals(firstTok, "FILENOTES") ||
            CaseInsensitiveEquals(firstTok, "ENDMARKER") ||
            (firstTok.size() >= 5u && CaseInsensitiveEquals(firstTok.substr(0u, 5u), "LANG_"))) {
            continue;
        }

        // Fallback: KEY=VALUE lines
        const std::size_t eq = line.find('=');
        if (eq != std::string::npos && eq > 0u) {
            const std::string key = TrimAscii(std::string_view(line).substr(0u, eq));
            const std::string val = UnescapeQuoted(std::string_view(line).substr(eq + 1u));
            if (!key.empty() && SetLocalizedString(key, val)) {
                ++loaded;
            }
            pendingRef.clear();
        }
    }

    if (outLoadedCount) *outLoadedCount = loaded;
    return loaded > 0u;
}

bool LoadLocalizedFile(const std::filesystem::path& modRoot,
                       std::string_view relStrPath,
                       std::string* outError,
                       std::size_t* outLoadedCount) {
    if (outLoadedCount) *outLoadedCount = 0u;
    std::vector<std::uint8_t> bytes;
    if (!ReadSandboxedFileBytes(modRoot, relStrPath, {".str", ".txt", ".loc"}, bytes, outError)) {
        return false;
    }
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const bool ok = LoadLocalizedText(text, outLoadedCount);
    if (!ok && outError) {
        *outError = "no valid localized entries found in file";
    }
    return ok;
}

const char* LookupLocalizedString(std::string_view key) noexcept {
    if (!HasLocalizedOverrides()) {
        return nullptr;
    }
    const std::string normKey = NormalizeKey(key, 256u);
    if (normKey.empty()) {
        return nullptr;
    }
    std::shared_lock<std::shared_mutex> lock(g_locMutex);
    const auto it = g_locMap.find(normKey);
    return (it != g_locMap.end()) ? it->second : nullptr;
}

std::size_t LocalizedStringCount() noexcept {
    return static_cast<std::size_t>(detail::g_loc_count.load(std::memory_order_acquire));
}

// =========================================================================
// 2. Runtime StringTables Implementation
// =========================================================================

std::int32_t HashStringTableCell(std::string_view value) noexcept {
    std::uint32_t h = 5381u;
    for (unsigned char c : value) {
        h = (h * 33u) + static_cast<std::uint32_t>(std::tolower(c));
    }
    return static_cast<std::int32_t>(h);
}

bool LoadStringTableCsv(std::string_view virtualName,
                        std::string_view csvText,
                        std::string* outError) {
    const std::string normName = NormalizeTableName(virtualName);
    if (normName.empty()) {
        if (outError) *outError = "invalid or empty virtual StringTable name";
        return false;
    }

    auto rows = ParseCsvRows(csvText);
    if (rows.empty()) {
        if (outError) *outError = "CSV contains no rows";
        return false;
    }

    std::size_t maxCols = 0u;
    for (const auto& r : rows) {
        if (r.size() > maxCols) maxCols = r.size();
    }
    if (maxCols == 0u) {
        if (outError) *outError = "CSV contains no columns";
        return false;
    }

    const std::size_t totalCells = rows.size() * maxCols;
    if (totalCells > kMaxStringTableCells) {
        if (outError) *outError = "CSV cell count exceeds retail int16 cellIndex limit (32767)";
        return false;
    }

    auto stored = std::make_unique<StoredStringTable>();
    stored->ownedName = normName;
    stored->ownedStrings.reserve(totalCells);
    stored->cells.resize(totalCells);
    stored->sortedIndices.resize(totalCells);

    for (std::size_t r = 0u; r < rows.size(); ++r) {
        for (std::size_t c = 0u; c < maxCols; ++c) {
            const std::size_t idx = r * maxCols + c;
            if (c < rows[r].size()) {
                stored->ownedStrings.push_back(std::move(rows[r][c]));
            } else {
                stored->ownedStrings.emplace_back();
            }
            stored->cells[idx].string = stored->ownedStrings.back().c_str();
            stored->cells[idx].hash = HashStringTableCell(stored->ownedStrings.back());
            stored->sortedIndices[idx] = static_cast<std::int16_t>(idx);
        }
    }

    // Sort cellIndex ascending by hash (matching retail binary search at 0x006207D0)
    std::sort(stored->sortedIndices.begin(), stored->sortedIndices.end(),
              [&](std::int16_t a, std::int16_t b) {
                  const std::int32_t ha = stored->cells[static_cast<std::size_t>(a)].hash;
                  const std::int32_t hb = stored->cells[static_cast<std::size_t>(b)].hash;
                  if (ha != hb) return ha < hb;
                  return a < b;
              });

    stored->retail.name = stored->ownedName.c_str();
    stored->retail.columnCount = static_cast<std::int32_t>(maxCols);
    stored->retail.rowCount = static_cast<std::int32_t>(rows.size());
    stored->retail.values = stored->cells.data();
    stored->retail.cellIndex = stored->sortedIndices.data();

    std::unique_lock<std::shared_mutex> lock(g_tableMutex);
    auto it = g_tables.find(normName);
    if (it == g_tables.end()) {
        if (g_tables.size() >= kMaxStringTables) {
            if (outError) *outError = "StringTable override capacity reached";
            return false;
        }
        g_tables.emplace(normName, std::move(stored));
    } else {
        // Retire old allocation until ResetAll() so in-flight pointers remain safe
        g_retiredTables.push_back(std::move(it->second));
        it->second = std::move(stored);
    }
    detail::g_table_count.store(static_cast<std::uint32_t>(g_tables.size()), std::memory_order_release);
    return true;
}

bool LoadStringTableFile(const std::filesystem::path& modRoot,
                         std::string_view virtualName,
                         std::string_view relCsvPath,
                         std::string* outError) {
    std::vector<std::uint8_t> bytes;
    if (!ReadSandboxedFileBytes(modRoot, relCsvPath, {".csv", ".txt"}, bytes, outError)) {
        return false;
    }
    const std::string_view csvText(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return LoadStringTableCsv(virtualName, csvText, outError);
}

bool UnloadStringTable(std::string_view virtualName) {
    if (!HasStringTableOverrides()) return false;
    const std::string normName = NormalizeTableName(virtualName);
    if (normName.empty()) return false;

    std::unique_lock<std::shared_mutex> lock(g_tableMutex);
    auto it = g_tables.find(normName);
    if (it == g_tables.end()) return false;
    g_retiredTables.push_back(std::move(it->second));
    g_tables.erase(it);
    detail::g_table_count.store(static_cast<std::uint32_t>(g_tables.size()), std::memory_order_release);
    return true;
}

const RuntimeStringTable* LookupStringTable(std::string_view virtualName) noexcept {
    if (!HasStringTableOverrides()) {
        return nullptr;
    }
    const std::string normName = NormalizeTableName(virtualName);
    if (normName.empty()) {
        return nullptr;
    }
    std::shared_lock<std::shared_mutex> lock(g_tableMutex);
    const auto it = g_tables.find(normName);
    return (it != g_tables.end()) ? &it->second->retail : nullptr;
}

const void* LookupStringTablePtr(std::string_view virtualName) noexcept {
    return static_cast<const void*>(LookupStringTable(virtualName));
}

std::string TableLookup(std::string_view virtualName,
                        int comparisonColumn,
                        std::string_view searchValue,
                        int returnColumn) {
    if (!HasStringTableOverrides() || comparisonColumn < 0 || returnColumn < 0) {
        return {};
    }
    const std::string normName = NormalizeTableName(virtualName);
    if (normName.empty()) return {};

    std::shared_lock<std::shared_mutex> lock(g_tableMutex);
    const auto it = g_tables.find(normName);
    if (it == g_tables.end()) return {};

    const RuntimeStringTable& tbl = it->second->retail;
    if (tbl.columnCount <= 0 || tbl.rowCount <= 0 ||
        comparisonColumn >= tbl.columnCount || returnColumn >= tbl.columnCount) {
        return {};
    }

    const std::int32_t targetHash = HashStringTableCell(searchValue);
    const int totalCells = tbl.rowCount * tbl.columnCount;

    // Binary search on cellIndex sorted by cell hash (matching retail 0x006207D0)
    auto lower = std::lower_bound(
        tbl.cellIndex, tbl.cellIndex + totalCells, targetHash,
        [&](std::int16_t cellIdx, std::int32_t hashVal) {
            return tbl.values[cellIdx].hash < hashVal;
        });

    for (const std::int16_t* p = lower; p < tbl.cellIndex + totalCells; ++p) {
        const int cellIdx = static_cast<int>(*p);
        if (tbl.values[cellIdx].hash != targetHash) break;
        const int col = cellIdx % tbl.columnCount;
        if (col != comparisonColumn) continue;
        const char* cellStr = tbl.values[cellIdx].string;
        if (cellStr && CaseInsensitiveEquals(cellStr, searchValue)) {
            const int row = cellIdx / tbl.columnCount;
            const char* retStr = tbl.values[row * tbl.columnCount + returnColumn].string;
            return retStr ? std::string(retStr) : std::string{};
        }
    }
    return {};
}

std::string TableLookupRow(std::string_view virtualName, int row, int column) {
    if (!HasStringTableOverrides() || row < 0 || column < 0) {
        return {};
    }
    const std::string normName = NormalizeTableName(virtualName);
    if (normName.empty()) return {};

    std::shared_lock<std::shared_mutex> lock(g_tableMutex);
    const auto it = g_tables.find(normName);
    if (it == g_tables.end()) return {};

    const RuntimeStringTable& tbl = it->second->retail;
    if (row >= tbl.rowCount || column >= tbl.columnCount) {
        return {};
    }
    const char* s = tbl.values[row * tbl.columnCount + column].string;
    return s ? std::string(s) : std::string{};
}

std::size_t StringTableCount() noexcept {
    return static_cast<std::size_t>(detail::g_table_count.load(std::memory_order_acquire));
}

// =========================================================================
// 3. FX Modulation Implementation
// =========================================================================

bool SetFxTint(std::string_view fxNameOrId,
               const float rgb[3],
               float alpha,
               float sizeScale,
               float speedScale) {
    if (!rgb) return false;
    const std::string normKey = NormalizeTableName(fxNameOrId);
    if (normKey.empty()) return false;

    auto safeClamp = [](float v, float lo, float hi, float defVal) {
        return std::isfinite(v) ? std::clamp(v, lo, hi) : defVal;
    };

    FxModulation mod{};
    mod.r = safeClamp(rgb[0], 0.0f, 4.0f, 1.0f);
    mod.g = safeClamp(rgb[1], 0.0f, 4.0f, 1.0f);
    mod.b = safeClamp(rgb[2], 0.0f, 4.0f, 1.0f);
    mod.alpha = safeClamp(alpha, 0.0f, 4.0f, 1.0f);
    mod.sizeScale = safeClamp(sizeScale, 0.05f, 20.0f, 1.0f);
    mod.speedScale = safeClamp(speedScale, 0.05f, 20.0f, 1.0f);

    std::unique_lock<std::shared_mutex> lock(g_fxMutex);
    if (g_fxOverrides.find(normKey) == g_fxOverrides.end() && g_fxOverrides.size() >= kMaxFxOverrides) {
        return false;
    }
    g_fxOverrides[normKey] = mod;
    detail::g_fx_count.store(static_cast<std::uint32_t>(g_fxOverrides.size()), std::memory_order_release);
    return true;
}

bool ClearFxTint(std::string_view fxNameOrId) {
    if (!HasFxOverrides()) return false;
    const std::string normKey = NormalizeTableName(fxNameOrId);
    if (normKey.empty()) return false;

    std::unique_lock<std::shared_mutex> lock(g_fxMutex);
    if (g_fxOverrides.erase(normKey) > 0u) {
        detail::g_fx_count.store(static_cast<std::uint32_t>(g_fxOverrides.size()), std::memory_order_release);
        return true;
    }
    return false;
}

void ClearAllFxTints() {
    std::unique_lock<std::shared_mutex> lock(g_fxMutex);
    g_fxOverrides.clear();
    detail::g_fx_count.store(0u, std::memory_order_release);
}

bool GetFxTint(std::string_view fxNameOrId, FxModulation& out) {
    if (!HasFxOverrides()) return false;
    const std::string normKey = NormalizeTableName(fxNameOrId);
    if (normKey.empty()) return false;

    std::shared_lock<std::shared_mutex> lock(g_fxMutex);
    const auto it = g_fxOverrides.find(normKey);
    if (it == g_fxOverrides.end()) return false;
    out = it->second;
    return true;
}

std::size_t FxOverrideCount() noexcept {
    return static_cast<std::size_t>(detail::g_fx_count.load(std::memory_order_acquire));
}

// =========================================================================
// 4. TrueType / OpenType Font Rasterizer Implementation
// =========================================================================

const GlyphMetrics* LoadedFontAtlas::FindGlyph(std::uint32_t codepoint) const noexcept {
    if (codepoint < static_cast<std::uint32_t>(firstCodepoint)) {
        return nullptr;
    }
    const std::size_t idx = static_cast<std::size_t>(codepoint - static_cast<std::uint32_t>(firstCodepoint));
    if (idx < glyphs.size() && glyphs[idx].codepoint == codepoint) {
        return &glyphs[idx];
    }
    return nullptr;
}

bool LoadFontFromMemory(std::string_view fontId,
                        const std::uint8_t* ttfBytes,
                        std::size_t sizeBytes,
                        float pixelSize,
                        FontGlyphPreset preset,
                        std::string* outError) {
    const std::string normId = NormalizeKey(fontId, 128u);
    if (normId.empty()) {
        if (outError) *outError = "invalid or empty fontId";
        return false;
    }
    if (!ttfBytes || sizeBytes < 12u || sizeBytes > se::sfs::kMaxFileBytes) {
        if (outError) *outError = "invalid font data buffer size";
        return false;
    }
    if (!std::isfinite(pixelSize) || pixelSize < 6.0f || pixelSize > 128.0f) {
        if (outError) *outError = "pixelSize out of range [6, 128]";
        return false;
    }

    const int fontOffset = stbtt_GetFontOffsetForIndex(ttfBytes, 0);
    if (fontOffset < 0 || static_cast<std::size_t>(fontOffset) >= sizeBytes) {
        if (outError) *outError = "invalid TrueType/OpenType header";
        return false;
    }

    stbtt_fontinfo fontInfo{};
    if (!stbtt_InitFont(&fontInfo, ttfBytes, fontOffset)) {
        if (outError) *outError = "stbtt_InitFont failed";
        return false;
    }

    const int firstChar = 32;
    const int numChars = (preset == FontGlyphPreset::ExtendedLatin) ? (256 - 32) : (127 - 32);

    int rawAscent = 0;
    int rawDescent = 0;
    int rawLineGap = 0;
    stbtt_GetFontVMetrics(&fontInfo, &rawAscent, &rawDescent, &rawLineGap);
    const float scale = stbtt_ScaleForPixelHeight(&fontInfo, pixelSize);

    std::vector<stbtt_bakedchar> baked(static_cast<std::size_t>(numChars));
    std::vector<std::uint8_t> alphaBmp;
    int atlasW = (preset == FontGlyphPreset::ExtendedLatin || pixelSize > 32.0f) ? 512 : 256;
    int atlasH = atlasW;
    bool bakedOk = false;

    while (atlasW <= 2048 && atlasH <= 2048) {
        alphaBmp.assign(static_cast<std::size_t>(atlasW) * static_cast<std::size_t>(atlasH), 0u);
        const int res = stbtt_BakeFontBitmap(
            ttfBytes, fontOffset, pixelSize,
            alphaBmp.data(), atlasW, atlasH,
            firstChar, numChars, baked.data());
        if (res > 0) {
            bakedOk = true;
            break;
        }
        if (atlasW == atlasH) {
            atlasW *= 2;
        } else {
            atlasH *= 2;
        }
    }

    if (!bakedOk) {
        if (outError) *outError = "font glyphs did not fit into 2048x2048 atlas";
        return false;
    }

    auto atlas = std::make_shared<LoadedFontAtlas>();
    atlas->fontId = normId;
    atlas->pixelSize = pixelSize;
    atlas->preset = preset;
    atlas->atlasWidth = atlasW;
    atlas->atlasHeight = atlasH;
    atlas->ascent = static_cast<float>(rawAscent) * scale;
    atlas->descent = static_cast<float>(rawDescent) * scale;
    atlas->lineGap = static_cast<float>(rawLineGap) * scale;
    atlas->lineHeight = atlas->ascent - atlas->descent + atlas->lineGap;
    atlas->firstCodepoint = firstChar;
    atlas->generation = g_fontGenCounter.fetch_add(1u, std::memory_order_relaxed);

    const float invW = 1.0f / static_cast<float>(atlasW);
    const float invH = 1.0f / static_cast<float>(atlasH);

    atlas->glyphs.resize(static_cast<std::size_t>(numChars));
    for (int i = 0; i < numChars; ++i) {
        const stbtt_bakedchar& bc = baked[static_cast<std::size_t>(i)];
        GlyphMetrics& gm = atlas->glyphs[static_cast<std::size_t>(i)];
        gm.codepoint = static_cast<std::uint32_t>(firstChar + i);
        gm.u0 = static_cast<float>(bc.x0) * invW;
        gm.v0 = static_cast<float>(bc.y0) * invH;
        gm.u1 = static_cast<float>(bc.x1) * invW;
        gm.v1 = static_cast<float>(bc.y1) * invH;
        gm.xOff = bc.xoff;
        gm.yOff = bc.yoff;
        gm.width = static_cast<float>(bc.x1 - bc.x0);
        gm.height = static_cast<float>(bc.y1 - bc.y0);
        gm.xAdvance = bc.xadvance;
    }

    atlas->alphaPixels = std::move(alphaBmp);
    atlas->rgbaPixels.resize(atlas->alphaPixels.size() * 4u);
    for (std::size_t px = 0u; px < atlas->alphaPixels.size(); ++px) {
        const std::uint8_t a = atlas->alphaPixels[px];
        atlas->rgbaPixels[px * 4u + 0u] = 255u;
        atlas->rgbaPixels[px * 4u + 1u] = 255u;
        atlas->rgbaPixels[px * 4u + 2u] = 255u;
        atlas->rgbaPixels[px * 4u + 3u] = a;
    }

    std::unique_lock<std::shared_mutex> lock(g_fontMutex);
    auto it = g_fonts.find(normId);
    if (it == g_fonts.end()) {
        if (g_fonts.size() >= kMaxFonts) {
            if (outError) *outError = "font atlas capacity reached";
            return false;
        }
        g_fonts.emplace(normId, std::move(atlas));
    } else {
        g_retiredFonts.push_back(std::move(it->second));
        it->second = std::move(atlas);
    }
    detail::g_font_count.store(static_cast<std::uint32_t>(g_fonts.size()), std::memory_order_release);
    return true;
}

bool LoadFontFromFile(const std::filesystem::path& modRoot,
                      std::string_view fontId,
                      std::string_view relTtfPath,
                      float pixelSize,
                      FontGlyphPreset preset,
                      std::string* outError) {
    std::vector<std::uint8_t> bytes;
    if (!ReadSandboxedFileBytes(modRoot, relTtfPath, {".ttf", ".otf"}, bytes, outError)) {
        return false;
    }
    return LoadFontFromMemory(fontId, bytes.data(), bytes.size(), pixelSize, preset, outError);
}

bool UnloadFont(std::string_view fontId) {
    if (detail::g_font_count.load(std::memory_order_acquire) == 0u) return false;
    const std::string normId = NormalizeKey(fontId, 128u);
    if (normId.empty()) return false;

    std::unique_lock<std::shared_mutex> lock(g_fontMutex);
    auto it = g_fonts.find(normId);
    if (it == g_fonts.end()) return false;
    g_retiredFonts.push_back(std::move(it->second));
    g_fonts.erase(it);
    detail::g_font_count.store(static_cast<std::uint32_t>(g_fonts.size()), std::memory_order_release);
    return true;
}

bool HasFont(std::string_view fontId) noexcept {
    if (detail::g_font_count.load(std::memory_order_acquire) == 0u) return false;
    const std::string normId = NormalizeKey(fontId, 128u);
    if (normId.empty()) return false;
    std::shared_lock<std::shared_mutex> lock(g_fontMutex);
    return g_fonts.find(normId) != g_fonts.end();
}

const LoadedFontAtlas* GetFontAtlas(std::string_view fontId) noexcept {
    if (detail::g_font_count.load(std::memory_order_acquire) == 0u) return nullptr;
    const std::string normId = NormalizeKey(fontId, 128u);
    if (normId.empty()) return nullptr;
    std::shared_lock<std::shared_mutex> lock(g_fontMutex);
    const auto it = g_fonts.find(normId);
    return (it != g_fonts.end()) ? it->second.get() : nullptr;
}

std::shared_ptr<const LoadedFontAtlas> GetFontAtlasShared(std::string_view fontId) {
    if (detail::g_font_count.load(std::memory_order_acquire) == 0u) return {};
    const std::string normId = NormalizeKey(fontId, 128u);
    if (normId.empty()) return {};
    std::shared_lock<std::shared_mutex> lock(g_fontMutex);
    const auto it = g_fonts.find(normId);
    return (it != g_fonts.end()) ? it->second : std::shared_ptr<const LoadedFontAtlas>{};
}

std::size_t ActiveFontCount() noexcept {
    return static_cast<std::size_t>(detail::g_font_count.load(std::memory_order_acquire));
}

// =========================================================================
// 5. Complete Automatic Reset
// =========================================================================

void ResetAll() {
    {
        std::unique_lock<std::shared_mutex> lock(g_locMutex);
        g_locMap.clear();
        g_locPool.clear();
        detail::g_loc_count.store(0u, std::memory_order_release);
    }
    {
        std::unique_lock<std::shared_mutex> lock(g_tableMutex);
        g_tables.clear();
        g_retiredTables.clear();
        detail::g_table_count.store(0u, std::memory_order_release);
    }
    {
        std::unique_lock<std::shared_mutex> lock(g_fxMutex);
        g_fxOverrides.clear();
        detail::g_fx_count.store(0u, std::memory_order_release);
    }
    {
        std::unique_lock<std::shared_mutex> lock(g_fontMutex);
        g_fonts.clear();
        g_retiredFonts.clear();
        detail::g_font_count.store(0u, std::memory_order_release);
    }
}

} // namespace se::runtime_assets
