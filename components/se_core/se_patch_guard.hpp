#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace se {

bool VerifyMemoryBytes(const void* address, const std::uint8_t* expected, std::size_t length);

struct PatchRecord {
    std::string name;
    std::uintptr_t address = 0;
    std::vector<std::uint8_t> original_bytes;
    void* detour_trampoline = nullptr;
    bool active = false;
};

class PatchGuard {
public:
    bool VerifyAndPatchBytes(const char* name, std::uintptr_t address,
                             const std::uint8_t* expected, std::size_t expected_len,
                             const std::uint8_t* replacement, std::size_t replacement_len);

    bool VerifyAndPatchCall(const char* name, std::uintptr_t call_site,
                            const std::uint8_t* expected, std::size_t expected_len,
                            const void* target_fn);

    bool VerifyAndPatchJump(const char* name, std::uintptr_t jump_site,
                            const std::uint8_t* expected, std::size_t expected_len,
                            const void* target_fn);

    bool VerifyAndDetour(const char* name, std::uintptr_t entry_addr,
                         const std::uint8_t* expected, std::size_t expected_len,
                         void* detour_fn, void** out_original);

    void RevertAll();
    std::size_t ActiveCount() const;

private:
    std::vector<PatchRecord> records_;
};

PatchGuard& GlobalPatchGuard();

} // namespace se
