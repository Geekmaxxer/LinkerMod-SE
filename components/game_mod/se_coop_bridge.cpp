#include "stdafx.h"
#include "se_coop_bridge.hpp"
#include "se_events.hpp"
#include "se_netvars_bridge.hpp"
#include "se_plugin_bridge.hpp"
#include "se_script_vm.hpp"
#include "se_stdlib_bridge.hpp"

#include "../se_core/se_event_registry.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_net_chunked.hpp"
#include "../se_core/se_overlay_state.hpp"
#include "../se_core/se_patch_guard.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

extern "C" volatile std::uint32_t g_seHudHealthHiddenFlag;

namespace {

// =========================================================================
// Verified Retail BlackOps.exe (0x00400000) Constants
// =========================================================================

constexpr std::uintptr_t kSvAllocClientsAddr = 0x00598FA0u;
constexpr std::uintptr_t kSvsClientsPtrAddr = 0x0286D01Cu;
constexpr std::uintptr_t kClAddReliableCmdAddr = 0x00669270u;
constexpr std::uintptr_t kClcReliableSeqAddr = 0x028D9F20u;
constexpr std::uintptr_t kClcReliableAckAddr = 0x028D9F24u;
constexpr int kRetailMaxClientsCeiling = 4;
constexpr int kClientStateConnected = 2; // CS_CONNECTED = 2, CS_PRIMED = 3, CS_ACTIVE = 4

// Outbound chunk pacing protects BO1's reliable command ring buffer & CL_WritePacket's 2048-byte buffer
constexpr std::size_t kImmediateChunkBurst = 8u;
constexpr std::size_t kMaxChunksPerTick = 8u;
constexpr int kMaxClientChunksInFlight = 2;
constexpr std::size_t kMaxQueuedChunks = 1024u;
constexpr std::uint64_t kEvictCheckIntervalMs = 1000u;

const std::vector<std::string> kImageExts = {".png", ".jpg", ".jpeg", ".dds", ".bmp", ".tga"};

struct OutboundChunk {
    int targetClientNum = -1;
    std::string wireCmd;
};

se::PatchGuard g_coopPatchGuard;
bool g_coopHooksInstalled = false;
bool g_clientReliableAckVerified = false;
dvar_s* g_seMaxClientsOverrideDvar = nullptr;
std::atomic<int> g_lastRefusedOverride{0};

int ReadClientReliableInFlight() {
    if (!g_clientReliableAckVerified) {
        return 0;
    }
    const int seq = *reinterpret_cast<const volatile int*>(kClcReliableSeqAddr);
    const int ack = *reinterpret_cast<const volatile int*>(kClcReliableAckAddr);
    const int diff = seq - ack;
    return (diff > 0) ? diff : 0;
}

void* g_svAllocClientsOrig = nullptr;

se::net::ChunkReassembler g_serverReassembler;
se::net::ChunkReassembler g_clientReassembler;
std::atomic<std::uint32_t> g_nextServerMsgId{1u};
std::atomic<std::uint32_t> g_nextClientMsgId{1u};

std::mutex g_outboundServerMutex;
std::deque<OutboundChunk> g_outboundServerQueue;
std::atomic<std::size_t> g_outboundServerPending{0u};
std::size_t g_serverChunksSentThisTick = 0u;

std::mutex g_outboundClientMutex;
std::deque<std::string> g_outboundClientQueue;
std::atomic<std::size_t> g_outboundClientPending{0u};

std::atomic<std::uint64_t> g_lastEvictMs{0u};
std::atomic<std::uint64_t> g_lastClientEvictMs{0u};
std::atomic<int> g_serverNetDepth{0};
std::atomic<int> g_clientNetDepth{0};
constexpr int kMaxNetRecursionDepth = 4;

std::atomic<SE_CoopUiCreateWindowFn> g_uiCreateWindowFn{nullptr};
std::atomic<SE_CoopUiSetVisibleFn> g_uiSetVisibleFn{nullptr};

std::mutex g_nameCacheMutex;
std::array<std::array<char, 64>, kRetailMaxClientsCeiling> g_clientNameCache{};

std::uint64_t NowMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

void RefreshHealthHiddenFlag() {
    const std::uint32_t mask = se::overlay::GetHiddenHudMask();
    g_seHudHealthHiddenFlag = ((mask & se::overlay::kHudHealth) != 0u) ? 1u : 0u;
}

bool IsServerRunning() {
    return (com_sv_running != nullptr && com_sv_running->current.enabled);
}

bool IsClientInGame() {
    return (cl_ingame != nullptr && cl_ingame->current.enabled);
}

void EnsureMaxClientsOverrideDvar() {
    if (g_seMaxClientsOverrideDvar) return;
    // Register lazily only after Com_Init/Dvar_Init (never inside DllMain!)
    if (!Dvar_FindVar("mapname") && !Dvar_FindVar("com_maxclients")) return;
    g_seMaxClientsOverrideDvar = Dvar_RegisterInt(
        "se_maxclients_override",
        0,
        0,
        18,
        DVAR_NOFLAG,
        "Opt-in max clients override (0=stock, 1..4 valid; >4 refused due to fixed 4-element serverStatic_t .bss arrays)");
}

void CheckAndWarnInvalidMaxClientsOverride() {
    EnsureMaxClientsOverrideDvar();
    if (!g_seMaxClientsOverrideDvar) return;
    const int ov = g_seMaxClientsOverrideDvar->current.integer;
    if (ov > kRetailMaxClientsCeiling) {
        if (g_lastRefusedOverride.exchange(ov, std::memory_order_acq_rel) != ov) {
            se::log::Warn("coop",
                "se_maxclients_override=%d refused: retail BlackOps.exe serverStatic_t embeds fixed 4-element .bss arrays "
                "(0x0286D068[4], 0x0286D078[4], 0x0286D088[4], 0x028890CC[4]); safe bound is 1..4",
                ov);
        }
    } else if (ov <= kRetailMaxClientsCeiling && g_lastRefusedOverride.load(std::memory_order_acquire) != 0) {
        g_lastRefusedOverride.store(0, std::memory_order_release);
    }
}

extern "C" int __cdecl SE_SanitizeAllocMaxClients(int requested) {
    EnsureMaxClientsOverrideDvar();
    int effective = requested;
    if (g_seMaxClientsOverrideDvar) {
        const int ov = g_seMaxClientsOverrideDvar->current.integer;
        if (ov > kRetailMaxClientsCeiling) {
            se::log::Warn("coop",
                "se_maxclients_override=%d refused in SV_AllocClients: retail serverStatic_t fixed 4-element .bss arrays "
                "(0x0286D068[4], 0x0286D078[4], 0x0286D088[4], 0x028890CC[4]) would overflow; keeping requested=%d (max 4)",
                ov, requested);
        } else if (ov >= 1 && ov <= requested && ov <= kRetailMaxClientsCeiling) {
            effective = ov;
        }
    }
    if (effective > kRetailMaxClientsCeiling) {
        se::log::Warn("coop",
            "SV_AllocClients requested=%d exceeds retail MAX_CLIENTS=4 fixed .bss layout; clamping to 4",
            effective);
        effective = kRetailMaxClientsCeiling;
    } else if (effective < 1) {
        effective = 1;
    }
    return effective;
}

#if defined(_M_IX86)
// Verified entry of SV_AllocClients (0x00598FA0):
//   53                   push ebx
//   56                   push esi
//   8B 74 24 14          mov esi, [esp+14h]  ; entry [esp+0Ch] = a3 (maxClients)
//   8B DE                mov ebx, esi
//   69 DB C0 06 04 00    imul ebx, ebx, 406C0h
//   57 8B ...
// Naked trampoline preserves all registers/flags and sanitizes entry [esp+0Ch] cleanly.
void __declspec(naked) hk_SV_AllocClients() {
    __asm {
        pushfd
        pushad
        mov eax, [esp + 0x30]
        push eax
        call SE_SanitizeAllocMaxClients
        add esp, 4
        mov [esp + 0x30], eax
        popad
        popfd
        jmp dword ptr [g_svAllocClientsOrig]
    }
}
#endif

// =========================================================================
// Safe Retail Session Queries (1..4 bounded)
// =========================================================================

int QueryMaxClients() {
    CheckAndWarnInvalidMaxClientsOverride();
    int val = kRetailMaxClientsCeiling;
    if (com_maxclients != nullptr && com_maxclients->current.integer >= 1) {
        val = com_maxclients->current.integer;
    }
    if (val < 1) val = 1;
    if (val > kRetailMaxClientsCeiling) val = kRetailMaxClientsCeiling;
    return val;
}

int QueryClientCount() {
    const int maxC = QueryMaxClients();
    if (IsServerRunning()) {
        int count = 0;
        const auto* svsClients = *reinterpret_cast<const client_t* const*>(kSvsClientsPtrAddr);
        if (svsClients != nullptr) {
            for (int i = 0; i < maxC; ++i) {
                if (svsClients[i].header.state >= kClientStateConnected) {
                    ++count;
                }
            }
            if (count > 0) return count;
        }
        for (int i = 0; i < maxC; ++i) {
            if (g_entities[i].client != nullptr) {
                ++count;
            }
        }
        return count;
    }
    return IsClientInGame() ? 1 : 0;
}

int QueryClientPing(int clientNum) {
    const int maxC = QueryMaxClients();
    if (clientNum < 0 || clientNum >= maxC) return -1;
    if (!IsServerRunning()) {
        return (clientNum == 0 && IsClientInGame()) ? 0 : -1;
    }
    if (g_entities[clientNum].client != nullptr) {
        const int ping = g_entities[clientNum].client->sess.cs.score.ping;
        return (ping >= 0) ? ping : 0;
    }
    const auto* svsClients = *reinterpret_cast<const client_t* const*>(kSvsClientsPtrAddr);
    if (svsClients != nullptr && svsClients[clientNum].header.state >= kClientStateConnected) {
        return 0;
    }
    return -1;
}

const char* QueryClientNameStable(int clientNum) {
    const int maxC = QueryMaxClients();
    if (clientNum < 0 || clientNum >= maxC) return "";

    char tmp[64]{};
    if (IsServerRunning()) {
        const auto* svsClients = *reinterpret_cast<const client_t* const*>(kSvsClientsPtrAddr);
        if (svsClients != nullptr &&
            svsClients[clientNum].header.state >= kClientStateConnected &&
            svsClients[clientNum].name[0] != '\0') {
            std::strncpy(tmp, svsClients[clientNum].name, sizeof(svsClients[clientNum].name));
            tmp[sizeof(svsClients[clientNum].name)] = '\0';
        } else if (g_entities[clientNum].client != nullptr &&
                   g_entities[clientNum].client->sess.cs.name[0] != '\0') {
            std::strncpy(tmp, g_entities[clientNum].client->sess.cs.name,
                         sizeof(g_entities[clientNum].client->sess.cs.name));
            tmp[sizeof(g_entities[clientNum].client->sess.cs.name)] = '\0';
        }
    }

    if (tmp[0] == '\0' && clientNum == 0) {
        if (const dvar_s* nameVar = Dvar_FindVar("name")) {
            if (nameVar->type == DVAR_TYPE_STRING && nameVar->current.string && nameVar->current.string[0] != '\0') {
                std::strncpy(tmp, nameVar->current.string, sizeof(tmp) - 1u);
                tmp[sizeof(tmp) - 1u] = '\0';
            }
        }
    }

    std::lock_guard<std::mutex> lock(g_nameCacheMutex);
    auto& slot = g_clientNameCache[static_cast<std::size_t>(clientNum)];
    std::memcpy(slot.data(), tmp, slot.size());
    slot[slot.size() - 1u] = '\0';
    return slot.data();
}

int QueryIsHost(int clientNum) {
    return (IsServerRunning() && clientNum == 0) ? 1 : 0;
}

// =========================================================================
// Chunked NetBus Transport & Pacing
// =========================================================================

std::uint32_t AllocNextMsgId(std::atomic<std::uint32_t>& counter) {
    std::uint32_t id = counter.fetch_add(1u, std::memory_order_relaxed);
    if (id == 0u) {
        id = counter.fetch_add(1u, std::memory_order_relaxed);
    }
    return id;
}

bool SendLargeToClientInternal(int clientNum, const char* channel, const char* payload) {
    if (!channel || !payload) return false;
    if (clientNum != -1) {
        if (clientNum < 0 || clientNum >= QueryMaxClients()) return false;
    }

    std::vector<std::string> cmds;
    const std::uint32_t msgId = AllocNextMsgId(g_nextServerMsgId);
    if (!se::net::FragmentPayload(msgId, channel, payload, cmds)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_outboundServerMutex);
    if (g_outboundServerQueue.size() + cmds.size() > kMaxQueuedChunks) {
        se::log::Warn("coop", "server outbound chunk queue full; dropping msgId=%u ch=%s", msgId, channel);
        return false;
    }

    // Enforce strict per-server-tick reliable command pacing so rapid bursts of
    // small or large messages never overflow svs.clients[i].reliableCommands[128].
    const bool hadPending = !g_outboundServerQueue.empty();
    for (auto& cmd : cmds) {
        if (!hadPending && g_serverChunksSentThisTick < kImmediateChunkBurst) {
            se::vm::SV_GameSendServerCommand(clientNum, 1 /* SV_CMD_RELIABLE */, cmd.c_str());
            ++g_serverChunksSentThisTick;
        } else {
            g_outboundServerQueue.push_back(OutboundChunk{clientNum, std::move(cmd)});
        }
    }
    g_outboundServerPending.store(g_outboundServerQueue.size(), std::memory_order_release);
    return true;
}

bool SendLargeToServerInternal(const char* channel, const char* payload) {
    if (!channel || !payload) return false;

    std::vector<std::string> cmds;
    const std::uint32_t msgId = AllocNextMsgId(g_nextClientMsgId);
    if (!se::net::FragmentPayload(msgId, channel, payload, cmds)) {
        return false;
    }

    // Always enqueue and let SE_CoopTickClient() (on the client main thread in
    // CL_FinishMove right before CL_WritePacket) call CL_AddReliableCommand under
    // the closed-loop ACK window. This guarantees zero data races on
    // clc.reliableSequence / clc.reliableCommands[] across server/client threads.
    std::lock_guard<std::mutex> lock(g_outboundClientMutex);
    if (g_outboundClientQueue.size() + cmds.size() > kMaxQueuedChunks) {
        se::log::Warn("coop", "client outbound chunk queue full; dropping msgId=%u ch=%s", msgId, channel);
        return false;
    }

    for (auto& cmd : cmds) {
        g_outboundClientQueue.push_back(std::move(cmd));
    }
    g_outboundClientPending.store(g_outboundClientQueue.size(), std::memory_order_release);
    return true;
}

bool SendTargetedControlToClient(int clientNum, const char* channel, const std::string& payload) {
    std::string singleCmd;
    if (se::net::BuildWireCommand(channel, payload, singleCmd, 440u)) {
        se::vm::SV_GameSendServerCommand(clientNum, 1 /* SV_CMD_RELIABLE */, singleCmd.c_str());
        return true;
    }
    return SendLargeToClientInternal(clientNum, channel, payload.c_str());
}

// =========================================================================
// Local Application of Per-Client Graphics / UI Commands
// =========================================================================

bool ApplyRemoteGfxCmdLocal(const se::net::RemoteGfxCmd& cmd) {
    switch (cmd.op) {
    case se::net::RemoteGfxOp::OverlayRect:
        return se::overlay::UpsertRect(cmd.id, cmd.x, cmd.y, cmd.w, cmd.h, cmd.color, cmd.zOrder);
    case se::net::RemoteGfxOp::OverlayText: {
        se::overlay::TextAlign align = se::overlay::TextAlign::Left;
        if (cmd.align == 1) align = se::overlay::TextAlign::Center;
        else if (cmd.align == 2) align = se::overlay::TextAlign::Right;
        return se::overlay::UpsertText(cmd.id, cmd.text, cmd.x, cmd.y, cmd.fontScale, cmd.color, align, cmd.zOrder);
    }
    case se::net::RemoteGfxOp::OverlayBar:
        return se::overlay::UpsertBar(cmd.id, cmd.x, cmd.y, cmd.w, cmd.h, cmd.progress,
                                      cmd.color, cmd.bgColor, cmd.zOrder);
    case se::net::RemoteGfxOp::OverlayImage: {
        SE_EnsureSandboxRootConfigured();
        std::filesystem::path absPath;
        if (!se::sfs::GlobalFs().ResolveReadableAsset(cmd.text, kImageExts, absPath)) {
            return false;
        }
        return se::overlay::UpsertImage(cmd.id, absPath, cmd.x, cmd.y, cmd.w, cmd.h, cmd.color[3], cmd.zOrder);
    }
    case se::net::RemoteGfxOp::OverlayRemove:
        return se::overlay::RemoveOverlay(cmd.id);
    case se::net::RemoteGfxOp::OverlayClear:
        se::overlay::ClearOverlays();
        return true;
    case se::net::RemoteGfxOp::ShaderEnabled:
        return se::overlay::SetPostShaderEnabled(cmd.id, cmd.flag);
    case se::net::RemoteGfxOp::ShaderParam:
        return se::overlay::SetPostShaderParam(cmd.id, cmd.slot, cmd.color[0], cmd.color[1], cmd.color[2], cmd.color[3]);
    case se::net::RemoteGfxOp::StockHudHidden: {
        const bool ok = se::overlay::SetStockHudHidden(cmd.id, cmd.flag);
        RefreshHealthHiddenFlag();
        return ok;
    }
    }
    return false;
}

bool ApplyRemoteUiCmdLocal(const se::net::RemoteUiCmd& cmd) {
    switch (cmd.op) {
    case se::net::RemoteUiOp::CreateWindow: {
        const auto fn = g_uiCreateWindowFn.load(std::memory_order_acquire);
        if (!fn) {
            se::log::Warn("coop", "SE_UI_CreateWindow('%s') dropped: Wave 8 UI handler not bound", cmd.id.c_str());
            return false;
        }
        return fn(cmd.id.c_str(), cmd.title.c_str(), cmd.x, cmd.y, cmd.w, cmd.h, cmd.flags);
    }
    case se::net::RemoteUiOp::SetVisible: {
        const auto fn = g_uiSetVisibleFn.load(std::memory_order_acquire);
        if (!fn) {
            se::log::Warn("coop", "SE_UI_SetVisible('%s') dropped: Wave 8 UI handler not bound", cmd.id.c_str());
            return false;
        }
        return fn(cmd.id.c_str(), cmd.visible);
    }
    }
    return false;
}

bool DispatchOrApplyGfxForClient(int clientNum, const se::net::RemoteGfxCmd& cmd) {
    if (clientNum < 0 || clientNum >= QueryMaxClients()) return false;
    if (clientNum == 0) {
        return ApplyRemoteGfxCmdLocal(cmd);
    }
    const std::string encoded = se::net::EncodeRemoteGfxCmd(cmd);
    return SendTargetedControlToClient(clientNum, se::net::kGfxChannel, encoded);
}

bool DispatchOrApplyUiForClient(int clientNum, const se::net::RemoteUiCmd& cmd) {
    if (clientNum < 0 || clientNum >= QueryMaxClients()) return false;
    if (clientNum == 0) {
        return ApplyRemoteUiCmdLocal(cmd);
    }
    const std::string encoded = se::net::EncodeRemoteUiCmd(cmd);
    return SendTargetedControlToClient(clientNum, se::net::kUiChannel, encoded);
}

// =========================================================================
// Reassembled Message Dispatchers (Server & Client)
// =========================================================================

void DispatchReassembledClientToServer(int clientNum, const se::net::ReassembledMessage& msg) {
    if (SE_NetVarsHandleServerCmd(clientNum, msg.channel.c_str(), msg.payload.c_str())) {
        return;
    }
    SE_PluginDispatchNetMessage(0, clientNum, msg.channel.c_str(), msg.payload.c_str());

    if (!se::events::HasListeners(se::events::EventType::ClientMessage) ||
        !se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        return;
    }
    if (clientNum < 0 || clientNum >= MAX_GENTITIES) return;

    if (g_serverNetDepth.fetch_add(1, std::memory_order_acq_rel) >= kMaxNetRecursionDepth) {
        g_serverNetDepth.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }

    gentity_s* playerEnt = &g_entities[clientNum];
    const auto listeners = se::events::SnapshotListeners(se::events::EventType::ClientMessage, msg.channel);
    std::vector<se::vm::SavedValue> args;
    args.reserve(3u);
    args.push_back(se::vm::MakeEntityValue(playerEnt, SCRIPTINSTANCE_SERVER));
    args.push_back(se::vm::MakeStringValue(msg.channel.c_str()));
    args.push_back(se::vm::MakeStringValue(msg.payload.c_str()));
    for (const auto& l : listeners) {
        if (l.inst != SCRIPTINSTANCE_SERVER) continue;
        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, l.func_handle, args, ret);
        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
    }
    se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);

    g_serverNetDepth.fetch_sub(1, std::memory_order_acq_rel);
}

void DispatchReassembledServerToClient(const se::net::ReassembledMessage& msg) {
    if (SE_NetVarsHandleClientCmd(msg.channel.c_str(), msg.payload.c_str())) {
        return;
    }
    if (_stricmp(msg.channel.c_str(), se::net::kGfxChannel) == 0) {
        se::net::RemoteGfxCmd cmd{};
        if (se::net::DecodeRemoteGfxCmd(msg.payload, cmd)) {
            ApplyRemoteGfxCmdLocal(cmd);
        }
        return;
    }
    if (_stricmp(msg.channel.c_str(), se::net::kUiChannel) == 0) {
        se::net::RemoteUiCmd cmd{};
        if (se::net::DecodeRemoteUiCmd(msg.payload, cmd)) {
            ApplyRemoteUiCmdLocal(cmd);
        }
        return;
    }

    SE_PluginDispatchNetMessage(1, 0, msg.channel.c_str(), msg.payload.c_str());

    if (!se::events::HasListeners(se::events::EventType::ServerMessage) ||
        !se::vm::IsVmActive(SCRIPTINSTANCE_CLIENT)) {
        return;
    }

    if (g_clientNetDepth.fetch_add(1, std::memory_order_acq_rel) >= kMaxNetRecursionDepth) {
        g_clientNetDepth.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }

    const auto listeners = se::events::SnapshotListeners(se::events::EventType::ServerMessage, msg.channel);
    std::vector<se::vm::SavedValue> args;
    args.reserve(2u);
    args.push_back(se::vm::MakeStringValue(msg.channel.c_str()));
    args.push_back(se::vm::MakeStringValue(msg.payload.c_str()));
    for (const auto& l : listeners) {
        if (l.inst != SCRIPTINSTANCE_CLIENT) continue;
        se::vm::SavedValue ret{};
        se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_CLIENT, l.func_handle, args, ret);
        se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_CLIENT);
    }
    se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_CLIENT);

    g_clientNetDepth.fetch_sub(1, std::memory_order_acq_rel);
}

// =========================================================================
// VM Parameter Reading Helpers
// =========================================================================

int SafeFloatToInt(float v, int fallback = 0, int minVal = INT_MIN, int maxVal = INT_MAX) {
    if (!std::isfinite(v)) return fallback;
    const double d = static_cast<double>(v);
    if (d <= static_cast<double>(minVal)) return minVal;
    if (d >= static_cast<double>(maxVal)) return maxVal;
    return static_cast<int>(d);
}

bool IsStringType(int t) {
    return t == se::vm::kVarString || t == se::vm::kVarIString;
}

bool TryGetStringParam(scriptInstance_t inst, unsigned int idx, const char*& outStr) {
    outStr = nullptr;
    if (se::vm::GetNumParam(inst) <= idx) return false;
    if (!IsStringType(se::vm::GetType(idx, inst))) return false;
    outStr = se::vm::GetString(idx, inst);
    return outStr != nullptr;
}

bool IsEntityInUse(int entnum) {
    if (entnum < 0 || entnum >= MAX_GENTITIES) return false;
    return reinterpret_cast<const std::uint8_t*>(&g_entities[entnum])[0xDDu] != 0u;
}

float ReadNumArg(scriptInstance_t inst, unsigned int idx, float defVal) {
    if (se::vm::GetNumParam(inst) <= idx) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarFloat) {
        const float f = se::vm::GetFloat(idx, inst);
        return std::isfinite(f) ? f : defVal;
    }
    if (t == se::vm::kVarInteger) return static_cast<float>(se::vm::GetInt(idx, inst));
    return defVal;
}

int ReadIntArg(scriptInstance_t inst, unsigned int idx, int defVal) {
    if (se::vm::GetNumParam(inst) <= idx) return defVal;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(idx, inst);
    if (t == se::vm::kVarFloat) return SafeFloatToInt(se::vm::GetFloat(idx, inst), defVal);
    return defVal;
}

void ReadColorVecAndAlpha(scriptInstance_t inst, unsigned int vecIdx, unsigned int alphaIdx, float outRgba[4]) {
    outRgba[0] = outRgba[1] = outRgba[2] = 1.0f;
    outRgba[3] = 1.0f;
    if (se::vm::GetNumParam(inst) > vecIdx && se::vm::GetType(vecIdx, inst) == se::vm::kVarVector) {
        float tmp[3]{};
        se::vm::GetVector(vecIdx, tmp, inst);
        if (std::isfinite(tmp[0]) && std::isfinite(tmp[1]) && std::isfinite(tmp[2])) {
            outRgba[0] = tmp[0];
            outRgba[1] = tmp[1];
            outRgba[2] = tmp[2];
        }
    }
    outRgba[3] = ReadNumArg(inst, alphaIdx, 1.0f);
}

int ReadClientNumArg(scriptInstance_t inst, unsigned int idx, bool allowDefaultZero = false) {
    if (se::vm::GetNumParam(inst) <= idx) {
        return allowDefaultZero ? 0 : -1;
    }
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) {
        return se::vm::GetInt(idx, inst);
    }
    if (t == se::vm::kVarPointer && inst == SCRIPTINSTANCE_SERVER) {
        const unsigned int objId = se::vm::GetObject(idx, inst);
        if (objId != 0u && se::vm::GetObjectType(inst, objId) == se::vm::kObjTypeEntity) {
            const scr_entref_t ref = se::vm::GetEntityRef(idx, inst);
            if (ref.classnum == 0u && ref.entnum < MAX_GENTITIES &&
                IsEntityInUse(static_cast<int>(ref.entnum)) &&
                g_entities[ref.entnum].client != nullptr) {
                return static_cast<int>(ref.entnum);
            }
        }
    }
    return -1;
}

bool ValidatePlayerEntRef(scr_entref_t entref, int& outClientNum) {
    if (entref.classnum != 0u) return false;
    const int cnum = static_cast<int>(entref.entnum);
    if (cnum < 0 || cnum >= QueryMaxClients()) return false;
    if (!IsEntityInUse(cnum) || g_entities[cnum].client == nullptr) return false;
    outClientNum = cnum;
    return true;
}

// =========================================================================
// GSC / CSC Builtins: Large Reliable NetBus & Session Queries
// =========================================================================

void __cdecl GScr_SE_SendToClientLarge() {
    const char* channel = nullptr;
    const char* payload = nullptr;
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 3 ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 1, channel) ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 2, payload)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int clientNum = ReadClientNumArg(SCRIPTINSTANCE_SERVER, 0);
    const bool ok = (clientNum >= 0) && SendLargeToClientInternal(clientNum, channel, payload);
    se::vm::AddBool(ok, SCRIPTINSTANCE_SERVER);
}

void __cdecl Method_SE_SendToClientLarge(scr_entref_t entref) {
    int clientNum = -1;
    const char* channel = nullptr;
    const char* payload = nullptr;
    if (!ValidatePlayerEntRef(entref, clientNum) ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, channel) ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 1, payload)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const bool ok = SendLargeToClientInternal(clientNum, channel, payload);
    se::vm::AddBool(ok, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_BroadcastToClientsLarge() {
    const char* channel = nullptr;
    const char* payload = nullptr;
    if (!TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, channel) ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 1, payload)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const bool ok = SendLargeToClientInternal(-1, channel, payload);
    se::vm::AddBool(ok, SCRIPTINSTANCE_SERVER);
}

void __cdecl CScr_SE_SendToServerLarge() {
    const char* channel = nullptr;
    const char* payload = nullptr;
    if (!TryGetStringParam(SCRIPTINSTANCE_CLIENT, 0, channel) ||
        !TryGetStringParam(SCRIPTINSTANCE_CLIENT, 1, payload)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_CLIENT);
        return;
    }
    const bool ok = SendLargeToServerInternal(channel, payload);
    se::vm::AddBool(ok, SCRIPTINSTANCE_CLIENT);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetClientCount() {
    se::vm::AddInt(QueryClientCount(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetMaxClients() {
    se::vm::AddInt(QueryMaxClients(), Inst);
}

void __cdecl GScr_SE_GetClientPing() {
    const int clientNum = ReadClientNumArg(SCRIPTINSTANCE_SERVER, 0);
    se::vm::AddInt(QueryClientPing(clientNum), SCRIPTINSTANCE_SERVER);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetClientName() {
    const int clientNum = ReadClientNumArg(Inst, 0, Inst == SCRIPTINSTANCE_CLIENT);
    se::vm::AddString(QueryClientNameStable(clientNum), Inst);
}

void __cdecl Method_SE_IsHost(scr_entref_t entref) {
    int clientNum = -1;
    if (!ValidatePlayerEntRef(entref, clientNum)) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddInt(QueryIsHost(clientNum), SCRIPTINSTANCE_SERVER);
}

void __cdecl CScr_SE_IsHost() {
    const int clientNum = ReadClientNumArg(SCRIPTINSTANCE_CLIENT, 0, true);
    se::vm::AddInt(QueryIsHost(clientNum), SCRIPTINSTANCE_CLIENT);
}

// =========================================================================
// Per-Client Targeted Player Methods (ServerMethod)
// =========================================================================

void __cdecl Method_Player_SE_OverlayRect(scr_entref_t entref) {
    int clientNum = -1;
    const char* id = nullptr;
    if (!ValidatePlayerEntRef(entref, clientNum) || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 7 ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, id) || !*id) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::net::RemoteGfxCmd cmd{};
    cmd.op = se::net::RemoteGfxOp::OverlayRect;
    cmd.id = id;
    cmd.x = ReadNumArg(SCRIPTINSTANCE_SERVER, 1, 0.0f);
    cmd.y = ReadNumArg(SCRIPTINSTANCE_SERVER, 2, 0.0f);
    cmd.w = ReadNumArg(SCRIPTINSTANCE_SERVER, 3, 0.0f);
    cmd.h = ReadNumArg(SCRIPTINSTANCE_SERVER, 4, 0.0f);
    ReadColorVecAndAlpha(SCRIPTINSTANCE_SERVER, 5, 6, cmd.color);
    cmd.zOrder = ReadIntArg(SCRIPTINSTANCE_SERVER, 7, 0);
    se::vm::AddInt(DispatchOrApplyGfxForClient(clientNum, cmd) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl Method_Player_SE_OverlayText(scr_entref_t entref) {
    int clientNum = -1;
    const char* id = nullptr;
    const char* text = nullptr;
    if (!ValidatePlayerEntRef(entref, clientNum) || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 7 ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, id) || !*id ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 1, text)) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::net::RemoteGfxCmd cmd{};
    cmd.op = se::net::RemoteGfxOp::OverlayText;
    cmd.id = id;
    cmd.text = text;
    cmd.x = ReadNumArg(SCRIPTINSTANCE_SERVER, 2, 0.0f);
    cmd.y = ReadNumArg(SCRIPTINSTANCE_SERVER, 3, 0.0f);
    cmd.fontScale = ReadNumArg(SCRIPTINSTANCE_SERVER, 4, 1.0f);
    ReadColorVecAndAlpha(SCRIPTINSTANCE_SERVER, 5, 6, cmd.color);
    cmd.align = 0;
    const char* a = nullptr;
    if (TryGetStringParam(SCRIPTINSTANCE_SERVER, 7, a)) {
        if (_stricmp(a, "center") == 0) cmd.align = 1;
        else if (_stricmp(a, "right") == 0) cmd.align = 2;
    }
    cmd.zOrder = ReadIntArg(SCRIPTINSTANCE_SERVER, 8, 0);
    se::vm::AddInt(DispatchOrApplyGfxForClient(clientNum, cmd) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl Method_Player_SE_OverlayBar(scr_entref_t entref) {
    int clientNum = -1;
    const char* id = nullptr;
    if (!ValidatePlayerEntRef(entref, clientNum) || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 9 ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, id) || !*id) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::net::RemoteGfxCmd cmd{};
    cmd.op = se::net::RemoteGfxOp::OverlayBar;
    cmd.id = id;
    cmd.x = ReadNumArg(SCRIPTINSTANCE_SERVER, 1, 0.0f);
    cmd.y = ReadNumArg(SCRIPTINSTANCE_SERVER, 2, 0.0f);
    cmd.w = ReadNumArg(SCRIPTINSTANCE_SERVER, 3, 0.0f);
    cmd.h = ReadNumArg(SCRIPTINSTANCE_SERVER, 4, 0.0f);
    cmd.progress = ReadNumArg(SCRIPTINSTANCE_SERVER, 5, 0.0f);
    ReadColorVecAndAlpha(SCRIPTINSTANCE_SERVER, 6, 8, cmd.color);
    ReadColorVecAndAlpha(SCRIPTINSTANCE_SERVER, 7, 8, cmd.bgColor);
    cmd.zOrder = ReadIntArg(SCRIPTINSTANCE_SERVER, 9, 0);
    se::vm::AddInt(DispatchOrApplyGfxForClient(clientNum, cmd) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl Method_Player_SE_OverlayImage(scr_entref_t entref) {
    int clientNum = -1;
    const char* id = nullptr;
    const char* relPath = nullptr;
    if (!ValidatePlayerEntRef(entref, clientNum) || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 7 ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, id) || !*id ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 1, relPath) || !*relPath) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::net::RemoteGfxCmd cmd{};
    cmd.op = se::net::RemoteGfxOp::OverlayImage;
    cmd.id = id;
    cmd.text = relPath;
    cmd.x = ReadNumArg(SCRIPTINSTANCE_SERVER, 2, 0.0f);
    cmd.y = ReadNumArg(SCRIPTINSTANCE_SERVER, 3, 0.0f);
    cmd.w = ReadNumArg(SCRIPTINSTANCE_SERVER, 4, 0.0f);
    cmd.h = ReadNumArg(SCRIPTINSTANCE_SERVER, 5, 0.0f);
    cmd.color[3] = ReadNumArg(SCRIPTINSTANCE_SERVER, 6, 1.0f);
    cmd.zOrder = ReadIntArg(SCRIPTINSTANCE_SERVER, 7, 0);
    se::vm::AddInt(DispatchOrApplyGfxForClient(clientNum, cmd) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl Method_Player_SE_OverlayRemove(scr_entref_t entref) {
    int clientNum = -1;
    const char* id = nullptr;
    if (!ValidatePlayerEntRef(entref, clientNum) ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, id) || !*id) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::net::RemoteGfxCmd cmd{};
    cmd.op = se::net::RemoteGfxOp::OverlayRemove;
    cmd.id = id;
    se::vm::AddInt(DispatchOrApplyGfxForClient(clientNum, cmd) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl Method_Player_SE_OverlayClear(scr_entref_t entref) {
    int clientNum = -1;
    if (!ValidatePlayerEntRef(entref, clientNum)) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::net::RemoteGfxCmd cmd{};
    cmd.op = se::net::RemoteGfxOp::OverlayClear;
    se::vm::AddInt(DispatchOrApplyGfxForClient(clientNum, cmd) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl Method_Player_SE_UI_CreateWindow(scr_entref_t entref) {
    int clientNum = -1;
    const char* id = nullptr;
    const char* title = nullptr;
    if (!ValidatePlayerEntRef(entref, clientNum) || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 6 ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, id) || !*id ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 1, title)) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::net::RemoteUiCmd cmd{};
    cmd.op = se::net::RemoteUiOp::CreateWindow;
    cmd.id = id;
    cmd.title = title;
    cmd.x = ReadNumArg(SCRIPTINSTANCE_SERVER, 2, 0.0f);
    cmd.y = ReadNumArg(SCRIPTINSTANCE_SERVER, 3, 0.0f);
    cmd.w = ReadNumArg(SCRIPTINSTANCE_SERVER, 4, 320.0f);
    cmd.h = ReadNumArg(SCRIPTINSTANCE_SERVER, 5, 240.0f);
    cmd.flags = static_cast<std::uint32_t>(ReadIntArg(SCRIPTINSTANCE_SERVER, 6, 0));
    se::vm::AddInt(DispatchOrApplyUiForClient(clientNum, cmd) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl Method_Player_SE_UI_SetVisible(scr_entref_t entref) {
    int clientNum = -1;
    const char* id = nullptr;
    if (!ValidatePlayerEntRef(entref, clientNum) || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2 ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, id) || !*id) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::net::RemoteUiCmd cmd{};
    cmd.op = se::net::RemoteUiOp::SetVisible;
    cmd.id = id;
    cmd.visible = ReadIntArg(SCRIPTINSTANCE_SERVER, 1, 1) != 0;
    se::vm::AddInt(DispatchOrApplyUiForClient(clientNum, cmd) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl Method_Player_SE_SetShaderEnabled(scr_entref_t entref) {
    int clientNum = -1;
    const char* id = nullptr;
    if (!ValidatePlayerEntRef(entref, clientNum) || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2 ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, id) || !*id) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::net::RemoteGfxCmd cmd{};
    cmd.op = se::net::RemoteGfxOp::ShaderEnabled;
    cmd.id = id;
    cmd.flag = ReadIntArg(SCRIPTINSTANCE_SERVER, 1, 0) != 0;
    se::vm::AddInt(DispatchOrApplyGfxForClient(clientNum, cmd) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl Method_Player_SE_SetShaderParam(scr_entref_t entref) {
    int clientNum = -1;
    const char* id = nullptr;
    if (!ValidatePlayerEntRef(entref, clientNum) || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 6 ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, id) || !*id) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::net::RemoteGfxCmd cmd{};
    cmd.op = se::net::RemoteGfxOp::ShaderParam;
    cmd.id = id;
    cmd.slot = ReadIntArg(SCRIPTINSTANCE_SERVER, 1, 1);
    cmd.color[0] = ReadNumArg(SCRIPTINSTANCE_SERVER, 2, 0.0f);
    cmd.color[1] = ReadNumArg(SCRIPTINSTANCE_SERVER, 3, 0.0f);
    cmd.color[2] = ReadNumArg(SCRIPTINSTANCE_SERVER, 4, 0.0f);
    cmd.color[3] = ReadNumArg(SCRIPTINSTANCE_SERVER, 5, 0.0f);
    se::vm::AddInt(DispatchOrApplyGfxForClient(clientNum, cmd) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl Method_Player_SE_SetStockHudHidden(scr_entref_t entref) {
    int clientNum = -1;
    const char* comp = nullptr;
    if (!ValidatePlayerEntRef(entref, clientNum) || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2 ||
        !TryGetStringParam(SCRIPTINSTANCE_SERVER, 0, comp) || !*comp) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::net::RemoteGfxCmd cmd{};
    cmd.op = se::net::RemoteGfxOp::StockHudHidden;
    cmd.id = comp;
    cmd.flag = ReadIntArg(SCRIPTINSTANCE_SERVER, 1, 1) != 0;
    se::vm::AddInt(DispatchOrApplyGfxForClient(clientNum, cmd) ? 1 : 0, SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// LmseNetApi Implementation (sdk/include/lmse/lmse_net.h)
// =========================================================================

int LMSE_CALL Api_SendToClientLarge(int32_t clientNum, const char* channel, const char* payload) {
    return SendLargeToClientInternal(static_cast<int>(clientNum), channel, payload) ? 1 : 0;
}

int LMSE_CALL Api_BroadcastToClientsLarge(const char* channel, const char* payload) {
    return SendLargeToClientInternal(-1, channel, payload) ? 1 : 0;
}

int LMSE_CALL Api_SendToServerLarge(const char* channel, const char* payload) {
    return SendLargeToServerInternal(channel, payload) ? 1 : 0;
}

int32_t LMSE_CALL Api_GetClientCount(void) {
    return static_cast<int32_t>(QueryClientCount());
}

int32_t LMSE_CALL Api_GetMaxClients(void) {
    return static_cast<int32_t>(QueryMaxClients());
}

int32_t LMSE_CALL Api_GetClientPing(int32_t clientNum) {
    return static_cast<int32_t>(QueryClientPing(static_cast<int>(clientNum)));
}

const char* LMSE_CALL Api_GetClientName(int32_t clientNum) {
    return QueryClientNameStable(static_cast<int>(clientNum));
}

int LMSE_CALL Api_IsHost(int32_t clientNum) {
    return QueryIsHost(static_cast<int>(clientNum));
}

const LmseNetApi g_netApi = {
    sizeof(LmseNetApi),
    &Api_SendToClientLarge,
    &Api_BroadcastToClientsLarge,
    &Api_SendToServerLarge,
    &Api_GetClientCount,
    &Api_GetMaxClients,
    &Api_GetClientPing,
    &Api_GetClientName,
    &Api_IsHost
};

} // namespace

void SE_CoopSetUiHandlers(SE_CoopUiCreateWindowFn createWinFn, SE_CoopUiSetVisibleFn setVisFn) {
    g_uiCreateWindowFn.store(createWinFn, std::memory_order_release);
    g_uiSetVisibleFn.store(setVisFn, std::memory_order_release);
}

void SE_RegisterCoopBuiltins() {
    using se::script_reg::Domain;
    using se::script_reg::Register;

    // Large reliable netbus
    Register(Domain::ServerFunc,   "se_sendtoclientlarge",       (void*)&GScr_SE_SendToClientLarge);
    Register(Domain::ServerMethod, "se_sendtoclientlarge",       (void*)&Method_SE_SendToClientLarge);
    Register(Domain::ServerFunc,   "se_broadcasttoclientslarge", (void*)&GScr_SE_BroadcastToClientsLarge);
    Register(Domain::ClientFunc,   "se_sendtoserverlarge",       (void*)&CScr_SE_SendToServerLarge);

    // Session & client queries
    Register(Domain::ServerFunc,   "se_getclientcount",          (void*)&Builtin_SE_GetClientCount<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc,   "se_getclientcount",          (void*)&Builtin_SE_GetClientCount<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerFunc,   "se_getmaxclients",           (void*)&Builtin_SE_GetMaxClients<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc,   "se_getmaxclients",           (void*)&Builtin_SE_GetMaxClients<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerFunc,   "se_getclientping",           (void*)&GScr_SE_GetClientPing);
    Register(Domain::ServerFunc,   "se_getclientname",           (void*)&Builtin_SE_GetClientName<SCRIPTINSTANCE_SERVER>);
    Register(Domain::ClientFunc,   "se_getclientname",           (void*)&Builtin_SE_GetClientName<SCRIPTINSTANCE_CLIENT>);
    Register(Domain::ServerMethod, "se_ishost",                  (void*)&Method_SE_IsHost);
    Register(Domain::ClientFunc,   "se_ishost",                  (void*)&CScr_SE_IsHost);

    // Per-client targeted player methods (client 0 executes locally, client > 0 forwards over __lmse_gfx / __lmse_ui)
    Register(Domain::ServerMethod, "se_overlayrect",             (void*)&Method_Player_SE_OverlayRect);
    Register(Domain::ServerMethod, "se_overlaytext",             (void*)&Method_Player_SE_OverlayText);
    Register(Domain::ServerMethod, "se_overlaybar",              (void*)&Method_Player_SE_OverlayBar);
    Register(Domain::ServerMethod, "se_overlayimage",            (void*)&Method_Player_SE_OverlayImage);
    Register(Domain::ServerMethod, "se_overlayremove",           (void*)&Method_Player_SE_OverlayRemove);
    Register(Domain::ServerMethod, "se_overlayclear",            (void*)&Method_Player_SE_OverlayClear);
    Register(Domain::ServerMethod, "se_ui_createwindow",         (void*)&Method_Player_SE_UI_CreateWindow);
    Register(Domain::ServerMethod, "se_ui_setvisible",           (void*)&Method_Player_SE_UI_SetVisible);
    Register(Domain::ServerMethod, "se_setshaderenabled",        (void*)&Method_Player_SE_SetShaderEnabled);
    Register(Domain::ServerMethod, "se_setshaderparam",          (void*)&Method_Player_SE_SetShaderParam);
    Register(Domain::ServerMethod, "se_setstockhudhidden",       (void*)&Method_Player_SE_SetStockHudHidden);

    se::script_reg::RegisterFeature("coop_netbus_chunked");
    se::script_reg::RegisterFeature("coop_client_routing");
    se::script_reg::RegisterFeature("coop_session_queries");

    se::log::Info("coop", "registered Wave 9 co-op & chunked netbus builtins");
}

void SE_InstallCoopHooks() {
    if (g_coopHooksInstalled) return;
    g_coopHooksInstalled = true;

    static constexpr std::uint8_t kExpSvAllocClients[16] = {
        0x53, 0x56, 0x8B, 0x74, 0x24, 0x14, 0x8B, 0xDE,
        0x69, 0xDB, 0xC0, 0x06, 0x04, 0x00, 0x57, 0x8B
    };

    bool okAlloc = false;
#if defined(_M_IX86)
    okAlloc = g_coopPatchGuard.VerifyAndDetour(
        "SV_AllocClients",
        kSvAllocClientsAddr,
        kExpSvAllocClients,
        sizeof(kExpSvAllocClients),
        reinterpret_cast<void*>(&hk_SV_AllocClients),
        &g_svAllocClientsOrig);
#else
    (void)kExpSvAllocClients;
#endif

    static constexpr std::uint8_t kExpClAddReliableCmd[16] = {
        0xA1, 0x20, 0x9F, 0x8D, 0x02, 0x8B, 0xC8, 0x2B,
        0x0D, 0x24, 0x9F, 0x8D, 0x02, 0x81, 0xF9, 0x80
    };
    g_clientReliableAckVerified = se::VerifyMemoryBytes(
        reinterpret_cast<const void*>(kClAddReliableCmdAddr),
        kExpClAddReliableCmd, sizeof(kExpClAddReliableCmd));

    se::log::Info("coop", "coop hooks installed sv_alloc_clients=%d cl_ack_gate=%d max_clients_ceiling=%d",
                  okAlloc ? 1 : 0, g_clientReliableAckVerified ? 1 : 0, kRetailMaxClientsCeiling);
}

void SE_UninstallCoopHooks() {
    if (!g_coopHooksInstalled) return;
    g_coopPatchGuard.RevertAll();
    g_svAllocClientsOrig = nullptr;
    g_coopHooksInstalled = false;

    SE_ShutdownCoop(SCRIPTINSTANCE_SERVER);
    SE_ShutdownCoop(SCRIPTINSTANCE_CLIENT);
    se::log::Info("coop", "coop hooks uninstalled");
}

void SE_ShutdownCoop(scriptInstance_t inst) {
    if (inst == SCRIPTINSTANCE_SERVER) {
        g_serverReassembler.Reset();
        {
            std::lock_guard<std::mutex> lock(g_outboundServerMutex);
            g_outboundServerQueue.clear();
            g_serverChunksSentThisTick = 0u;
            g_outboundServerPending.store(0u, std::memory_order_release);
        }
        g_serverNetDepth.store(0, std::memory_order_release);
    } else if (inst == SCRIPTINSTANCE_CLIENT) {
        g_clientReassembler.Reset();
        {
            std::lock_guard<std::mutex> lock(g_outboundClientMutex);
            g_outboundClientQueue.clear();
            g_outboundClientPending.store(0u, std::memory_order_release);
        }
        g_clientNetDepth.store(0, std::memory_order_release);
    }
}

bool SE_CoopHandleServerCmd(int clientNum, const char* channel, const char* payload) {
    if (!channel || channel[0] != '_' || channel[1] != '_') {
        return false;
    }
    if (SE_NetVarsHandleServerCmd(clientNum, channel, payload ? payload : "")) {
        return true;
    }
    if (_stricmp(channel, se::net::kChunkChannel) != 0) {
        return false;
    }

    se::net::ReassembledMessage msg{};
    const auto status = g_serverReassembler.IngestChunk(
        clientNum, payload ? payload : "", NowMs(), msg);

    if (status == se::net::ChunkStatus::Completed) {
        DispatchReassembledClientToServer(clientNum, msg);
    } else if (status != se::net::ChunkStatus::Incomplete) {
        se::log::Warn("coop", "server chunk rejected client=%d status=%u",
                      clientNum, static_cast<unsigned int>(status));
    }
    return true;
}

bool SE_CoopHandleClientCmd(const char* channel, const char* payload) {
    if (!channel || channel[0] != '_' || channel[1] != '_') {
        return false;
    }

    if (_stricmp(channel, se::net::kChunkChannel) == 0) {
        se::net::ReassembledMessage msg{};
        const auto status = g_clientReassembler.IngestChunk(
            -1, payload ? payload : "", NowMs(), msg);
        if (status == se::net::ChunkStatus::Completed) {
            DispatchReassembledServerToClient(msg);
        } else if (status != se::net::ChunkStatus::Incomplete) {
            se::log::Warn("coop", "client chunk rejected status=%u",
                          static_cast<unsigned int>(status));
        }
        return true;
    }

    if (SE_NetVarsHandleClientCmd(channel, payload ? payload : "")) {
        return true;
    }

    if (_stricmp(channel, se::net::kGfxChannel) == 0) {
        se::net::RemoteGfxCmd cmd{};
        if (se::net::DecodeRemoteGfxCmd(payload ? payload : "", cmd)) {
            ApplyRemoteGfxCmdLocal(cmd);
        } else {
            se::log::Warn("coop", "client rejected malformed __lmse_gfx command");
        }
        return true;
    }

    if (_stricmp(channel, se::net::kUiChannel) == 0) {
        se::net::RemoteUiCmd cmd{};
        if (se::net::DecodeRemoteUiCmd(payload ? payload : "", cmd)) {
            ApplyRemoteUiCmdLocal(cmd);
        } else {
            se::log::Warn("coop", "client rejected malformed __lmse_ui command");
        }
        return true;
    }

    return false;
}

void SE_CoopTickTimeouts() {
    CheckAndWarnInvalidMaxClientsOverride();

    // Drain paced server->client chunks on the server thread (fast atomic check first)
    {
        std::vector<OutboundChunk> batch;
        {
            std::lock_guard<std::mutex> lock(g_outboundServerMutex);
            g_serverChunksSentThisTick = 0u;
            if (!g_outboundServerQueue.empty()) {
                batch.reserve(kMaxChunksPerTick);
                while (!g_outboundServerQueue.empty() && batch.size() < kMaxChunksPerTick) {
                    batch.push_back(std::move(g_outboundServerQueue.front()));
                    g_outboundServerQueue.pop_front();
                }
                g_serverChunksSentThisTick = batch.size();
                g_outboundServerPending.store(g_outboundServerQueue.size(), std::memory_order_release);
            }
        }
        for (const auto& item : batch) {
            se::vm::SV_GameSendServerCommand(item.targetClientNum, 1 /* SV_CMD_RELIABLE */, item.wireCmd.c_str());
        }
    }

    // Periodic eviction of stale incomplete server-side chunk buffers
    const std::uint64_t now = NowMs();
    std::uint64_t prev = g_lastEvictMs.load(std::memory_order_relaxed);
    if (now >= prev && (now - prev) >= kEvictCheckIntervalMs) {
        if (g_lastEvictMs.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
            const std::size_t evSrv = g_serverReassembler.EvictExpired(now, se::net::kDefaultTimeoutMs);
            if (evSrv > 0u) {
                se::log::Warn("coop", "evicted expired incomplete chunk buffers server=%u",
                              static_cast<unsigned int>(evSrv));
            }
        }
    }
}

void SE_CoopTickClient() {
    // Runs strictly on the client main thread (inside hk_CL_FinishMove, right before
    // CL_WritePacket) so CL_AddReliableCommand never races with CL_WritePacket.
    if (g_outboundClientPending.load(std::memory_order_acquire) > 0u) {
        const int inFlight = ReadClientReliableInFlight();
        const int budget = kMaxClientChunksInFlight - inFlight;
        if (budget > 0) {
            std::vector<std::string> batch;
            batch.reserve(static_cast<std::size_t>(budget));
            {
                std::lock_guard<std::mutex> lock(g_outboundClientMutex);
                while (!g_outboundClientQueue.empty() && static_cast<int>(batch.size()) < budget) {
                    batch.push_back(std::move(g_outboundClientQueue.front()));
                    g_outboundClientQueue.pop_front();
                }
                g_outboundClientPending.store(g_outboundClientQueue.size(), std::memory_order_release);
            }
            for (const auto& cmd : batch) {
                se::vm::CL_AddReliableCommand(0, cmd.c_str());
            }
        }
    }

    // Periodic eviction of stale incomplete client-side chunk buffers
    const std::uint64_t now = NowMs();
    std::uint64_t prev = g_lastClientEvictMs.load(std::memory_order_relaxed);
    if (now >= prev && (now - prev) >= kEvictCheckIntervalMs) {
        if (g_lastClientEvictMs.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
            const std::size_t evCli = g_clientReassembler.EvictExpired(now, se::net::kDefaultTimeoutMs);
            if (evCli > 0u) {
                se::log::Warn("coop", "evicted expired incomplete chunk buffers client=%u",
                              static_cast<unsigned int>(evCli));
            }
        }
    }
}

const LmseNetApi* SE_GetNetApi() {
    return &g_netApi;
}
