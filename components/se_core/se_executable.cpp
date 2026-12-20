#include "se_executable.hpp"
#include "se_sha256.hpp"

#include <filesystem>

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace se {

const ExecutableIdentity& VerifyCurrentExecutable() {
    static const ExecutableIdentity cached = []() {
        ExecutableIdentity id{};
#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
        HMODULE self = GetModuleHandleW(nullptr);
        id.image_base = reinterpret_cast<std::uintptr_t>(self);

        wchar_t path_buf[MAX_PATH * 4]{};
        const DWORD len = GetModuleFileNameW(self, path_buf, static_cast<DWORD>(std::size(path_buf)));
        if (len == 0 || len >= std::size(path_buf)) {
            id.reason = "GetModuleFileNameW failed";
            return id;
        }

        std::filesystem::path exe_path(path_buf);
        id.exe_path = exe_path.string();
        id.sha256 = Sha256File(exe_path);
        if (id.sha256.empty()) {
            id.reason = "Failed to hash current executable";
            return id;
        }

        if (id.sha256 == kRetailBlackOpsSha256) {
            if (id.image_base == kRetailBlackOpsImageBase) {
                id.is_supported_blackops = true;
                id.reason = "Verified retail Steam BlackOps.exe";
            } else {
                id.reason = "BlackOps.exe SHA-256 matches, but ImageBase is not 0x00400000";
            }
        } else if (id.sha256 == kModToolsLinkerPcSha256) {
            id.is_supported_linker = true;
            id.reason = "Verified Mod Tools linker_pc.exe";
        } else {
            id.reason = "Unrecognized executable SHA-256";
        }
#else
        id.reason = "Host test build";
#endif
        return id;
    }();
    return cached;
}

} // namespace se
