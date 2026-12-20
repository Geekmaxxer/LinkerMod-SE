#include "se_manifest.hpp"
#include "se_version.hpp"
#include "se_zone_routing.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <sstream>

namespace se::manifest {
namespace {

ModManifest g_active_manifest{};

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string ToLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool IsTokenBoundary(char c) {
    return std::isspace(static_cast<unsigned char>(c)) || c == '+' || c == '-' || c == '"' || c == '\'';
}

bool ExtractCommandLineValue(std::string_view cmdline, std::string_view key, std::string& out) {
    out.clear();
    if (cmdline.empty() || key.empty()) return false;
    for (std::size_t i = 0; i + key.size() <= cmdline.size(); ++i) {
        if (i > 0 && !IsTokenBoundary(cmdline[i - 1])) continue;
        if (!EqualsIgnoreCaseAscii(cmdline.substr(i, key.size()), key)) continue;
        std::size_t pos = i + key.size();
        if (pos < cmdline.size() &&
            !std::isspace(static_cast<unsigned char>(cmdline[pos])) &&
            cmdline[pos] != '=') {
            continue;
        }
        while (pos < cmdline.size() &&
               (std::isspace(static_cast<unsigned char>(cmdline[pos])) || cmdline[pos] == '=')) {
            ++pos;
        }
        if (pos >= cmdline.size()) return false;
        if (cmdline[pos] == '"' || cmdline[pos] == '\'') {
            const char quote = cmdline[pos++];
            const std::size_t end = cmdline.find(quote, pos);
            if (end == std::string_view::npos) {
                out = std::string(cmdline.substr(pos));
            } else {
                out = std::string(cmdline.substr(pos, end - pos));
            }
            return !out.empty();
        }
        std::size_t end = pos;
        while (end < cmdline.size() && !std::isspace(static_cast<unsigned char>(cmdline[end]))) {
            ++end;
        }
        out = std::string(cmdline.substr(pos, end - pos));
        return !out.empty();
    }
    return false;
}

bool IsSafeRelativePath(std::string_view rel) {
    if (rel.empty()) return false;
    if (rel.find("..") != std::string_view::npos) return false;
    if (rel.find(':') != std::string_view::npos) return false;
    if (rel.front() == '/' || rel.front() == '\\') return false;
    return true;
}

// Strict, zero-dependency recursive-descent JSON reader for lmse.json manifests.
class JsonCursor {
public:
    explicit JsonCursor(std::string_view src) : src_(src) {
        if (src_.size() >= 3 &&
            static_cast<unsigned char>(src_[0]) == 0xEF &&
            static_cast<unsigned char>(src_[1]) == 0xBB &&
            static_cast<unsigned char>(src_[2]) == 0xBF) {
            pos_ = 3;
        }
    }

    void SkipWs() {
        while (pos_ < src_.size() && std::isspace(static_cast<unsigned char>(src_[pos_]))) {
            ++pos_;
        }
    }

    bool Eof() {
        SkipWs();
        return pos_ >= src_.size();
    }

    bool Consume(char expected) {
        SkipWs();
        if (pos_ >= src_.size() || src_[pos_] != expected) return false;
        ++pos_;
        return true;
    }

    char Peek() {
        SkipWs();
        return (pos_ < src_.size()) ? src_[pos_] : '\0';
    }

    bool ParseString(std::string& out, std::string& err) {
        out.clear();
        if (!Consume('"')) {
            err = "expected '\"' for JSON string";
            return false;
        }
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= src_.size()) {
                    err = "unterminated escape in JSON string";
                    return false;
                }
                const char esc = src_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default:
                        err = "unsupported escape sequence in JSON string";
                        return false;
                }
            } else if (static_cast<unsigned char>(c) < 0x20u) {
                err = "unescaped control character in JSON string";
                return false;
            } else {
                out.push_back(c);
            }
        }
        err = "unterminated JSON string";
        return false;
    }

    bool ParseUint32(std::uint32_t& out, std::string& err) {
        SkipWs();
        const std::size_t start = pos_;
        if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
            err = "expected unsigned integer";
            return false;
        }
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
            ++pos_;
        }
        std::uint32_t val = 0;
        const auto res = std::from_chars(src_.data() + start, src_.data() + pos_, val, 10);
        if (res.ec != std::errc{} || res.ptr != src_.data() + pos_) {
            err = "unsigned integer out of range";
            return false;
        }
        out = val;
        return true;
    }

    bool SkipValue(std::string& err, int depth = 0) {
        if (depth > 32) {
            err = "JSON nesting depth exceeded";
            return false;
        }
        SkipWs();
        if (pos_ >= src_.size()) {
            err = "unexpected end of JSON";
            return false;
        }
        const char c = src_[pos_];
        if (c == '"') {
            std::string dummy;
            return ParseString(dummy, err);
        }
        if (c == '{') {
            ++pos_;
            if (Consume('}')) return true;
            while (true) {
                std::string k;
                if (!ParseString(k, err)) return false;
                if (!Consume(':')) { err = "expected ':' in JSON object"; return false; }
                if (!SkipValue(err, depth + 1)) return false;
                if (Consume('}')) return true;
                if (!Consume(',')) { err = "expected ',' or '}' in JSON object"; return false; }
            }
        }
        if (c == '[') {
            ++pos_;
            if (Consume(']')) return true;
            while (true) {
                if (!SkipValue(err, depth + 1)) return false;
                if (Consume(']')) return true;
                if (!Consume(',')) { err = "expected ',' or ']' in JSON array"; return false; }
            }
        }
        if (c == 't' && src_.substr(pos_, 4) == "true") { pos_ += 4; return true; }
        if (c == 'f' && src_.substr(pos_, 5) == "false") { pos_ += 5; return true; }
        if (c == 'n' && src_.substr(pos_, 4) == "null") { pos_ += 4; return true; }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            if (src_[pos_] == '-') ++pos_;
            if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                err = "malformed JSON number";
                return false;
            }
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
            if (pos_ < src_.size() && src_[pos_] == '.') {
                ++pos_;
                if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                    err = "malformed JSON fraction";
                    return false;
                }
                while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
            }
            if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
                ++pos_;
                if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
                if (pos_ >= src_.size() || !std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
                    err = "malformed JSON exponent";
                    return false;
                }
                while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
            }
            return true;
        }
        err = "unexpected token in JSON value";
        return false;
    }

private:
    std::string_view src_;
    std::size_t pos_ = 0;
};

} // namespace

std::string ExtractFsGameFromCommandLine(std::string_view cmdline) {
    std::string raw;
    if (!ExtractCommandLineValue(cmdline, "fs_game", raw)) {
        return {};
    }
    while (!raw.empty() && (raw.front() == '/' || raw.front() == '\\')) raw.erase(raw.begin());
    while (!raw.empty() && (raw.back() == '/' || raw.back() == '\\')) raw.pop_back();
    if (!IsSafeRelativePath(raw)) return {};
    if (!zone_routing::IsActiveModDirectory(raw)) return {};
    for (char& c : raw) {
        if (c == '\\') c = '/';
    }
    return raw;
}

std::string ExtractFsHomepathFromCommandLine(std::string_view cmdline) {
    std::string raw;
    if (!ExtractCommandLineValue(cmdline, "fs_homepath", raw)) {
        return {};
    }
    return raw;
}

bool ParseSemverTriplet(std::string_view text, int& major, int& minor, int& patch) {
    major = 0;
    minor = 0;
    patch = 0;
    if (!text.empty() && (text.front() == 'v' || text.front() == 'V')) {
        text.remove_prefix(1);
    }
    if (text.empty()) return false;

    int parts[3] = {0, 0, 0};
    int count = 0;
    std::size_t pos = 0;
    while (pos < text.size() && count < 3) {
        std::size_t end = pos;
        while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end]))) {
            ++end;
        }
        if (end == pos) return false;
        int val = 0;
        const auto res = std::from_chars(text.data() + pos, text.data() + end, val, 10);
        if (res.ec != std::errc{} || res.ptr != text.data() + end || val < 0) return false;
        parts[count++] = val;
        pos = end;
        if (pos < text.size()) {
            if (text[pos] == '.') {
                ++pos;
                if (pos == text.size()) return false;
            } else if (text[pos] == '-' || text[pos] == '+') {
                break; // Ignore prerelease/build metadata suffix
            } else {
                return false;
            }
        }
    }
    if (count == 0) return false;
    major = parts[0];
    minor = parts[1];
    patch = parts[2];
    return true;
}

bool IsVersionAtLeast(int cur_major, int cur_minor, int cur_patch, std::string_view min_required) {
    int req_maj = 0, req_min = 0, req_pat = 0;
    if (!ParseSemverTriplet(min_required, req_maj, req_min, req_pat)) {
        return false;
    }
    if (cur_major != req_maj) return cur_major > req_maj;
    if (cur_minor != req_min) return cur_minor > req_min;
    return cur_patch >= req_pat;
}

ModManifest ParseManifestJson(std::string_view json_text, std::string_view fs_game) {
    ModManifest m{};
    m.present = true;
    m.valid = false;
    m.fs_game = std::string(fs_game);

    JsonCursor cur(json_text);
    if (!cur.Consume('{')) {
        m.parse_error = "root of lmse.json must be a JSON object";
        return m;
    }

    if (!cur.Consume('}')) {
        while (true) {
            std::string key;
            if (!cur.ParseString(key, m.parse_error)) return m;
            if (!cur.Consume(':')) {
                m.parse_error = "expected ':' after key '" + key + "'";
                return m;
            }

            const std::string lower_key = ToLowerAscii(key);
            if (lower_key == "name") {
                if (!cur.ParseString(m.name, m.parse_error)) return m;
            } else if (lower_key == "version") {
                if (!cur.ParseString(m.version, m.parse_error)) return m;
            } else if (lower_key == "min_lmse_version") {
                if (!cur.ParseString(m.min_lmse_version, m.parse_error)) return m;
            } else if (lower_key == "pool_requests") {
                if (!cur.Consume('{')) {
                    m.parse_error = "'pool_requests' must be a JSON object";
                    return m;
                }
                if (!cur.Consume('}')) {
                    while (true) {
                        std::string pool_name;
                        if (!cur.ParseString(pool_name, m.parse_error)) return m;
                        if (!cur.Consume(':')) {
                            m.parse_error = "expected ':' in pool_requests";
                            return m;
                        }
                        std::uint32_t req_val = 0;
                        if (!cur.ParseUint32(req_val, m.parse_error)) return m;
                        if (req_val > 0) {
                            m.pool_requests[ToLowerAscii(pool_name)] = req_val;
                        }
                        if (cur.Consume('}')) break;
                        if (!cur.Consume(',')) {
                            m.parse_error = "expected ',' or '}' in pool_requests";
                            return m;
                        }
                    }
                }
            } else if (lower_key == "autoload_scripts" || lower_key == "plugins") {
                auto& dst = (lower_key == "autoload_scripts") ? m.autoload_scripts : m.plugins;
                if (!cur.Consume('[')) {
                    m.parse_error = "'" + key + "' must be a JSON array";
                    return m;
                }
                if (!cur.Consume(']')) {
                    while (true) {
                        std::string entry;
                        if (!cur.ParseString(entry, m.parse_error)) return m;
                        if (IsSafeRelativePath(entry)) {
                            dst.push_back(std::move(entry));
                        }
                        if (cur.Consume(']')) break;
                        if (!cur.Consume(',')) {
                            m.parse_error = "expected ',' or ']' in '" + key + "'";
                            return m;
                        }
                    }
                }
            } else {
                if (!cur.SkipValue(m.parse_error)) return m;
            }

            if (cur.Consume('}')) break;
            if (!cur.Consume(',')) {
                m.parse_error = "expected ',' or '}' at root of lmse.json";
                return m;
            }
        }
    }

    if (!cur.Eof()) {
        m.parse_error = "trailing characters after root JSON object";
        return m;
    }

    if (!m.min_lmse_version.empty()) {
        int maj = 0, min = 0, pat = 0;
        if (!ParseSemverTriplet(m.min_lmse_version, maj, min, pat)) {
            m.parse_error = "invalid min_lmse_version format: '" + m.min_lmse_version + "'";
            return m;
        }
        if (!IsVersionAtLeast(LMSE_VERSION_MAJOR, LMSE_VERSION_MINOR, LMSE_VERSION_PATCH, m.min_lmse_version)) {
            m.version_compatible = false;
            m.version_warning = "Mod '" + (m.name.empty() ? m.fs_game : m.name) +
                                "' requires LinkerMod-SE >= " + m.min_lmse_version +
                                " (running " + LMSE_VERSION_STRING + ")";
        }
    }

    m.valid = true;
    return m;
}

ModManifest LoadManifestFromDisk(const std::filesystem::path& game_root, std::string_view fs_game) {
    ModManifest empty{};
    empty.present = false;
    empty.valid = true;
    if (fs_game.empty() || !IsSafeRelativePath(fs_game)) {
        return empty;
    }
    const std::filesystem::path path = game_root / std::filesystem::path(fs_game) / "lmse.json";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return empty;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        empty.present = true;
        empty.valid = false;
        empty.fs_game = std::string(fs_game);
        empty.manifest_path = path.string();
        empty.parse_error = "failed to open lmse.json for reading";
        return empty;
    }
    std::ostringstream ss;
    ss << file.rdbuf();
    ModManifest parsed = ParseManifestJson(ss.str(), fs_game);
    parsed.manifest_path = path.string();
    return parsed;
}

void SetActiveManifest(ModManifest manifest) {
    g_active_manifest = std::move(manifest);
}

const ModManifest& GetActiveManifest() {
    return g_active_manifest;
}

} // namespace se::manifest
