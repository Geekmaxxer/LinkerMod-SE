#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace se::stdlib {

// String operations
std::vector<std::string> StrSplit(std::string_view str, std::string_view delim);
std::string StrJoin(const std::vector<std::string>& parts, std::string_view sep);
std::string StrTrim(std::string_view str);
std::string StrReplace(std::string_view str, std::string_view from, std::string_view to);
bool StrStartsWith(std::string_view str, std::string_view prefix);
bool StrEndsWith(std::string_view str, std::string_view suffix);
bool StrContains(std::string_view str, std::string_view sub);
int StrIndexOf(std::string_view str, std::string_view sub, int startIndex = 0);
std::string StrToUpper(std::string_view str);
std::string StrToLower(std::string_view str);

// Safe bounded regex operations
bool RegexMatch(std::string_view str, std::string_view pattern);
std::string RegexReplace(std::string_view str, std::string_view pattern, std::string_view replacement);

// Encoding & hashing
std::string Base64Encode(std::string_view data);
bool Base64Decode(std::string_view b64, std::string& outData);
std::uint32_t Crc32(const void* data, std::size_t len);
std::uint32_t Crc32(std::string_view data);
std::string Sha256Hex(std::string_view data);

// Bitwise & math
std::int32_t BitAnd(std::int32_t a, std::int32_t b);
std::int32_t BitOr(std::int32_t a, std::int32_t b);
std::int32_t BitXor(std::int32_t a, std::int32_t b);
std::int32_t BitNot(std::int32_t a);
std::int32_t BitShl(std::int32_t a, int shift);
std::int32_t BitShr(std::int32_t a, int shift);

double Clamp(double v, double lo, double hi);
double Lerp(double a, double b, double t);
double SmoothStep(double edge0, double edge1, double x);
double Pow(double base, double exp);
double Log(double x);
double Log10(double x);
double Atan2(double y, double x);
bool IsNaN(double x);
bool IsFinite(double x);
std::int32_t FloatToBits(float f);
float BitsToFloat(std::int32_t bits);

// Time
std::int64_t GetUnixTime();
std::string GetLocalTimeString(std::string_view fmt = "%Y-%m-%d %H:%M:%S");
double GetHighResTimeMs();

// Independent deterministic Xoshiro256** PRNG streams
inline constexpr std::size_t kMaxRngStreams = 256u;

class RngPool {
public:
    int Create(std::uint64_t seed);
    bool NextInt(int id, int minVal, int maxVal, int& outVal);
    bool NextFloat(int id, float& outVal);
    bool Destroy(int id);
    void ClearAll();
    std::size_t ActiveCount() const;

private:
    struct RngSlot {
        bool inUse = false;
        std::uint64_t s[4]{};
    };

    static std::uint64_t NextU64(RngSlot& slot);

    mutable std::mutex mutex_;
    RngSlot slots_[kMaxRngStreams]{};
};

RngPool& GlobalRng();

} // namespace se::stdlib
