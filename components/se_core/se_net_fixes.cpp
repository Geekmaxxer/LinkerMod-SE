#include "se_net_fixes.hpp"
#include "se_executable.hpp"
#include "se_log.hpp"
#include "se_patch_guard.hpp"

#include <atomic>
#include <cstdint>

namespace se::net {
namespace {

using ParseSnapshotFn = void*(__cdecl*)(int local_client_num, void* msg);
using MsgDiscardFn = void*(__cdecl*)(void* msg);

constexpr std::uintptr_t kParseSnapshotCallSite = 0x005589AFu;
constexpr std::uintptr_t kParseSnapshotAddr = 0x00885280u;
constexpr std::uintptr_t kMsgDiscardAddr = 0x006476E0u;
constexpr std::uintptr_t kSetConnStateAddr = 0x00489EF0u;
constexpr std::uintptr_t kClientUiActivesConnStateBase = 0x02910164u;
constexpr std::uintptr_t kClientUiActivesStride = 16u;
constexpr int kConnStatePrimed = 9; // CA_PRIMED

std::atomic<bool> g_installed{false};

void* __cdecl ParseSnapshotGuarded(int local_client_num, void* msg) {
    // Retail T5 bug on maps with breakable glass (Five, Ascension, CotD, Moon):
    // during map_restart, SV_SpawnServer sets clientUIActives[0].connectionState
    // to CA_CONNECTED (6) and frees GlassCl while pre-restart svc_snapshot packets
    // arrive on loopback. Skipping GlassCl leaves sentinel 0x75CA (0xCA=202) unread
    // -> CL_ParseServerMessage: Illegible server message 202.
    if (local_client_num >= 0 && local_client_num < 4 && msg) {
        const auto connstate = *reinterpret_cast<const int*>(
            kClientUiActivesConnStateBase +
            static_cast<std::uintptr_t>(local_client_num) * kClientUiActivesStride);
        if (connstate < kConnStatePrimed) {
            log::Info("net", "discarded pre-primed snapshot client=%d connstate=%d",
                      local_client_num, connstate);
            return reinterpret_cast<MsgDiscardFn>(kMsgDiscardAddr)(msg);
        }
    }
    return reinterpret_cast<ParseSnapshotFn>(kParseSnapshotAddr)(local_client_num, msg);
}

} // namespace

bool InstallSnapshotGuard() {
    if (g_installed.load(std::memory_order_acquire)) return true;
    if (!VerifyCurrentExecutable().is_supported_blackops) {
        log::Warn("net", "skipping CL_ParseSnapshot guard: executable not verified retail BlackOps.exe");
        return false;
    }

    static constexpr std::uint8_t kCallBytes[] = {
        0xE8u, 0xCCu, 0xC8u, 0x32u, 0x00u, 0x83u, 0xC4u, 0x08u
    };
    static constexpr std::uint8_t kSnapBytes[] = {
        0x51u, 0x53u, 0x55u, 0x8Bu, 0x6Cu, 0x24u, 0x14u, 0x68u
    };
    static constexpr std::uint8_t kDiscardBytes[] = {
        0x8Bu, 0x44u, 0x24u, 0x04u, 0x8Bu, 0x48u, 0x1Cu, 0xC7u,
        0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x89u, 0x48u, 0x14u
    };
    static constexpr std::uint8_t kStateBytes[] = {
        0x8Bu, 0x44u, 0x24u, 0x04u, 0x8Bu, 0x4Cu, 0x24u, 0x08u,
        0x8Bu, 0xD0u, 0xC1u, 0xE2u, 0x04u, 0x89u, 0x8Au, 0x64u, 0x01u, 0x91u, 0x02u
    };

    if (!VerifyMemoryBytes(reinterpret_cast<const void*>(kParseSnapshotAddr), kSnapBytes, sizeof(kSnapBytes)) ||
        !VerifyMemoryBytes(reinterpret_cast<const void*>(kMsgDiscardAddr), kDiscardBytes, sizeof(kDiscardBytes)) ||
        !VerifyMemoryBytes(reinterpret_cast<const void*>(kSetConnStateAddr), kStateBytes, sizeof(kStateBytes))) {
        log::Error("net", "CL_ParseSnapshot dependency signature mismatch (fail-closed)");
        return false;
    }

    if (!GlobalPatchGuard().VerifyAndPatchCall(
            "CL_ParseSnapshot_GlassGuard",
            kParseSnapshotCallSite,
            kCallBytes,
            sizeof(kCallBytes),
            reinterpret_cast<const void*>(&ParseSnapshotGuarded))) {
        return false;
    }

    g_installed.store(true, std::memory_order_release);
    log::Info("net", "pre-primed snapshot guard installed callsite=0x005589AF target=0x00885280");
    return true;
}

bool IsSnapshotGuardInstalled() {
    return g_installed.load(std::memory_order_acquire);
}

} // namespace se::net
