#include "se_executable.hpp"
#include "se_sha256.hpp"

#include <cstring>
#include <filesystem>

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace se {
namespace {

constexpr std::uint8_t kExpectedComInitArena[5] = {
    0xE8u, 0xB6u, 0x14u, 0xDAu, 0xFFu
};

constexpr std::uint8_t kExpectedDbInitEntryPool[9] = {
    0xE8u, 0x85u, 0xDEu, 0x00u, 0xB8u, 0x10u, 0x00u, 0x00u, 0x00u
};

constexpr std::uint8_t kExpectedClParseSnapshot[8] = {
    0xE8u, 0xCCu, 0xC8u, 0x32u, 0x00u, 0x83u, 0xC4u, 0x08u
};

constexpr std::uint32_t kExpectedPoolSizes0To7[8] = {
    64u, 64u, 64u, 64u, 6000u, 1000u, 2800u, 2048u
};

bool VerifyPeIdentityOnly(const PeIdentitySnapshot& pe, std::string& out_reason) {
    if (pe.machine != kRetailBlackOpsMachine) {
        out_reason = "PE Machine mismatch (expected 0x014C x86)";
        return false;
    }
    if (pe.image_base != kRetailBlackOpsImageBase) {
        out_reason = "PE ImageBase mismatch (expected 0x00400000)";
        return false;
    }
    if (pe.time_date_stamp != kRetailBlackOpsTimeDateStamp) {
        out_reason = "PE TimeDateStamp mismatch (expected 0x4E601011)";
        return false;
    }
    if (pe.entry_point_rva != kRetailBlackOpsEntryPointRva) {
        out_reason = "PE AddressOfEntryPoint mismatch (expected 0x0056DA57)";
        return false;
    }
    if (pe.size_of_image != kRetailBlackOpsSizeOfImage) {
        out_reason = "PE SizeOfImage mismatch (expected 0x04277000)";
        return false;
    }
    if (pe.is_german_binary) {
        out_reason = "Unsupported German Steam CEG BlackOps.exe binary";
        return false;
    }
    return true;
}

bool VerifyEngineAnchorsOnly(const EngineAnchorSnapshot& anchors, std::string& out_reason) {
    if (!anchors.readable) {
        out_reason = "Engine memory anchors unreadable";
        return false;
    }
    if (std::memcmp(anchors.com_init_arena, kExpectedComInitArena, sizeof(kExpectedComInitArena)) != 0) {
        out_reason = "Engine anchor mismatch: Com_Init arena callsite (0x0082CEE5)";
        return false;
    }
    if (std::memcmp(anchors.db_init_entry_pool, kExpectedDbInitEntryPool, sizeof(kExpectedDbInitEntryPool)) != 0) {
        out_reason = "Engine anchor mismatch: DB_InitAssetEntryPool (0x007A28E1)";
        return false;
    }
    if (std::memcmp(anchors.cl_parse_snapshot, kExpectedClParseSnapshot, sizeof(kExpectedClParseSnapshot)) != 0) {
        out_reason = "Engine anchor mismatch: CL_ParseSnapshot (0x005589AF)";
        return false;
    }
    if (std::memcmp(anchors.pool_sizes_0_to_7, kExpectedPoolSizes0To7, sizeof(kExpectedPoolSizes0To7)) != 0) {
        out_reason = "Engine anchor mismatch: g_poolSize[0..7] (0x00B73EF8)";
        return false;
    }
    return true;
}

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
bool IsReadableProtection(DWORD protect) {
    if ((protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    return base == PAGE_READONLY ||
           base == PAGE_READWRITE ||
           base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READ ||
           base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_EXECUTE_WRITECOPY;
}

bool IsRangeReadable(std::uintptr_t addr, std::size_t length) {
    if (addr == 0u || length == 0u) {
        return false;
    }
    const std::uintptr_t end = addr + length;
    if (end < addr) {
        return false;
    }

    std::uintptr_t cursor = addr;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0u) {
            return false;
        }
        if (mbi.State != MEM_COMMIT || !IsReadableProtection(mbi.Protect)) {
            return false;
        }
        const std::uintptr_t region_end =
            reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (region_end <= cursor) {
            return false;
        }
        cursor = region_end;
    }
    return true;
}

bool TryReadCurrentProcessMemory(std::uintptr_t addr, void* dst, std::size_t length) {
    if (!dst || !IsRangeReadable(addr, length)) {
        return false;
    }
    SIZE_T bytes_read = 0u;
    if (!ReadProcessMemory(GetCurrentProcess(),
                           reinterpret_cast<LPCVOID>(addr),
                           dst,
                           length,
                           &bytes_read)) {
        return false;
    }
    return bytes_read == length;
}

bool CapturePeIdentity(std::uintptr_t image_base, PeIdentitySnapshot& out_pe) {
    out_pe = PeIdentitySnapshot{};
    out_pe.image_base = image_base;

    IMAGE_DOS_HEADER dos{};
    if (!TryReadCurrentProcessMemory(image_base, &dos, sizeof(dos))) {
        return false;
    }
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 || dos.e_lfanew >= 0x100000) {
        return false;
    }

    IMAGE_NT_HEADERS32 nt{};
    const std::uintptr_t nt_addr = image_base + static_cast<std::uintptr_t>(dos.e_lfanew);
    if (!TryReadCurrentProcessMemory(nt_addr, &nt, sizeof(nt))) {
        return false;
    }
    if (nt.Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }

    out_pe.machine = nt.FileHeader.Machine;
    out_pe.characteristics = nt.FileHeader.Characteristics;
    out_pe.time_date_stamp = nt.FileHeader.TimeDateStamp;
    out_pe.entry_point_rva = nt.OptionalHeader.AddressOfEntryPoint;
    out_pe.size_of_image = nt.OptionalHeader.SizeOfImage;

    // Check German Steam CEG PDB path marker at 0x00B61694 if within image bounds.
    const std::size_t german_len = std::strlen(kGermanRetailPdbPath);
    if (kRetailPdbPathAddr >= image_base &&
        (kRetailPdbPathAddr - image_base) + german_len <= static_cast<std::uintptr_t>(out_pe.size_of_image)) {
        char pdb_buf[128]{};
        if (german_len < sizeof(pdb_buf) &&
            TryReadCurrentProcessMemory(kRetailPdbPathAddr, pdb_buf, german_len)) {
            if (std::memcmp(pdb_buf, kGermanRetailPdbPath, german_len) == 0) {
                out_pe.is_german_binary = true;
            }
        }
    }

    return true;
}

EngineAnchorSnapshot CaptureEngineAnchors() {
    EngineAnchorSnapshot snap{};
    const bool ok1 = TryReadCurrentProcessMemory(
        kAnchorComInitArenaAddr, snap.com_init_arena, sizeof(snap.com_init_arena));
    const bool ok2 = TryReadCurrentProcessMemory(
        kAnchorDbInitEntryPoolAddr, snap.db_init_entry_pool, sizeof(snap.db_init_entry_pool));
    const bool ok3 = TryReadCurrentProcessMemory(
        kAnchorClParseSnapshotAddr, snap.cl_parse_snapshot, sizeof(snap.cl_parse_snapshot));
    const bool ok4 = TryReadCurrentProcessMemory(
        kAnchorPoolSizesAddr, snap.pool_sizes_0_to_7, sizeof(snap.pool_sizes_0_to_7));
    snap.readable = ok1 && ok2 && ok3 && ok4;
    return snap;
}
#endif

} // namespace

bool VerifyRetailBlackOpsIdentity(const PeIdentitySnapshot& pe,
                                  const EngineAnchorSnapshot& anchors,
                                  std::string& out_reason) {
    if (!VerifyPeIdentityOnly(pe, out_reason)) {
        return false;
    }
    if (!VerifyEngineAnchorsOnly(anchors, out_reason)) {
        return false;
    }
    const bool laa = (pe.characteristics & kPeCharacteristicLargeAddressAware) != 0u;
    out_reason = laa
        ? "Verified retail Steam BlackOps.exe (CEG/PE+anchors, LAA=1)"
        : "Verified retail Steam BlackOps.exe (CEG/PE+anchors, LAA=0)";
    return true;
}

const ExecutableIdentity& VerifyCurrentExecutable() {
    static const ExecutableIdentity cached = []() {
        ExecutableIdentity id{};
#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
        HMODULE self = GetModuleHandleW(nullptr);
        id.image_base = reinterpret_cast<std::uintptr_t>(self);

        wchar_t path_buf[MAX_PATH * 4]{};
        const DWORD len = GetModuleFileNameW(self, path_buf, static_cast<DWORD>(std::size(path_buf)));
        if (len == 0u || len >= std::size(path_buf)) {
            id.reason = "GetModuleFileNameW failed";
            return id;
        }

        std::filesystem::path exe_path(path_buf);
        id.exe_path = exe_path.string();
        // Whole-file SHA-256 is recorded for diagnostics and linker_pc identification.
        // Retail Steam BlackOps.exe varies per-user due to CEG and optional 4GB LAA patches,
        // so BlackOps verification uses PE invariants + 4 engine memory anchors instead.
        id.sha256 = Sha256File(exe_path);

        PeIdentitySnapshot pe{};
        const bool pe_parsed = CapturePeIdentity(id.image_base, pe);
        if (pe_parsed) {
            id.is_laa_enabled = (pe.characteristics & kPeCharacteristicLargeAddressAware) != 0u;
        }

        if (!id.sha256.empty() && id.sha256 == kModToolsLinkerPcSha256) {
            id.is_supported_linker = true;
            id.reason = "Verified Mod Tools linker_pc.exe";
            return id;
        }

        if (!pe_parsed) {
            id.reason = "Failed to read PE headers from current executable";
            return id;
        }

        std::string pe_reason;
        id.pe_identity_ok = VerifyPeIdentityOnly(pe, pe_reason);
        if (!id.pe_identity_ok) {
            id.reason = pe_reason;
            return id;
        }

        const EngineAnchorSnapshot anchors = CaptureEngineAnchors();
        std::string anchor_reason;
        id.anchors_ok = VerifyEngineAnchorsOnly(anchors, anchor_reason);
        id.is_supported_blackops = VerifyRetailBlackOpsIdentity(pe, anchors, id.reason);
#else
        id.reason = "Host test build";
#endif
        return id;
    }();
    return cached;
}

} // namespace se
