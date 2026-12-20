#pragma once

#include <cstdint>
#include <string>

namespace se {

inline constexpr const char* kRetailBlackOpsSha256 =
    "197e442b0505338399676cc6b38e14be031a4692867da6e00cda07c47f3e2f43";
inline constexpr std::uintptr_t kRetailBlackOpsImageBase = 0x00400000u;
inline constexpr const char* kModToolsLinkerPcSha256 =
    "5fcb89d7996a00ffe6e95ec4dd7172a65725113b425965d371f62270defebe0a";

struct ExecutableIdentity {
    bool is_supported_blackops = false;
    bool is_supported_linker = false;
    std::uintptr_t image_base = 0;
    std::string sha256;
    std::string exe_path;
    std::string reason;
};

const ExecutableIdentity& VerifyCurrentExecutable();

} // namespace se
