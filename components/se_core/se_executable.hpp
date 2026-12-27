#pragma once

#include <cstdint>
#include <string>

namespace se {

inline constexpr const char* kRetailBlackOpsSha256 =
    "197e442b0505338399676cc6b38e14be031a4692867da6e00cda07c47f3e2f43";
inline constexpr std::uintptr_t kRetailBlackOpsImageBase = 0x00400000u;
inline constexpr const char* kModToolsLinkerPcSha256 =
    "5fcb89d7996a00ffe6e95ec4dd7172a65725113b425965d371f62270defebe0a";

// Retail Steam BlackOps.exe (non-German) invariant PE header fields.
// Both LAA-enabled (characteristics & 0x0020) and stock non-LAA binaries are supported,
// as well as per-account Steam CEG stub variations.
inline constexpr std::uint16_t kRetailBlackOpsMachine = 0x014Cu;
inline constexpr std::uint16_t kPeCharacteristicLargeAddressAware = 0x0020u;
inline constexpr std::uint32_t kRetailBlackOpsTimeDateStamp = 0x4E601011u;
inline constexpr std::uint32_t kRetailBlackOpsEntryPointRva = 0x0056DA57u;
inline constexpr std::uint32_t kRetailBlackOpsSizeOfImage = 0x04277000u;

// Retail Steam BlackOps.exe invariant runtime memory anchor addresses.
inline constexpr std::uintptr_t kAnchorComInitArenaAddr = 0x0082CEE5u;
inline constexpr std::uintptr_t kAnchorDbInitEntryPoolAddr = 0x007A28E1u;
inline constexpr std::uintptr_t kAnchorClParseSnapshotAddr = 0x005589AFu;
inline constexpr std::uintptr_t kAnchorPoolSizesAddr = 0x00B73EF8u;
inline constexpr std::uintptr_t kRetailPdbPathAddr = 0x00B61694u;

inline constexpr const char* kGermanRetailPdbPath =
    "C:\\projects_pc\\cod\\codsrc\\src\\obj\\t5\\CoDSteam_CEG_German_bin\\BlackOps.pdb";

struct PeIdentitySnapshot {
    std::uint16_t machine = 0;
    std::uint16_t characteristics = 0;
    std::uint32_t time_date_stamp = 0;
    std::uint32_t entry_point_rva = 0;
    std::uint32_t size_of_image = 0;
    std::uintptr_t image_base = 0;
    bool is_german_binary = false;
};

struct EngineAnchorSnapshot {
    std::uint8_t com_init_arena[5]{};
    std::uint8_t db_init_entry_pool[9]{};
    std::uint8_t cl_parse_snapshot[8]{};
    std::uint32_t pool_sizes_0_to_7[8]{};
    bool readable = false;
};

struct ExecutableIdentity {
    bool is_supported_blackops = false;
    bool is_supported_linker = false;
    bool is_laa_enabled = false;
    bool pe_identity_ok = false;
    bool anchors_ok = false;
    std::uintptr_t image_base = 0;
    std::string sha256;
    std::string exe_path;
    std::string reason;
};

// Pure host-testable verifier for retail Steam BlackOps.exe (CEG + LAA agnostic).
bool VerifyRetailBlackOpsIdentity(const PeIdentitySnapshot& pe,
                                  const EngineAnchorSnapshot& anchors,
                                  std::string& out_reason);

const ExecutableIdentity& VerifyCurrentExecutable();

} // namespace se
