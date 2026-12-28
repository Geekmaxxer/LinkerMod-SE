#include "se_json.hpp"
#include "se_sandbox_fs.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace se::json {

JsonValue::~JsonValue() {
    if (arrayVal.empty() && objectVal.empty()) {
        return;
    }
    std::vector<JsonValue> stack;
    auto drain = [&](JsonValue& node) {
        for (auto& elem : node.arrayVal) {
            if (!elem.arrayVal.empty() || !elem.objectVal.empty()) {
                stack.push_back(std::move(elem));
            }
        }
        node.arrayVal.clear();
        for (auto& kv : node.objectVal) {
            if (!kv.second.arrayVal.empty() || !kv.second.objectVal.empty()) {
                stack.push_back(std::move(kv.second));
            }
        }
        node.objectVal.clear();
    };
    drain(*this);
    while (!stack.empty()) {
        JsonValue cur = std::move(stack.back());
        stack.pop_back();
        drain(cur);
    }
}

const JsonValue* JsonValue::FindKey(std::string_view key) const {
    if (type != Type::Object) return nullptr;
    for (const auto& kv : objectVal) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

JsonValue* JsonValue::FindKey(std::string_view key) {
    if (type != Type::Object) return nullptr;
    for (auto& kv : objectVal) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

void JsonValue::SetKey(std::string key, JsonValue val) {
    if (type != Type::Object) {
        type = Type::Object;
        objectVal.clear();
    }
    for (auto& kv : objectVal) {
        if (kv.first == key) {
            kv.second = std::move(val);
            return;
        }
    }
    objectVal.emplace_back(std::move(key), std::move(val));
}

bool JsonValue::EraseKey(std::string_view key) {
    if (type != Type::Object) return false;
    for (auto it = objectVal.begin(); it != objectVal.end(); ++it) {
        if (it->first == key) {
            objectVal.erase(it);
            return true;
        }
    }
    return false;
}

namespace {

constexpr int kHardMaxDepth = 128;

class Parser {
public:
    Parser(std::string_view text, int maxDepth) : text_(text), maxDepth_(maxDepth) {}

    bool ParseRoot(JsonValue& out, std::string* err) {
        SkipWs();
        if (!ParseValue(out, 0)) {
            if (err) *err = err_;
            return false;
        }
        SkipWs();
        if (pos_ != text_.size()) {
            err_ = "trailing characters after JSON root";
            if (err) *err = err_;
            return false;
        }
        return true;
    }

private:
    void SkipWs() {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool ParseValue(JsonValue& out, int depth) {
        if (depth > maxDepth_) {
            err_ = "maximum JSON nesting depth exceeded";
            return false;
        }
        SkipWs();
        if (pos_ >= text_.size()) {
            err_ = "unexpected end of JSON input";
            return false;
        }
        const char c = text_[pos_];
        if (c == '{') return ParseObject(out, depth + 1);
        if (c == '[') return ParseArray(out, depth + 1);
        if (c == '"') {
            std::string s;
            if (!ParseString(s)) return false;
            out = JsonValue::MakeString(std::move(s));
            return true;
        }
        if (c == 't') return ParseLiteral("true", JsonValue::MakeBool(true), out);
        if (c == 'f') return ParseLiteral("false", JsonValue::MakeBool(false), out);
        if (c == 'n') return ParseLiteral("null", JsonValue::MakeNull(), out);
        if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber(out);

        err_ = "unexpected character in JSON value";
        return false;
    }

    bool ParseLiteral(std::string_view lit, JsonValue val, JsonValue& out) {
        if (text_.substr(pos_, lit.size()) != lit) {
            err_ = "invalid JSON literal";
            return false;
        }
        pos_ += lit.size();
        out = std::move(val);
        return true;
    }

    static void AppendUtf8(std::string& out, std::uint32_t cp) {
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | ((cp >> 6) & 0x1Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | ((cp >> 12) & 0x0Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0x10FFFFu) {
            out.push_back(static_cast<char>(0xF0u | ((cp >> 18) & 0x07u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    bool ParseHex4(std::uint32_t& outHex) {
        if (pos_ + 4u > text_.size()) {
            err_ = "truncated unicode escape";
            return false;
        }
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint32_t>(c - 'A' + 10);
            else {
                err_ = "invalid hex digit in unicode escape";
                return false;
            }
        }
        outHex = v;
        return true;
    }

    bool ParseString(std::string& out) {
        out.clear();
        if (pos_ >= text_.size() || text_[pos_] != '"') {
            err_ = "expected '\"'";
            return false;
        }
        ++pos_;
        while (pos_ < text_.size()) {
            const unsigned char ch = static_cast<unsigned char>(text_[pos_++]);
            if (ch == '"') {
                return true;
            }
            if (ch < 0x20u) {
                err_ = "unescaped control character in JSON string";
                return false;
            }
            if (ch == '\\') {
                if (pos_ >= text_.size()) {
                    err_ = "unterminated escape sequence";
                    return false;
                }
                const char esc = text_[pos_++];
                switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!ParseHex4(cp)) return false;
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 2u > text_.size() || text_[pos_] != '\\' || text_[pos_ + 1u] != 'u') {
                            err_ = "unpaired UTF-16 high surrogate";
                            return false;
                        }
                        pos_ += 2u;
                        std::uint32_t low = 0;
                        if (!ParseHex4(low)) return false;
                        if (low < 0xDC00u || low > 0xDFFFu) {
                            err_ = "invalid UTF-16 low surrogate";
                            return false;
                        }
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        err_ = "unexpected UTF-16 low surrogate";
                        return false;
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default:
                    err_ = "invalid escape character in JSON string";
                    return false;
                }
            } else {
                out.push_back(static_cast<char>(ch));
            }
        }
        err_ = "unterminated JSON string";
        return false;
    }

    bool ParseNumber(JsonValue& out) {
        const std::size_t start = pos_;
        if (pos_ < text_.size() && text_[pos_] == '-') ++pos_;
        if (pos_ >= text_.size()) {
            err_ = "invalid JSON number";
            return false;
        }
        if (text_[pos_] == '0') {
            ++pos_;
            if (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                err_ = "leading zeros not allowed in JSON number";
                return false;
            }
        } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
        } else {
            err_ = "invalid JSON number";
            return false;
        }

        bool isFloat = false;
        if (pos_ < text_.size() && text_[pos_] == '.') {
            isFloat = true;
            ++pos_;
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
                err_ = "expected digit after decimal point";
                return false;
            }
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            isFloat = true;
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) ++pos_;
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
                err_ = "expected digit in exponent";
                return false;
            }
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
        }

        const std::string numStr(text_.substr(start, pos_ - start));
        if (!isFloat) {
            char* endPtr = nullptr;
            errno = 0;
            const long long iv = std::strtoll(numStr.c_str(), &endPtr, 10);
            if (errno == 0 && endPtr == numStr.c_str() + numStr.size()) {
                out = JsonValue::MakeInt(static_cast<std::int64_t>(iv));
                return true;
            }
        }

        char* endPtr = nullptr;
        errno = 0;
        const double dv = std::strtod(numStr.c_str(), &endPtr);
        if (endPtr != numStr.c_str() + numStr.size() || !std::isfinite(dv)) {
            err_ = "numeric overflow or invalid float";
            return false;
        }
        out = JsonValue::MakeDouble(dv);
        return true;
    }

    bool ParseArray(JsonValue& out, int depth) {
        ++pos_; // skip '['
        out = JsonValue::MakeArray();
        SkipWs();
        if (pos_ < text_.size() && text_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            JsonValue elem;
            if (!ParseValue(elem, depth)) return false;
            out.arrayVal.push_back(std::move(elem));
            SkipWs();
            if (pos_ >= text_.size()) {
                err_ = "unterminated JSON array";
                return false;
            }
            if (text_[pos_] == ']') {
                ++pos_;
                return true;
            }
            if (text_[pos_] != ',') {
                err_ = "expected ',' or ']' in JSON array";
                return false;
            }
            ++pos_;
        }
    }

    bool ParseObject(JsonValue& out, int depth) {
        ++pos_; // skip '{'
        out = JsonValue::MakeObject();
        SkipWs();
        if (pos_ < text_.size() && text_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            SkipWs();
            std::string key;
            if (!ParseString(key)) return false;
            SkipWs();
            if (pos_ >= text_.size() || text_[pos_] != ':') {
                err_ = "expected ':' after object key";
                return false;
            }
            ++pos_;
            JsonValue val;
            if (!ParseValue(val, depth)) return false;
            out.SetKey(std::move(key), std::move(val));
            SkipWs();
            if (pos_ >= text_.size()) {
                err_ = "unterminated JSON object";
                return false;
            }
            if (text_[pos_] == '}') {
                ++pos_;
                return true;
            }
            if (text_[pos_] != ',') {
                err_ = "expected ',' or '}' in JSON object";
                return false;
            }
            ++pos_;
        }
    }

    std::string_view text_;
    std::size_t pos_ = 0;
    int maxDepth_ = 64;
    std::string err_;
};

void AppendEscapedString(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
        case '"': out.append("\\\""); break;
        case '\\': out.append("\\\\"); break;
        case '\b': out.append("\\b"); break;
        case '\f': out.append("\\f"); break;
        case '\n': out.append("\\n"); break;
        case '\r': out.append("\\r"); break;
        case '\t': out.append("\\t"); break;
        default:
            if (c < 0x20u) {
                char buf[8]{};
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                out.append(buf);
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

bool StringifyImpl(const JsonValue& v, std::string& out, bool pretty, int indentSpaces, int depth) {
    if (depth > kHardMaxDepth) {
        return false;
    }
    auto addIndent = [&](int d) {
        out.append(static_cast<std::size_t>(d * indentSpaces), ' ');
    };
    switch (v.type) {
    case Type::Null:
        out.append("null");
        break;
    case Type::Bool:
        out.append(v.boolVal ? "true" : "false");
        break;
    case Type::Int:
        out.append(std::to_string(v.intVal));
        break;
    case Type::Double:
        if (!std::isfinite(v.doubleVal)) {
            out.append("null");
        } else {
            char buf[64]{};
            std::snprintf(buf, sizeof(buf), "%.15g", v.doubleVal);
            out.append(buf);
        }
        break;
    case Type::String:
        AppendEscapedString(out, v.strVal);
        break;
    case Type::Array:
        if (v.arrayVal.empty()) {
            out.append("[]");
            break;
        }
        out.push_back('[');
        if (pretty) out.push_back('\n');
        for (std::size_t i = 0; i < v.arrayVal.size(); ++i) {
            if (pretty) addIndent(depth + 1);
            if (!StringifyImpl(v.arrayVal[i], out, pretty, indentSpaces, depth + 1)) {
                return false;
            }
            if (i + 1u < v.arrayVal.size()) out.push_back(',');
            if (pretty) out.push_back('\n');
        }
        if (pretty) addIndent(depth);
        out.push_back(']');
        break;
    case Type::Object:
        if (v.objectVal.empty()) {
            out.append("{}");
            break;
        }
        out.push_back('{');
        if (pretty) out.push_back('\n');
        for (std::size_t i = 0; i < v.objectVal.size(); ++i) {
            if (pretty) addIndent(depth + 1);
            AppendEscapedString(out, v.objectVal[i].first);
            out.append(pretty ? ": " : ":");
            if (!StringifyImpl(v.objectVal[i].second, out, pretty, indentSpaces, depth + 1)) {
                return false;
            }
            if (i + 1u < v.objectVal.size()) out.push_back(',');
            if (pretty) out.push_back('\n');
        }
        if (pretty) addIndent(depth);
        out.push_back('}');
        break;
    }
    return true;
}

} // namespace

bool Parse(std::string_view text, JsonValue& out, std::string* err, int maxDepth) {
    if (maxDepth <= 0 || maxDepth > kHardMaxDepth) {
        maxDepth = kHardMaxDepth;
    }
    Parser p(text, maxDepth);
    return p.ParseRoot(out, err);
}

std::string Stringify(const JsonValue& v, bool pretty, int indentSpaces) {
    if (indentSpaces < 0) {
        indentSpaces = 0;
    } else if (indentSpaces > 16) {
        indentSpaces = 16;
    }
    std::string out;
    out.reserve(128u);
    if (!StringifyImpl(v, out, pretty, indentSpaces, 0)) {
        return {};
    }
    return out;
}

} // namespace se::json

namespace se::doc {
namespace {

std::vector<std::string_view> SplitPath(std::string_view path) {
    std::vector<std::string_view> segs;
    if (path.empty()) return segs;
    std::size_t start = 0;
    while (start <= path.size()) {
        std::size_t dot = path.find('.', start);
        if (dot == std::string_view::npos) dot = path.size();
        const std::string_view s = path.substr(start, dot - start);
        if (!s.empty()) segs.push_back(s);
        if (dot == path.size()) break;
        start = dot + 1u;
    }
    return segs;
}

bool TryParseIndex(std::string_view seg, std::size_t& outIdx) {
    if (seg.empty()) return false;
    std::size_t v = 0;
    for (char c : seg) {
        if (c < '0' || c > '9') return false;
        v = v * 10u + static_cast<std::size_t>(c - '0');
        if (v > 100000u) return false;
    }
    outIdx = v;
    return true;
}

const se::json::JsonValue* ResolveConst(const se::json::JsonValue& root, std::string_view path) {
    if (path.empty()) return &root;
    const se::json::JsonValue* cur = &root;
    for (const auto seg : SplitPath(path)) {
        if (cur->type == se::json::Type::Object) {
            cur = cur->FindKey(seg);
            if (!cur) return nullptr;
        } else if (cur->type == se::json::Type::Array) {
            std::size_t idx = 0;
            if (!TryParseIndex(seg, idx) || idx >= cur->arrayVal.size()) return nullptr;
            cur = &cur->arrayVal[idx];
        } else {
            return nullptr;
        }
    }
    return cur;
}

} // namespace

int DocumentStore::Create() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (std::size_t i = 0; i < kMaxDocs; ++i) {
        if (!slots_[i].inUse) {
            slots_[i].inUse = true;
            slots_[i].root = se::json::JsonValue::MakeObject();
            return static_cast<int>(i + 1u);
        }
    }
    return 0;
}

int DocumentStore::Parse(std::string_view jsonStr) {
    se::json::JsonValue parsed;
    if (!se::json::Parse(jsonStr, parsed)) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (std::size_t i = 0; i < kMaxDocs; ++i) {
        if (!slots_[i].inUse) {
            slots_[i].inUse = true;
            slots_[i].root = std::move(parsed);
            return static_cast<int>(i + 1u);
        }
    }
    return 0;
}

int DocumentStore::LoadFile(const se::sfs::SandboxFileManager& fs, std::string_view relPath) {
    std::string raw;
    if (!fs.ReadAllPath(relPath, raw)) {
        return 0;
    }
    return Parse(raw);
}

bool DocumentStore::SaveFile(const se::sfs::SandboxFileManager& fs, int docId,
                             std::string_view relPath, bool pretty) const {
    std::string text;
    if (!Stringify(docId, pretty, text)) {
        return false;
    }
    return fs.WriteAllPath(relPath, text);
}

bool DocumentStore::Stringify(int docId, bool pretty, std::string& outStr) const {
    outStr.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (docId <= 0 || static_cast<std::size_t>(docId) > kMaxDocs) return false;
    const auto& slot = slots_[static_cast<std::size_t>(docId - 1)];
    if (!slot.inUse) return false;
    outStr = se::json::Stringify(slot.root, pretty);
    return true;
}

bool DocumentStore::Get(int docId, std::string_view path, se::json::JsonValue& outVal) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (docId <= 0 || static_cast<std::size_t>(docId) > kMaxDocs) return false;
    const auto& slot = slots_[static_cast<std::size_t>(docId - 1)];
    if (!slot.inUse) return false;
    const auto* node = ResolveConst(slot.root, path);
    if (!node) return false;
    outVal = *node;
    return true;
}

bool DocumentStore::Set(int docId, std::string_view path, se::json::JsonValue val) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (docId <= 0 || static_cast<std::size_t>(docId) > kMaxDocs) return false;
    auto& slot = slots_[static_cast<std::size_t>(docId - 1)];
    if (!slot.inUse) return false;

    const auto segs = SplitPath(path);
    if (segs.empty()) {
        slot.root = std::move(val);
        return true;
    }

    se::json::JsonValue* cur = &slot.root;
    for (std::size_t i = 0; i + 1u < segs.size(); ++i) {
        const auto seg = segs[i];
        if (cur->type == se::json::Type::Array) {
            std::size_t idx = 0;
            if (!TryParseIndex(seg, idx) || idx >= cur->arrayVal.size()) return false;
            cur = &cur->arrayVal[idx];
        } else {
            if (cur->type != se::json::Type::Object) {
                *cur = se::json::JsonValue::MakeObject();
            }
            auto* next = cur->FindKey(seg);
            if (!next) {
                cur->SetKey(std::string(seg), se::json::JsonValue::MakeObject());
                next = cur->FindKey(seg);
            }
            cur = next;
        }
    }

    const auto last = segs.back();
    if (cur->type == se::json::Type::Array) {
        std::size_t idx = 0;
        if (!TryParseIndex(last, idx)) return false;
        if (idx == cur->arrayVal.size()) {
            cur->arrayVal.push_back(std::move(val));
            return true;
        }
        if (idx < cur->arrayVal.size()) {
            cur->arrayVal[idx] = std::move(val);
            return true;
        }
        return false;
    }
    if (cur->type != se::json::Type::Object) {
        *cur = se::json::JsonValue::MakeObject();
    }
    cur->SetKey(std::string(last), std::move(val));
    return true;
}

bool DocumentStore::Has(int docId, std::string_view path) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (docId <= 0 || static_cast<std::size_t>(docId) > kMaxDocs) return false;
    const auto& slot = slots_[static_cast<std::size_t>(docId - 1)];
    if (!slot.inUse) return false;
    return ResolveConst(slot.root, path) != nullptr;
}

bool DocumentStore::Delete(int docId, std::string_view path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (docId <= 0 || static_cast<std::size_t>(docId) > kMaxDocs) return false;
    auto& slot = slots_[static_cast<std::size_t>(docId - 1)];
    if (!slot.inUse) return false;
    const auto segs = SplitPath(path);
    if (segs.empty()) return false;

    se::json::JsonValue* cur = &slot.root;
    for (std::size_t i = 0; i + 1u < segs.size(); ++i) {
        const auto seg = segs[i];
        if (cur->type == se::json::Type::Object) {
            cur = cur->FindKey(seg);
            if (!cur) return false;
        } else if (cur->type == se::json::Type::Array) {
            std::size_t idx = 0;
            if (!TryParseIndex(seg, idx) || idx >= cur->arrayVal.size()) return false;
            cur = &cur->arrayVal[idx];
        } else {
            return false;
        }
    }

    const auto last = segs.back();
    if (cur->type == se::json::Type::Object) {
        return cur->EraseKey(last);
    }
    if (cur->type == se::json::Type::Array) {
        std::size_t idx = 0;
        if (!TryParseIndex(last, idx) || idx >= cur->arrayVal.size()) return false;
        cur->arrayVal.erase(cur->arrayVal.begin() + static_cast<std::ptrdiff_t>(idx));
        return true;
    }
    return false;
}

bool DocumentStore::Keys(int docId, std::string_view path, std::vector<std::string>& outKeys) const {
    outKeys.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (docId <= 0 || static_cast<std::size_t>(docId) > kMaxDocs) return false;
    const auto& slot = slots_[static_cast<std::size_t>(docId - 1)];
    if (!slot.inUse) return false;
    const auto* node = ResolveConst(slot.root, path);
    if (!node) return false;
    if (node->type == se::json::Type::Object) {
        outKeys.reserve(node->objectVal.size());
        for (const auto& kv : node->objectVal) {
            outKeys.push_back(kv.first);
        }
        return true;
    }
    return false;
}

int DocumentStore::Size(int docId, std::string_view path) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (docId <= 0 || static_cast<std::size_t>(docId) > kMaxDocs) return -1;
    const auto& slot = slots_[static_cast<std::size_t>(docId - 1)];
    if (!slot.inUse) return -1;
    const auto* node = ResolveConst(slot.root, path);
    if (!node) return -1;
    if (node->type == se::json::Type::Array) return static_cast<int>(node->arrayVal.size());
    if (node->type == se::json::Type::Object) return static_cast<int>(node->objectVal.size());
    if (node->type == se::json::Type::String) return static_cast<int>(node->strVal.size());
    return 0;
}

bool DocumentStore::Destroy(int docId) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (docId <= 0 || static_cast<std::size_t>(docId) > kMaxDocs) return false;
    auto& slot = slots_[static_cast<std::size_t>(docId - 1)];
    if (!slot.inUse) return false;
    slot.inUse = false;
    slot.root = se::json::JsonValue::MakeNull();
    return true;
}

void DocumentStore::ClearAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& slot : slots_) {
        slot.inUse = false;
        slot.root = se::json::JsonValue::MakeNull();
    }
}

std::size_t DocumentStore::ActiveCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t c = 0;
    for (const auto& s : slots_) {
        if (s.inUse) ++c;
    }
    return c;
}

DocumentStore& GlobalDocs() {
    static DocumentStore store;
    return store;
}

} // namespace se::doc

namespace se::storage {

bool ValidateNamespace(std::string_view ns) {
    if (ns.empty() || ns.size() > 64u) return false;
    if (ns == "." || ns == ".." || ns.find("..") != std::string_view::npos) return false;
    for (unsigned char c : ns) {
        if (!std::isalnum(c) && c != '_' && c != '-' && c != '.') {
            return false;
        }
    }
    return true;
}

std::string PersistentStorage::NamespaceRelPath(std::string_view ns) {
    std::string rel = "_storage/";
    rel.append(ns);
    rel.append(".json");
    return rel;
}

PersistentStorage::NamespaceEntry* PersistentStorage::EnsureLoadedLocked(
    const se::sfs::SandboxFileManager& fs, std::string_view ns) {
    if (!ValidateNamespace(ns)) return nullptr;
    const std::string nsKey(ns);
    auto& entry = namespaces_[nsKey];
    if (!entry.loaded) {
        entry.root = se::json::JsonValue::MakeObject();
        entry.dirty = false;
        entry.loaded = true;
        std::string raw;
        if (fs.ReadAllPath(NamespaceRelPath(ns), raw)) {
            se::json::JsonValue parsed;
            if (se::json::Parse(raw, parsed) && parsed.type == se::json::Type::Object) {
                entry.root = std::move(parsed);
            }
        }
    }
    return &entry;
}

bool PersistentStorage::Set(const se::sfs::SandboxFileManager& fs, std::string_view ns,
                            std::string_view key, se::json::JsonValue val) {
    if (key.empty() || key.size() > 128u) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    auto* entry = EnsureLoadedLocked(fs, ns);
    if (!entry) return false;
    entry->root.SetKey(std::string(key), std::move(val));
    entry->dirty = true;
    return true;
}

bool PersistentStorage::Get(const se::sfs::SandboxFileManager& fs, std::string_view ns,
                            std::string_view key, se::json::JsonValue& outVal) {
    if (key.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    auto* entry = EnsureLoadedLocked(fs, ns);
    if (!entry) return false;
    const auto* found = entry->root.FindKey(key);
    if (!found) return false;
    outVal = *found;
    return true;
}

bool PersistentStorage::Has(const se::sfs::SandboxFileManager& fs, std::string_view ns,
                            std::string_view key) {
    if (key.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    auto* entry = EnsureLoadedLocked(fs, ns);
    if (!entry) return false;
    return entry->root.FindKey(key) != nullptr;
}

bool PersistentStorage::Delete(const se::sfs::SandboxFileManager& fs, std::string_view ns,
                               std::string_view key) {
    if (key.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    auto* entry = EnsureLoadedLocked(fs, ns);
    if (!entry) return false;
    if (!entry->root.EraseKey(key)) return false;
    entry->dirty = true;
    return true;
}

bool PersistentStorage::Keys(const se::sfs::SandboxFileManager& fs, std::string_view ns,
                             std::vector<std::string>& outKeys) {
    outKeys.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    auto* entry = EnsureLoadedLocked(fs, ns);
    if (!entry) return false;
    outKeys.reserve(entry->root.objectVal.size());
    for (const auto& kv : entry->root.objectVal) {
        outKeys.push_back(kv.first);
    }
    return true;
}

bool PersistentStorage::Clear(const se::sfs::SandboxFileManager& fs, std::string_view ns) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* entry = EnsureLoadedLocked(fs, ns);
    if (!entry) return false;
    entry->root = se::json::JsonValue::MakeObject();
    entry->dirty = true;
    return true;
}

bool PersistentStorage::Flush(const se::sfs::SandboxFileManager& fs, std::string_view ns) {
    if (!ValidateNamespace(ns)) return false;
    std::string serialized;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = namespaces_.find(std::string(ns));
        if (it == namespaces_.end() || !it->second.loaded) {
            return true;
        }
        serialized = se::json::Stringify(it->second.root, true);
        it->second.dirty = false;
    }
    return fs.WriteAllPath(NamespaceRelPath(ns), serialized);
}

bool PersistentStorage::FlushAll(const se::sfs::SandboxFileManager& fs) {
    std::vector<std::pair<std::string, std::string>> toWrite;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& kv : namespaces_) {
            if (kv.second.loaded && kv.second.dirty) {
                toWrite.emplace_back(kv.first, se::json::Stringify(kv.second.root, true));
                kv.second.dirty = false;
            }
        }
    }
    bool allOk = true;
    for (const auto& item : toWrite) {
        if (!fs.WriteAllPath(NamespaceRelPath(item.first), item.second)) {
            allOk = false;
        }
    }
    return allOk;
}

void PersistentStorage::ResetCache() {
    std::lock_guard<std::mutex> lock(mutex_);
    namespaces_.clear();
}

PersistentStorage& GlobalStorage() {
    static PersistentStorage instance;
    return instance;
}

} // namespace se::storage
