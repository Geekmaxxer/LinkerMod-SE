#include "se_compiler_arena.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cstring>

#include "se_core.hpp"
#include "se_executable.hpp"
#include "se_log.hpp"
#include "se_patch_guard.hpp"
#endif

namespace se::compiler_arena {
namespace {

Telemetry g_telemetry{};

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

bool IsTokenBoundary(char c) {
    return std::isspace(static_cast<unsigned char>(c)) || c == '+' || c == '-' || c == '"' || c == '\'';
}

bool ExtractCmdlineUint(std::string_view cmdline, std::string_view key, std::uint32_t& out) {
    if (cmdline.empty() || key.empty()) return false;
    for (std::size_t i = 0; i + key.size() <= cmdline.size(); ++i) {
        if (i > 0 && !IsTokenBoundary(cmdline[i - 1])) continue;
        if (!EqualsIgnoreCaseAscii(cmdline.substr(i, key.size()), key)) continue;
        std::size_t pos = i + key.size();
        if (pos < cmdline.size() && !std::isspace(static_cast<unsigned char>(cmdline[pos])) &&
            cmdline[pos] != '=' && cmdline[pos] != '"' && cmdline[pos] != '\'') {
            continue;
        }
        while (pos < cmdline.size() &&
               (std::isspace(static_cast<unsigned char>(cmdline[pos])) ||
                cmdline[pos] == '=' || cmdline[pos] == '"' || cmdline[pos] == '\'')) {
            ++pos;
        }
        std::size_t end = pos;
        while (end < cmdline.size() && std::isdigit(static_cast<unsigned char>(cmdline[end]))) {
            ++end;
        }
        if (end == pos) continue;
        std::uint32_t parsed = 0;
        const auto res = std::from_chars(cmdline.data() + pos, cmdline.data() + end, parsed, 10);
        if (res.ec == std::errc{} && res.ptr == cmdline.data() + end) {
            out = parsed;
            return true;
        }
    }
    return false;
}

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
constexpr std::uintptr_t kComInitCallSite = 0x0082CEE5u;
constexpr std::uintptr_t kHunkInitDebugMemory = 0x005CE3A0u;
constexpr std::uintptr_t kDebugArenaOwnerPtr = 0x0273DFD8u;
constexpr std::uintptr_t kZVirtualReserveAddr = 0x00645E30u;
constexpr std::uintptr_t kZVirtualCommitAddr = 0x0052F910u;
constexpr std::uintptr_t kHunkUserCreateSlot = 0x00B7E854u;
constexpr std::uintptr_t kExpectedHunkUserCreate = 0x006879A0u;
constexpr std::uintptr_t kRetailCommandLineAddr = 0x0276D0D8u;

void* __cdecl InitializeExpandedCompilerArena() {
    using OriginalFn = void*(__cdecl*)();
    using ReserveFn = void*(__cdecl*)(std::uint32_t);
    using CommitFn = void*(__cdecl*)(void*, std::uint32_t);
    using InitFn = void*(__cdecl*)(void*, std::uint32_t, int, int, int, const char*, int);

    const auto original = reinterpret_cast<OriginalFn>(kHunkInitDebugMemory);
    if (!VerifyCurrentExecutable().is_supported_blackops) {
        return original();
    }

    const Config& cfg = GetConfig();
    std::uint32_t mb = ResolveCompilerArenaMb(cfg, GetCommandLineA() ? GetCommandLineA() : "");
    const auto* retail_cmd = reinterpret_cast<const char*>(kRetailCommandLineAddr);
    if (retail_cmd && *retail_cmd) {
        std::uint32_t retail_override = 0;
        if (ExtractCmdlineUint(retail_cmd, "se_compiler_arena_mb", retail_override)) {
            mb = ClampCompilerArenaMb(retail_override);
        }
    }
    g_telemetry.configured_mb = mb;

    auto** owner = reinterpret_cast<void**>(kDebugArenaOwnerPtr);
    if (*owner != nullptr) {
        log::Warn("compiler", "debug arena owner 0x%08X already initialized (0x%08X); falling back to stock",
                  static_cast<unsigned int>(kDebugArenaOwnerPtr),
                  static_cast<unsigned int>(reinterpret_cast<std::uintptr_t>(*owner)));
        return original();
    }

    const auto initialize = *reinterpret_cast<InitFn*>(kHunkUserCreateSlot);
    if (reinterpret_cast<std::uintptr_t>(initialize) != kExpectedHunkUserCreate) {
        log::Warn("compiler", "Hunk_UserCreate slot mismatch (got 0x%08X, expected 0x%08X); falling back to stock",
                  static_cast<unsigned int>(reinterpret_cast<std::uintptr_t>(initialize)),
                  static_cast<unsigned int>(kExpectedHunkUserCreate));
        return original();
    }

    const std::uint32_t arena_bytes = mb * 1024u * 1024u;
    const auto reserve = reinterpret_cast<ReserveFn>(kZVirtualReserveAddr);
    const auto commit = reinterpret_cast<CommitFn>(kZVirtualCommitAddr);

    void* memory = reserve(arena_bytes);
    if (!memory) {
        log::Warn("compiler", "Z_VirtualReserve(%u) failed; falling back to stock 23 MiB arena", arena_bytes);
        return original();
    }
    if (!commit(memory, arena_bytes)) {
        VirtualFree(memory, 0, MEM_RELEASE);
        log::Warn("compiler", "Z_VirtualCommit(%u) failed; falling back to stock 23 MiB arena", arena_bytes);
        return original();
    }

    *owner = initialize(memory, arena_bytes, 1, 2, 0, "Hunk_InitDebugMemory", 0);
    if (*owner != memory) {
        log::Error("compiler", "Hunk_UserCreate returned unexpected owner 0x%08X (expected 0x%08X)",
                   static_cast<unsigned int>(reinterpret_cast<std::uintptr_t>(*owner)),
                   static_cast<unsigned int>(reinterpret_cast<std::uintptr_t>(memory)));
        return *owner;
    }

    const auto* bytes = static_cast<const std::uint8_t*>(*owner);
    const std::uintptr_t inner = *reinterpret_cast<const std::uintptr_t*>(bytes + 16);
    const std::uint32_t inner_cap =
        (inner == reinterpret_cast<std::uintptr_t>(memory) + 20u)
            ? *reinterpret_cast<const std::uint32_t*>(inner + 16)
            : 0u;

    if (inner_cap != arena_bytes - 20u) {
        log::Error("compiler", "arena capacity readback mismatch (inner=0x%08X cap=%u expected=%u)",
                   static_cast<unsigned int>(inner), inner_cap, arena_bytes - 20u);
    }

    g_telemetry.expanded = true;
    g_telemetry.total_bytes = arena_bytes;
    g_telemetry.inner_capacity_bytes = inner_cap;
    g_telemetry.owner_ptr = reinterpret_cast<std::uintptr_t>(memory);

    log::Info("compiler", "arena_bytes=%u inner_capacity_bytes=%u configured_mb=%u owner=0x%08X phase=Com_Init",
              arena_bytes, inner_cap, mb, static_cast<unsigned int>(g_telemetry.owner_ptr));
    return *owner;
}
#endif

} // namespace

std::uint32_t ClampCompilerArenaMb(std::uint32_t mb) {
    return std::clamp<std::uint32_t>(mb, kMinArenaMb, kMaxArenaMb);
}

std::uint32_t ResolveCompilerArenaMb(const Config& cfg, std::string_view cmdline) {
    std::uint32_t mb = ClampCompilerArenaMb(cfg.debug_arena_mb);
    std::uint32_t cli_mb = 0;
    if (ExtractCmdlineUint(cmdline, "se_compiler_arena_mb", cli_mb)) {
        mb = ClampCompilerArenaMb(cli_mb);
    }
    return mb;
}

Telemetry GetTelemetry() {
    return g_telemetry;
}

#if defined(_WIN32) && !defined(LMSE_HOST_TEST)
bool Install(const Config& cfg) {
    if (g_telemetry.hook_installed) return true;

    const auto& exe = VerifyCurrentExecutable();
    if (!exe.is_supported_blackops || exe.image_base != kRetailBlackOpsImageBase) {
        log::Warn("compiler", "skipping compiler arena hook: executable not pinned retail BlackOps.exe");
        return false;
    }

    static constexpr std::uint8_t kExpectedCall[5] = {0xE8, 0xB6, 0x14, 0xDA, 0xFF};
    static constexpr std::uint8_t kExpectedInit[64] = {
        0x56, 0x68, 0x30, 0xE6, 0xA0, 0x00, 0x68, 0x00, 0x00, 0x70, 0x01, 0xE8, 0x80, 0x7A, 0x07, 0x00,
        0x8B, 0xF0, 0x68, 0x00, 0x00, 0x70, 0x01, 0x56, 0xE8, 0x53, 0x15, 0xF6, 0xFF, 0x6A, 0x00, 0x68,
        0x30, 0xE6, 0xA0, 0x00, 0x6A, 0x00, 0x6A, 0x02, 0x6A, 0x01, 0x68, 0x00, 0x00, 0x70, 0x01, 0x56,
        0xFF, 0x15, 0x54, 0xE8, 0xB7, 0x00, 0x83, 0xC4, 0x2C, 0xA3, 0xD8, 0xDF, 0x73, 0x02, 0x5E, 0xC3};

    if (!VerifyMemoryBytes(reinterpret_cast<const void*>(kHunkInitDebugMemory), kExpectedInit, sizeof(kExpectedInit))) {
        log::Warn("compiler", "Hunk_InitDebugMemory signature mismatch at 0x%08X; failing closed",
                  static_cast<unsigned int>(kHunkInitDebugMemory));
        return false;
    }

    if (!GlobalPatchGuard().VerifyAndPatchCall("compiler_arena_com_init", kComInitCallSite,
                                               kExpectedCall, sizeof(kExpectedCall),
                                               reinterpret_cast<const void*>(&InitializeExpandedCompilerArena))) {
        log::Warn("compiler", "Com_Init callsite signature mismatch at 0x%08X; failing closed",
                  static_cast<unsigned int>(kComInitCallSite));
        return false;
    }

    g_telemetry.hook_installed = true;
    g_telemetry.configured_mb = ResolveCompilerArenaMb(cfg, GetCommandLineA() ? GetCommandLineA() : "");
    log::Info("compiler", "compiler debug arena hook installed callsite=0x%08X target_mb=%u",
              static_cast<unsigned int>(kComInitCallSite), g_telemetry.configured_mb);
    return true;
}

void Shutdown() {
    // The engine retains and frees its own virtual arena; PatchGuard handles callsite cleanup on unload.
    g_telemetry.hook_installed = false;
}
#endif

} // namespace se::compiler_arena
