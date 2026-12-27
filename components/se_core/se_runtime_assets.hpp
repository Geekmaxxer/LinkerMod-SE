#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace se::runtime_assets {

inline constexpr std::size_t kMaxLocalizedStrings = 8192u;
inline constexpr std::size_t kMaxStringTables = 64u;
inline constexpr std::size_t kMaxStringTableCells = 32767u;
inline constexpr std::size_t kMaxFxOverrides = 512u;
inline constexpr std::size_t kMaxFonts = 32u;

namespace detail {
extern std::atomic<std::uint32_t> g_loc_count;
extern std::atomic<std::uint32_t> g_table_count;
extern std::atomic<std::uint32_t> g_fx_count;
extern std::atomic<std::uint32_t> g_font_count;
} // namespace detail

// =========================================================================
// 1. LocalizedStrings (Lock-free fast-path + stable frame-safe const char*)
// =========================================================================

inline bool HasLocalizedOverrides() noexcept {
    return detail::g_loc_count.load(std::memory_order_acquire) != 0u;
}

bool SetLocalizedString(std::string_view key, std::string_view utf8Text);
bool ClearLocalizedString(std::string_view key);
void ClearAllLocalizedStrings();

// Parses standard CoD .str (REFERENCE / LANG_ENGLISH pairs) or KEY=VALUE lines.
bool LoadLocalizedText(std::string_view text, std::size_t* outLoadedCount = nullptr);

// Strictly sandboxed file loader under modRoot (.str, .txt, .loc).
bool LoadLocalizedFile(const std::filesystem::path& modRoot,
                       std::string_view relStrPath,
                       std::string* outError = nullptr,
                       std::size_t* outLoadedCount = nullptr);

// Returns stable const char* backed by append-only storage until ResetAll(), or nullptr.
const char* LookupLocalizedString(std::string_view key) noexcept;
std::size_t LocalizedStringCount() noexcept;

// =========================================================================
// 2. Retail-Compatible Runtime StringTables
// =========================================================================

// Matches retail BlackOps.exe StringTableCell (sizeof=0x08 on x86)
struct RuntimeStringTableCell {
    const char* string = nullptr;
    std::int32_t hash = 0; // djb2 lowercase: h = 5381; h = 33 * h + tolower(c)
};

// Matches retail BlackOps.exe StringTable (sizeof=0x14 on x86)
struct RuntimeStringTable {
    const char* name = nullptr;
    std::int32_t columnCount = 0;
    std::int32_t rowCount = 0;
    RuntimeStringTableCell* values = nullptr;
    std::int16_t* cellIndex = nullptr;
};

#if defined(_M_IX86) || defined(__i386__)
static_assert(sizeof(RuntimeStringTableCell) == 0x08u, "RuntimeStringTableCell must match retail 0x08 layout");
static_assert(sizeof(RuntimeStringTable) == 0x14u, "RuntimeStringTable must match retail 0x14 layout");
#endif

// Retail StringTable_HashString (0x005F4650): djb2 lowercase hash.
std::int32_t HashStringTableCell(std::string_view value) noexcept;

inline bool HasStringTableOverrides() noexcept {
    return detail::g_table_count.load(std::memory_order_acquire) != 0u;
}

bool LoadStringTableCsv(std::string_view virtualName,
                        std::string_view csvText,
                        std::string* outError = nullptr);

// Strictly sandboxed CSV file loader under modRoot (.csv, .txt).
bool LoadStringTableFile(const std::filesystem::path& modRoot,
                         std::string_view virtualName,
                         std::string_view relCsvPath,
                         std::string* outError = nullptr);

bool UnloadStringTable(std::string_view virtualName);

// Returns retail StringTable* compatible pointer, or nullptr if not overridden.
const void* LookupStringTablePtr(std::string_view virtualName) noexcept;
const RuntimeStringTable* LookupStringTable(std::string_view virtualName) noexcept;

// Portable lookup helper matching retail StringTable_Lookup / GetColumnValueForRow.
std::string TableLookup(std::string_view virtualName,
                        int comparisonColumn,
                        std::string_view searchValue,
                        int returnColumn);
std::string TableLookupRow(std::string_view virtualName, int row, int column);
std::size_t StringTableCount() noexcept;

// =========================================================================
// 3. FX Modulation (Tint, Alpha, Size Scale, Speed Scale)
// =========================================================================

struct FxModulation {
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float alpha = 1.0f;
    float sizeScale = 1.0f;
    float speedScale = 1.0f;
};

inline bool HasFxOverrides() noexcept {
    return detail::g_fx_count.load(std::memory_order_acquire) != 0u;
}

bool SetFxTint(std::string_view fxNameOrId,
               const float rgb[3],
               float alpha = 1.0f,
               float sizeScale = 1.0f,
               float speedScale = 1.0f);
bool ClearFxTint(std::string_view fxNameOrId);
void ClearAllFxTints();
bool GetFxTint(std::string_view fxNameOrId, FxModulation& out);
std::size_t FxOverrideCount() noexcept;

// =========================================================================
// 4. TrueType / OpenType Font Rasterizer (stb_truetype.h)
// =========================================================================

enum class FontGlyphPreset : std::uint8_t {
    Ascii = 0,         // Codepoints 32..126 (95 glyphs)
    ExtendedLatin = 1  // Codepoints 32..255 (224 glyphs)
};

struct GlyphMetrics {
    std::uint32_t codepoint = 0u;
    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 0.0f;
    float v1 = 0.0f;
    float xOff = 0.0f;
    float yOff = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float xAdvance = 0.0f;
};

struct LoadedFontAtlas {
    std::string fontId;
    float pixelSize = 16.0f;
    FontGlyphPreset preset = FontGlyphPreset::Ascii;
    int atlasWidth = 0;
    int atlasHeight = 0;
    float ascent = 0.0f;
    float descent = 0.0f;
    float lineGap = 0.0f;
    float lineHeight = 0.0f;
    int firstCodepoint = 32;
    std::vector<GlyphMetrics> glyphs;
    std::vector<std::uint8_t> alphaPixels; // atlasWidth * atlasHeight (A8)
    std::vector<std::uint8_t> rgbaPixels;  // atlasWidth * atlasHeight * 4 (RGBA8 / A8R8G8B8 white+alpha)
    std::uint64_t generation = 0u;

    const GlyphMetrics* FindGlyph(std::uint32_t codepoint) const noexcept;
};

bool LoadFontFromMemory(std::string_view fontId,
                        const std::uint8_t* ttfBytes,
                        std::size_t sizeBytes,
                        float pixelSize,
                        FontGlyphPreset preset = FontGlyphPreset::Ascii,
                        std::string* outError = nullptr);

// Strictly sandboxed .ttf / .otf loader under modRoot.
bool LoadFontFromFile(const std::filesystem::path& modRoot,
                      std::string_view fontId,
                      std::string_view relTtfPath,
                      float pixelSize,
                      FontGlyphPreset preset = FontGlyphPreset::Ascii,
                      std::string* outError = nullptr);

bool UnloadFont(std::string_view fontId);
bool HasFont(std::string_view fontId) noexcept;
const LoadedFontAtlas* GetFontAtlas(std::string_view fontId) noexcept;
std::shared_ptr<const LoadedFontAtlas> GetFontAtlasShared(std::string_view fontId);
std::size_t ActiveFontCount() noexcept;

// =========================================================================
// 5. Complete Automatic Reset (Map Shutdown / map_restart / Disconnect)
// =========================================================================

void ResetAll();

} // namespace se::runtime_assets
