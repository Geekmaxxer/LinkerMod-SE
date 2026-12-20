#include "se_stdlib.hpp"
#include "se_sha256.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <regex>

namespace se::stdlib {

std::vector<std::string> StrSplit(std::string_view str, std::string_view delim) {
    std::vector<std::string> out;
    if (delim.empty()) {
        out.reserve(str.size());
        for (char c : str) {
            out.emplace_back(1u, c);
        }
        return out;
    }
    std::size_t pos = 0;
    while (pos <= str.size()) {
        const std::size_t found = str.find(delim, pos);
        if (found == std::string_view::npos) {
            out.emplace_back(str.substr(pos));
            break;
        }
        out.emplace_back(str.substr(pos, found - pos));
        pos = found + delim.size();
    }
    return out;
}

std::string StrJoin(const std::vector<std::string>& parts, std::string_view sep) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out.append(sep);
        out.append(parts[i]);
    }
    return out;
}

std::string StrTrim(std::string_view str) {
    std::size_t start = 0;
    while (start < str.size() && std::isspace(static_cast<unsigned char>(str[start]))) {
        ++start;
    }
    std::size_t end = str.size();
    while (end > start && std::isspace(static_cast<unsigned char>(str[end - 1u]))) {
        --end;
    }
    return std::string(str.substr(start, end - start));
}

std::string StrReplace(std::string_view str, std::string_view from, std::string_view to) {
    if (from.empty()) return std::string(str);
    std::string out;
    out.reserve(str.size());
    std::size_t pos = 0;
    while (pos < str.size()) {
        const std::size_t found = str.find(from, pos);
        if (found == std::string_view::npos) {
            out.append(str.substr(pos));
            break;
        }
        out.append(str.substr(pos, found - pos));
        out.append(to);
        pos = found + from.size();
    }
    return out;
}

bool StrStartsWith(std::string_view str, std::string_view prefix) {
    return str.size() >= prefix.size() && str.substr(0, prefix.size()) == prefix;
}

bool StrEndsWith(std::string_view str, std::string_view suffix) {
    return str.size() >= suffix.size() && str.substr(str.size() - suffix.size()) == suffix;
}

bool StrContains(std::string_view str, std::string_view sub) {
    return str.find(sub) != std::string_view::npos;
}

int StrIndexOf(std::string_view str, std::string_view sub, int startIndex) {
    if (startIndex < 0) startIndex = 0;
    if (static_cast<std::size_t>(startIndex) > str.size()) return -1;
    const std::size_t found = str.find(sub, static_cast<std::size_t>(startIndex));
    return (found == std::string_view::npos) ? -1 : static_cast<int>(found);
}

std::string StrToUpper(std::string_view str) {
    std::string out;
    out.reserve(str.size());
    for (unsigned char c : str) {
        out.push_back(static_cast<char>(std::toupper(c)));
    }
    return out;
}

std::string StrToLower(std::string_view str) {
    std::string out;
    out.reserve(str.size());
    for (unsigned char c : str) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool RegexMatch(std::string_view str, std::string_view pattern) {
    if (pattern.empty() || pattern.size() > 512u || str.size() > 65536u) {
        return false;
    }
    try {
        const std::regex re(pattern.begin(), pattern.end(), std::regex::ECMAScript);
        return std::regex_search(str.begin(), str.end(), re);
    } catch (const std::regex_error&) {
        return false;
    }
}

std::string RegexReplace(std::string_view str, std::string_view pattern, std::string_view replacement) {
    if (pattern.empty() || pattern.size() > 512u || str.size() > 65536u || replacement.size() > 4096u) {
        return std::string(str);
    }
    try {
        const std::regex re(pattern.begin(), pattern.end(), std::regex::ECMAScript);
        const std::string src(str);
        const std::string rep(replacement);
        return std::regex_replace(src, re, rep);
    } catch (const std::regex_error&) {
        return std::string(str);
    }
}

std::string Base64Encode(std::string_view data) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2u) / 3u) * 4u);

    std::size_t i = 0;
    while (i + 3u <= data.size()) {
        const std::uint32_t v =
            (static_cast<std::uint32_t>(static_cast<unsigned char>(data[i])) << 16) |
            (static_cast<std::uint32_t>(static_cast<unsigned char>(data[i + 1u])) << 8) |
            static_cast<std::uint32_t>(static_cast<unsigned char>(data[i + 2u]));
        out.push_back(kAlphabet[(v >> 18) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 12) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 6) & 0x3Fu]);
        out.push_back(kAlphabet[v & 0x3Fu]);
        i += 3u;
    }

    const std::size_t rem = data.size() - i;
    if (rem == 1u) {
        const std::uint32_t v = static_cast<std::uint32_t>(static_cast<unsigned char>(data[i])) << 16;
        out.push_back(kAlphabet[(v >> 18) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 12) & 0x3Fu]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2u) {
        const std::uint32_t v =
            (static_cast<std::uint32_t>(static_cast<unsigned char>(data[i])) << 16) |
            (static_cast<std::uint32_t>(static_cast<unsigned char>(data[i + 1u])) << 8);
        out.push_back(kAlphabet[(v >> 18) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 12) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 6) & 0x3Fu]);
        out.push_back('=');
    }
    return out;
}

bool Base64Decode(std::string_view b64, std::string& outData) {
    outData.clear();
    auto decodeChar = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };

    std::string cleaned;
    cleaned.reserve(b64.size());
    for (unsigned char c : b64) {
        if (std::isspace(c)) continue;
        cleaned.push_back(static_cast<char>(c));
    }
    if (cleaned.empty()) return true;
    if ((cleaned.size() % 4u) != 0u) return false;

    outData.reserve((cleaned.size() / 4u) * 3u);
    for (std::size_t i = 0; i < cleaned.size(); i += 4u) {
        const unsigned char c0 = static_cast<unsigned char>(cleaned[i]);
        const unsigned char c1 = static_cast<unsigned char>(cleaned[i + 1u]);
        const unsigned char c2 = static_cast<unsigned char>(cleaned[i + 2u]);
        const unsigned char c3 = static_cast<unsigned char>(cleaned[i + 3u]);

        const int v0 = decodeChar(c0);
        const int v1 = decodeChar(c1);
        if (v0 < 0 || v1 < 0) return false;

        if (c2 == '=' && c3 == '=') {
            if (i + 4u != cleaned.size()) return false;
            const std::uint32_t triple = (static_cast<std::uint32_t>(v0) << 18) | (static_cast<std::uint32_t>(v1) << 12);
            outData.push_back(static_cast<char>((triple >> 16) & 0xFFu));
            break;
        }
        const int v2 = decodeChar(c2);
        if (v2 < 0) return false;
        if (c3 == '=') {
            if (i + 4u != cleaned.size()) return false;
            const std::uint32_t triple =
                (static_cast<std::uint32_t>(v0) << 18) |
                (static_cast<std::uint32_t>(v1) << 12) |
                (static_cast<std::uint32_t>(v2) << 6);
            outData.push_back(static_cast<char>((triple >> 16) & 0xFFu));
            outData.push_back(static_cast<char>((triple >> 8) & 0xFFu));
            break;
        }
        const int v3 = decodeChar(c3);
        if (v3 < 0) return false;
        const std::uint32_t triple =
            (static_cast<std::uint32_t>(v0) << 18) |
            (static_cast<std::uint32_t>(v1) << 12) |
            (static_cast<std::uint32_t>(v2) << 6) |
            static_cast<std::uint32_t>(v3);
        outData.push_back(static_cast<char>((triple >> 16) & 0xFFu));
        outData.push_back(static_cast<char>((triple >> 8) & 0xFFu));
        outData.push_back(static_cast<char>(triple & 0xFFu));
    }
    return true;
}

std::uint32_t Crc32(const void* data, std::size_t len) {
    static const std::uint32_t* table = []() {
        static std::uint32_t t[256];
        for (std::uint32_t i = 0; i < 256u; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();

    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ bytes[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

std::uint32_t Crc32(std::string_view data) {
    return Crc32(data.data(), data.size());
}

std::string Sha256Hex(std::string_view data) {
    return se::Sha256Hex(data.data(), data.size());
}

std::int32_t BitAnd(std::int32_t a, std::int32_t b) { return a & b; }
std::int32_t BitOr(std::int32_t a, std::int32_t b) { return a | b; }
std::int32_t BitXor(std::int32_t a, std::int32_t b) { return a ^ b; }
std::int32_t BitNot(std::int32_t a) { return ~a; }

std::int32_t BitShl(std::int32_t a, int shift) {
    if (shift < 0 || shift >= 32) return 0;
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(a) << static_cast<unsigned int>(shift));
}

std::int32_t BitShr(std::int32_t a, int shift) {
    if (shift < 0 || shift >= 32) return 0;
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(a) >> static_cast<unsigned int>(shift));
}

double Clamp(double v, double lo, double hi) {
    if (lo > hi) std::swap(lo, hi);
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

double Lerp(double a, double b, double t) {
    return a + (b - a) * t;
}

double SmoothStep(double edge0, double edge1, double x) {
    if (edge0 == edge1) return (x < edge0) ? 0.0 : 1.0;
    const double t = Clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

double Pow(double base, double exp) { return std::pow(base, exp); }
double Log(double x) { return std::log(x); }
double Log10(double x) { return std::log10(x); }
double Atan2(double y, double x) { return std::atan2(y, x); }
bool IsNaN(double x) { return std::isnan(x); }
bool IsFinite(double x) { return std::isfinite(x); }

std::int32_t FloatToBits(float f) {
    std::int32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

float BitsToFloat(std::int32_t bits) {
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

std::int64_t GetUnixTime() {
    const auto now = std::chrono::system_clock::now();
    return std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
}

std::string GetLocalTimeString(std::string_view fmt) {
    const std::string_view useFmt = fmt.empty() ? std::string_view("%Y-%m-%d %H:%M:%S") : fmt;
    // Validate strftime specifiers so MSVC CRT invalid-parameter handler can never terminate the process
    if (useFmt.size() > 128u) return {};
    static constexpr std::string_view kAllowedSpecifiers = "aAbBcdHIjmMpSUwWxXyYZ%";
    for (std::size_t i = 0; i < useFmt.size(); ++i) {
        if (useFmt[i] == '%') {
            if (i + 1u >= useFmt.size()) return {};
            const char spec = useFmt[i + 1u];
            if (kAllowedSpecifiers.find(spec) == std::string_view::npos) {
                return {};
            }
            ++i;
        }
    }

    const std::time_t now = std::time(nullptr);
    std::tm localTm{};
#if defined(_WIN32)
    if (localtime_s(&localTm, &now) != 0) return {};
#else
    if (!localtime_r(&now, &localTm)) return {};
#endif
    char buf[256]{};
    const std::string fmtStr(useFmt);
    const std::size_t written = std::strftime(buf, sizeof(buf), fmtStr.c_str(), &localTm);
    return std::string(buf, written);
}

double GetHighResTimeMs() {
    static const auto kOrigin = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(now - kOrigin).count();
}

namespace {

std::uint64_t SplitMix64(std::uint64_t& state) {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

inline std::uint64_t Rotl64(std::uint64_t x, int k) {
    return (x << k) | (x >> (64 - k));
}

} // namespace

std::uint64_t RngPool::NextU64(RngSlot& slot) {
    const std::uint64_t result = Rotl64(slot.s[1] * 5ULL, 7) * 9ULL;
    const std::uint64_t t = slot.s[1] << 17;
    slot.s[2] ^= slot.s[0];
    slot.s[3] ^= slot.s[1];
    slot.s[1] ^= slot.s[2];
    slot.s[0] ^= slot.s[3];
    slot.s[2] ^= t;
    slot.s[3] = Rotl64(slot.s[3], 45);
    return result;
}

int RngPool::Create(std::uint64_t seed) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (std::size_t i = 0; i < kMaxRngStreams; ++i) {
        if (!slots_[i].inUse) {
            slots_[i].inUse = true;
            std::uint64_t sm = seed;
            slots_[i].s[0] = SplitMix64(sm);
            slots_[i].s[1] = SplitMix64(sm);
            slots_[i].s[2] = SplitMix64(sm);
            slots_[i].s[3] = SplitMix64(sm);
            return static_cast<int>(i + 1u);
        }
    }
    return 0;
}

bool RngPool::NextInt(int id, int minVal, int maxVal, int& outVal) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (id <= 0 || static_cast<std::size_t>(id) > kMaxRngStreams) return false;
    auto& slot = slots_[static_cast<std::size_t>(id - 1)];
    if (!slot.inUse) return false;
    if (minVal > maxVal) std::swap(minVal, maxVal);
    const std::uint64_t span = static_cast<std::uint64_t>(
        static_cast<std::int64_t>(maxVal) - static_cast<std::int64_t>(minVal)) + 1ULL;
    const std::uint64_t r = NextU64(slot);
    outVal = static_cast<int>(static_cast<std::int64_t>(minVal) + static_cast<std::int64_t>(r % span));
    return true;
}

bool RngPool::NextFloat(int id, float& outVal) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (id <= 0 || static_cast<std::size_t>(id) > kMaxRngStreams) return false;
    auto& slot = slots_[static_cast<std::size_t>(id - 1)];
    if (!slot.inUse) return false;
    // 24-bit mantissa uniform float in [0.0f, 1.0f)
    const std::uint64_t r = NextU64(slot);
    outVal = static_cast<float>(r >> 40) * (1.0f / 16777216.0f);
    return true;
}

bool RngPool::Destroy(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (id <= 0 || static_cast<std::size_t>(id) > kMaxRngStreams) return false;
    auto& slot = slots_[static_cast<std::size_t>(id - 1)];
    if (!slot.inUse) return false;
    slot.inUse = false;
    return true;
}

void RngPool::ClearAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& s : slots_) {
        s.inUse = false;
    }
}

std::size_t RngPool::ActiveCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t c = 0;
    for (const auto& s : slots_) {
        if (s.inUse) ++c;
    }
    return c;
}

RngPool& GlobalRng() {
    static RngPool pool;
    return pool;
}

} // namespace se::stdlib
