#include "se_patch_guard.hpp"
#include "se_log.hpp"

#include <cstring>

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include "../shared/detours/Detours.h"
#endif

namespace se {
namespace {

bool WriteProtectedBytes(std::uintptr_t address, const std::uint8_t* data, std::size_t length) {
    if (!address || !data || length == 0) return false;
#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
    DWORD old_protect = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(address), length, PAGE_EXECUTE_READWRITE, &old_protect)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(address), data, length);
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(address), length, old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), length);
    return true;
#else
    std::memcpy(reinterpret_cast<void*>(address), data, length);
    return true;
#endif
}

} // namespace

bool VerifyMemoryBytes(const void* address, const std::uint8_t* expected, std::size_t length) {
    if (!address || !expected || length == 0) return false;
#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(address, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const auto region_end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    const auto target_end = reinterpret_cast<std::uintptr_t>(address) + length;
    if (target_end < reinterpret_cast<std::uintptr_t>(address) || target_end > region_end) return false;
#endif
    return std::memcmp(address, expected, length) == 0;
}

bool PatchGuard::VerifyAndPatchBytes(const char* name, std::uintptr_t address,
                                     const std::uint8_t* expected, std::size_t expected_len,
                                     const std::uint8_t* replacement, std::size_t replacement_len) {
    const char* label = name ? name : "<unnamed>";
    if (!address || !expected || !replacement || expected_len == 0 || replacement_len == 0 || replacement_len > expected_len) {
        log::Error("PatchGuard", "invalid arguments for patch '%s'", label);
        return false;
    }
    if (!VerifyMemoryBytes(reinterpret_cast<const void*>(address), expected, expected_len)) {
        log::Error("PatchGuard", "byte verification failed for '%s' at 0x%08X (fail-closed)",
                   label, static_cast<unsigned int>(address));
        return false;
    }

    PatchRecord rec{};
    rec.name = label;
    rec.address = address;
    rec.original_bytes.assign(expected, expected + replacement_len);

    if (!WriteProtectedBytes(address, replacement, replacement_len)) {
        log::Error("PatchGuard", "VirtualProtect/write failed for '%s' at 0x%08X",
                   label, static_cast<unsigned int>(address));
        return false;
    }

    rec.active = true;
    records_.push_back(std::move(rec));
    log::Info("PatchGuard", "applied '%s' at 0x%08X (%u bytes)",
              label, static_cast<unsigned int>(address), static_cast<unsigned int>(replacement_len));
    return true;
}

bool PatchGuard::VerifyAndPatchCall(const char* name, std::uintptr_t call_site,
                                    const std::uint8_t* expected, std::size_t expected_len,
                                    const void* target_fn) {
    const char* label = name ? name : "<unnamed>";
    if (!target_fn || expected_len < 5 || expected[0] != 0xE8u) {
        log::Error("PatchGuard", "invalid call patch '%s'", label);
        return false;
    }
    const auto target_addr = reinterpret_cast<std::uintptr_t>(target_fn);
    const std::uint32_t rel = static_cast<std::uint32_t>(target_addr - (call_site + 5u));
    if (static_cast<std::uint32_t>(call_site + 5u + rel) != static_cast<std::uint32_t>(target_addr)) {
        log::Error("PatchGuard", "rel32 overflow for call '%s'", label);
        return false;
    }
    std::uint8_t patch[5]{0xE8u, 0, 0, 0, 0};
    std::memcpy(patch + 1, &rel, sizeof(rel));
    return VerifyAndPatchBytes(label, call_site, expected, expected_len, patch, sizeof(patch));
}

bool PatchGuard::VerifyAndPatchJump(const char* name, std::uintptr_t jump_site,
                                    const std::uint8_t* expected, std::size_t expected_len,
                                    const void* target_fn) {
    const char* label = name ? name : "<unnamed>";
    if (!target_fn || expected_len < 5 || expected[0] != 0xE9u) {
        log::Error("PatchGuard", "invalid jump patch '%s'", label);
        return false;
    }
    const auto target_addr = reinterpret_cast<std::uintptr_t>(target_fn);
    const std::uint32_t rel = static_cast<std::uint32_t>(target_addr - (jump_site + 5u));
    if (static_cast<std::uint32_t>(jump_site + 5u + rel) != static_cast<std::uint32_t>(target_addr)) {
        log::Error("PatchGuard", "rel32 overflow for jump '%s'", label);
        return false;
    }
    std::uint8_t patch[5]{0xE9u, 0, 0, 0, 0};
    std::memcpy(patch + 1, &rel, sizeof(rel));
    return VerifyAndPatchBytes(label, jump_site, expected, expected_len, patch, sizeof(patch));
}

bool PatchGuard::VerifyAndDetour(const char* name, std::uintptr_t entry_addr,
                                 const std::uint8_t* expected, std::size_t expected_len,
                                 void* detour_fn, void** out_original) {
    const char* label = name ? name : "<unnamed>";
    if (!entry_addr || !expected || expected_len == 0 || !detour_fn) {
        log::Error("PatchGuard", "invalid detour arguments for '%s'", label);
        return false;
    }
    if (!VerifyMemoryBytes(reinterpret_cast<const void*>(entry_addr), expected, expected_len)) {
        log::Error("PatchGuard", "detour byte verification failed for '%s' at 0x%08X (fail-closed)",
                   label, static_cast<unsigned int>(entry_addr));
        return false;
    }
#if defined(_WIN32) && !defined(LMSE_HOST_TEST) && defined(_M_IX86)
    void* orig = Detours::X86::DetourFunction(
        reinterpret_cast<PBYTE>(entry_addr),
        reinterpret_cast<PBYTE>(detour_fn));
    if (!orig) {
        log::Error("PatchGuard", "DetourFunction failed for '%s' at 0x%08X",
                   label, static_cast<unsigned int>(entry_addr));
        return false;
    }
    if (out_original) *out_original = orig;
    PatchRecord rec{};
    rec.name = label;
    rec.address = entry_addr;
    rec.detour_trampoline = orig;
    rec.active = true;
    records_.push_back(std::move(rec));
    log::Info("PatchGuard", "installed detour '%s' at 0x%08X -> %p (orig=%p)",
              label, static_cast<unsigned int>(entry_addr), detour_fn, orig);
    return true;
#else
    if (out_original) *out_original = nullptr;
    log::Warn("PatchGuard", "detour '%s' skipped on non-x86 host build", label);
    return false;
#endif
}

void PatchGuard::RevertAll() {
    for (auto it = records_.rbegin(); it != records_.rend(); ++it) {
        if (!it->active) continue;
        if (it->detour_trampoline) {
#if defined(_WIN32) && !defined(LMSE_HOST_TEST) && defined(_M_IX86)
            Detours::X86::DetourRemove(reinterpret_cast<PBYTE>(it->detour_trampoline));
#endif
        } else if (!it->original_bytes.empty()) {
            WriteProtectedBytes(it->address, it->original_bytes.data(), it->original_bytes.size());
        }
        it->active = false;
    }
}

std::size_t PatchGuard::ActiveCount() const {
    std::size_t count = 0;
    for (const auto& rec : records_) {
        if (rec.active) ++count;
    }
    return count;
}

PatchGuard& GlobalPatchGuard() {
    static PatchGuard instance;
    return instance;
}

} // namespace se
