#include "stdafx.h"
#include "se_plugin_bridge.hpp"
#include "se_render_bridge.hpp"
#include "se_telemetry.hpp"
#include "se_vm_provenance.hpp"

#include "../se_core/se_compiler_arena.hpp"
#include "../se_core/se_debugger.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_pools.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#pragma comment(lib, "psapi.lib")

namespace {

using Sys_EnterCriticalSection_t = void(__cdecl*)(int critSect);
using Sys_LeaveCriticalSection_t = void(__cdecl*)(int critSect);
using DB_GetAllXAssetOfType_t = int(__cdecl*)(int type, void* assets);
using SL_ConvertToString_t = const char*(__cdecl*)(unsigned int stringValue, int inst);

const auto kSys_EnterCriticalSection = reinterpret_cast<Sys_EnterCriticalSection_t>(0x005FEA60u);
const auto kSys_LeaveCriticalSection = reinterpret_cast<Sys_LeaveCriticalSection_t>(0x0056D400u);
const auto kDB_GetAllXAssetOfType = reinterpret_cast<DB_GetAllXAssetOfType_t>(0x0055F740u);
const auto kSL_ConvertToString = reinterpret_cast<SL_ConvertToString_t>(0x00687530u);

constexpr int kCritSect_DB = 0x46;
constexpr int kCritSect_SL = 0x1B;

constexpr std::uintptr_t kSvStateAddr = 0x027F7688u;
constexpr std::uintptr_t kSvConfigstringsAddr = 0x027F7EB6u;
constexpr int kMaxConfigstrings = 0xC28; // 3112
constexpr int kCsWeaponsStart = 0x0A7F;
constexpr int kCsWeaponsCount = 0x100;

constexpr std::uintptr_t kLevelNumEntitiesAddr = 0x01C0314Cu;
constexpr std::uintptr_t kGEntitiesBaseAddr = 0x01A796F8u;
constexpr std::size_t kGEntityStride = 0x34Cu;

constexpr std::uintptr_t kEntryPoolUsedAddr = 0x010C7064u;
constexpr std::uintptr_t kEntryPoolPeakAddr = 0x010C7060u;

constexpr std::uintptr_t kScrStringGlobAddr = 0x00B85080u;
constexpr std::uintptr_t kScrVarGlobAddr = 0x032C8580u;

constexpr std::uintptr_t kPMemLowPosAddr = 0x0273E3F0u;
constexpr std::uintptr_t kPMemHighPosAddr = 0x0273E4FCu;
constexpr std::uintptr_t kPMemTotalSizeAddr = 0x0273E600u;
constexpr std::uintptr_t kPMemInitializedAddr = 0x0273E608u;

cmd_function_s g_cmdPoolStats{};
cmd_function_s g_cmdEntStats{};
cmd_function_s g_cmdStringStats{};
cmd_function_s g_cmdMemStats{};
cmd_function_s g_cmdDumpThreads{};
cmd_function_s g_cmdOnActive{};
cmd_function_s g_cmdPlugins{};

void __cdecl Cmd_SE_Plugins_f() {
	SE_PrintPluginsToConsole();
}
bool g_telemetryRegistered = false;

struct OnActiveEntry {
	std::uint64_t delayMs = 0;
	std::string cmd;
};

std::deque<OnActiveEntry> g_onActiveQueue;
bool g_onActiveServerLoaded = false;
std::uint64_t g_onActiveSinceMs = 0;
constexpr std::uintptr_t kClsStateAddr = 0x02910164u;
constexpr int kCaActive = 10;

// Headless-only local Named Pipe command & heartbeat server (zero overhead when LINKERMOD_SE_HEADLESS != 1)
std::atomic<bool> g_probePipeStarted{false};
std::mutex g_pipeCmdMutex;
std::deque<std::string> g_pipeCmdQueue;
std::atomic<std::uint32_t> g_pipeCmdPending{0u};

int ReadDvarIntSafe(const char* name) {
	if (!name) return 0;
	const dvar_s* d = Dvar_FindVar(name);
	if (!d) return 0;
	if (d->type == DVAR_TYPE_BOOL) return d->current.enabled ? 1 : 0;
	if (d->type == DVAR_TYPE_INT) return d->current.integer;
	return 0;
}

void ProbePipeServerThread() {
	char pipeName[128]{};
	std::snprintf(pipeName, sizeof(pipeName), "\\\\.\\pipe\\lmse_probe_cmd_%lu",
	              static_cast<unsigned long>(GetCurrentProcessId()));
	se::log::Info("telemetry", "headless probe command pipe listening: %s", pipeName);
	se::log::Flush();

	for (;;) {
		HANDLE hPipe = CreateNamedPipeA(
			pipeName,
			PIPE_ACCESS_DUPLEX,
			PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
			4,
			4096,
			4096,
			1000,
			nullptr);
		if (hPipe == INVALID_HANDLE_VALUE) {
			Sleep(100);
			continue;
		}

		const BOOL connected = ConnectNamedPipe(hPipe, nullptr)
			? TRUE
			: (GetLastError() == ERROR_PIPE_CONNECTED);
		if (connected) {
			char reqBuf[1024]{};
			DWORD bytesRead = 0;
			if (ReadFile(hPipe, reqBuf, sizeof(reqBuf) - 1u, &bytesRead, nullptr) && bytesRead > 0) {
				reqBuf[bytesRead] = '\0';
				std::string req(reqBuf, bytesRead);
				while (!req.empty() && (req.back() == '\r' || req.back() == '\n' || req.back() == ' ')) {
					req.pop_back();
				}

				std::string resp = "ERR unknown\n";
				if (req == "HEARTBEAT") {
					const auto frames = SE_GetTotalPresentFrames();
					const int clPaused = ReadDvarIntSafe("cl_paused");
					const int svPaused = ReadDvarIntSafe("sv_paused");
					const int conn = *reinterpret_cast<const int*>(kClsStateAddr);
					char out[192]{};
					std::snprintf(out, sizeof(out), "OK frames=%llu cl_paused=%d sv_paused=%d conn=%d\n",
					              static_cast<unsigned long long>(frames), clPaused, svPaused, conn);
					resp = out;
				} else if (req == "DUMPTHREADS") {
					{
						std::lock_guard<std::mutex> lock(g_pipeCmdMutex);
						g_pipeCmdQueue.emplace_back("se_dumpthreads");
						g_pipeCmdPending.store(static_cast<std::uint32_t>(g_pipeCmdQueue.size()), std::memory_order_release);
					}
					resp = "OK\n";
				} else if (req.size() > 5u && req.compare(0u, 5u, "EXEC ") == 0) {
					std::string cmd = req.substr(5u);
					if (!cmd.empty()) {
						{
							std::lock_guard<std::mutex> lock(g_pipeCmdMutex);
							g_pipeCmdQueue.push_back(cmd);
							g_pipeCmdPending.store(static_cast<std::uint32_t>(g_pipeCmdQueue.size()), std::memory_order_release);
						}
						// If a server VM breakpoint is currently paused, the Main thread is blocked
						// waiting on SV_WaitServer and cannot drain g_pipeCmdQueue until the pause
						// releases. Auto-resume on shutdown/transition commands so restarts/quits
						// never deadlock.
						if (se::debugger::GlobalDebugger().IsPaused()) {
							std::string lowerCmd = cmd;
							std::transform(lowerCmd.begin(), lowerCmd.end(), lowerCmd.begin(),
								[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
							if (lowerCmd.find("map_restart") != std::string::npos ||
								lowerCmd.find("fast_restart") != std::string::npos ||
								lowerCmd.find("devmap") != std::string::npos ||
								lowerCmd.find("disconnect") != std::string::npos ||
								lowerCmd.find("quit") != std::string::npos ||
								lowerCmd.rfind("map ", 0u) == 0u ||
								lowerCmd.find(";map ") != std::string::npos ||
								lowerCmd.find("; map ") != std::string::npos) {
								se::log::Info("debugger", "pipe lifecycle cmd='%s' triggering emergency auto-resume", cmd.c_str());
								se::debugger::GlobalDebugger().RequestEmergencyResume();
							}
						}
						se::log::Info("pipe", "queued cmd='%s'", cmd.c_str());
						se::log::Flush();
						resp = "OK\n";
					} else {
						resp = "ERR empty\n";
					}
				}

				DWORD written = 0;
				WriteFile(hPipe, resp.data(), static_cast<DWORD>(resp.size()), &written, nullptr);
				FlushFileBuffers(hPipe);
			}
		}

		DisconnectNamedPipe(hPipe);
		CloseHandle(hPipe);
	}
}

void StartHeadlessProbePipeIfEnabled() {
	if (g_probePipeStarted.load(std::memory_order_acquire)) {
		return;
	}
	char envBuf[16]{};
	const DWORD len = GetEnvironmentVariableA("LINKERMOD_SE_HEADLESS", envBuf, sizeof(envBuf));
	if (len == 0 || envBuf[0] != '1') {
		return;
	}
	bool expected = false;
	if (!g_probePipeStarted.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
		return;
	}
	std::thread(ProbePipeServerThread).detach();
}

std::uint32_t CountPoolUsedSafe(int type, const se::pools::PoolSpec& spec, std::uint32_t cap) {
	void* poolPtr = DB_XAssetPool[type];
	if (!poolPtr || cap == 0) return 0;

	if (spec.header_offset > 0 && cap > 1 && spec.entry_stride > 0) {
		const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(poolPtr);
		const std::uintptr_t entriesBegin = base + spec.header_offset;
		const std::uintptr_t entriesEnd = entriesBegin + static_cast<std::uintptr_t>(cap) * spec.entry_stride;

		kSys_EnterCriticalSection(kCritSect_DB);
		std::uint32_t freeCount = 0;
		void* node = *reinterpret_cast<void* const*>(base);
		while (node && freeCount < cap) {
			const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(node);
			if (addr < entriesBegin || addr >= entriesEnd) {
				break;
			}
			++freeCount;
			node = *reinterpret_cast<void* const*>(addr);
		}
		kSys_LeaveCriticalSection(kCritSect_DB);

		return (freeCount <= cap) ? (cap - freeCount) : 0;
	}

	// Singletons (e.g. gfx_map, col_map): DB_GetAllXAssetOfType acquires kCritSect_DB internally.
	const int linked = kDB_GetAllXAssetOfType(type, nullptr);
	return (linked > 0) ? static_cast<std::uint32_t>(linked) : 0u;
}

void __cdecl Cmd_SE_PoolStats_f() {
	bool showAll = false;
	const char* filterName = nullptr;
	if (Cmd_Argc() >= 2) {
		const char* arg1 = Cmd_Argv(1);
		if (arg1 && _stricmp(arg1, "--all") == 0) {
			showAll = true;
		} else if (arg1 && *arg1) {
			filterName = arg1;
		}
	}

	const int entryUsed = *reinterpret_cast<const int*>(kEntryPoolUsedAddr);
	const int entryPeak = *reinterpret_cast<const int*>(kEntryPoolPeakAddr);
	const std::uint32_t entryCap = se::pools::GetAssetEntryPoolCapacity();

	Com_Printf(0, "[LMSE/poolstats] XAssetEntryPool used=%d peak=%d cap=%u (%.1f%%)\n",
		entryUsed, entryPeak, entryCap,
		entryCap ? (100.0 * static_cast<double>(entryUsed) / static_cast<double>(entryCap)) : 0.0);

	int matchedCount = 0;
	std::uint32_t rawfileUsed = 0, rawfileCap = 0;
	std::uint32_t stringtableUsed = 0, stringtableCap = 0;
	std::uint32_t fxUsed = 0, fxCap = 0;

	const se::pools::PoolSpec* filterSpec = filterName ? se::pools::FindPoolSpecByName(filterName) : nullptr;

	for (int i = 0; i < se::pools::kAssetTypeCount; ++i) {
		const se::pools::PoolSpec* spec = se::pools::GetPoolSpec(i);
		if (!spec) continue;
		const std::uint32_t cap = static_cast<std::uint32_t>(g_poolSize[i]);
		if (cap == 0 && !showAll && (!filterSpec || filterSpec->type != i)) continue;
		if (filterName) {
			const bool exactMatch = filterSpec ? (filterSpec->type == i) : (_stricmp(spec->name, filterName) == 0);
			if (!exactMatch) continue;
		}

		const std::uint32_t used = CountPoolUsedSafe(i, *spec, cap);
		const double pct = cap ? (100.0 * static_cast<double>(used) / static_cast<double>(cap)) : 0.0;

		if (i == 36) { rawfileUsed = used; rawfileCap = cap; }
		if (i == 37) { stringtableUsed = used; stringtableCap = cap; }
		if (i == 28) { fxUsed = used; fxCap = cap; }

		if (showAll || filterName || used > 0 || cap > spec->stock_capacity) {
			Com_Printf(0, "  [%2d] %-18s used=%5u / cap=%5u (stock=%5u) %5.1f%%\n",
				i, spec->name, used, cap, spec->stock_capacity, pct);
			if (filterName) {
				se::log::Info("poolstats", "pool=%s used=%u cap=%u stock=%u pct=%.1f%%",
					spec->name, used, cap, spec->stock_capacity, pct);
			}
			++matchedCount;
		}
	}

	if (filterName && matchedCount == 0) {
		Com_Printf(0, "[LMSE/poolstats] unknown pool '%s'\n", filterName);
		return;
	}

	if (!filterName) {
		se::log::Info("poolstats", "entry_pool=%d/%u peak=%d rawfile=%u/%u stringtable=%u/%u fx=%u/%u",
			entryUsed, entryCap, entryPeak, rawfileUsed, rawfileCap, stringtableUsed, stringtableCap, fxUsed, fxCap);
	}
	se::log::Flush();
}

void __cdecl Cmd_SE_EntStats_f() {
	const int svState = *reinterpret_cast<const int*>(kSvStateAddr);
	if (svState != 2) {
		Com_Printf(0, "[LMSE/entstats] server not active (sv.state=%d)\n", svState);
		se::log::Info("entstats", "server_inactive sv_state=%d", svState);
		se::log::Flush();
		return;
	}

	bool showAll = false;
	if (Cmd_Argc() >= 2 && Cmd_Argv(1) && _stricmp(Cmd_Argv(1), "--all") == 0) {
		showAll = true;
	}

	const int rawNumEntities = *reinterpret_cast<const int*>(kLevelNumEntitiesAddr);
	const int numEntities = (rawNumEntities < 0) ? 0 : ((rawNumEntities > MAX_GENTITIES) ? MAX_GENTITIES : rawNumEntities);
	std::unordered_map<std::string, std::uint32_t> byClass;
	std::uint32_t activeCount = 0;

	for (int i = 0; i < numEntities; ++i) {
		const auto* ent = reinterpret_cast<const std::uint8_t*>(kGEntitiesBaseAddr + static_cast<std::size_t>(i) * kGEntityStride);
		if (ent[0xDD] == 0) continue; // r.inuse
		++activeCount;
		const std::uint16_t classId = *reinterpret_cast<const std::uint16_t*>(ent + 0x15C);
		const char* clsName = classId ? kSL_ConvertToString(classId, 0) : nullptr;
		byClass[(clsName && *clsName) ? clsName : "<unnamed>"] += 1u;
	}

	std::vector<std::pair<std::string, std::uint32_t>> sorted(byClass.begin(), byClass.end());
	std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
		if (a.second != b.second) return a.second > b.second;
		return a.first < b.first;
	});

	Com_Printf(0, "[LMSE/entstats] active=%u / %d (num_entities=%d, unique_classnames=%u)\n",
		activeCount, MAX_GENTITIES, numEntities, static_cast<unsigned int>(sorted.size()));

	const std::size_t limit = showAll ? sorted.size() : (sorted.size() < 20u ? sorted.size() : 20u);
	for (std::size_t i = 0; i < limit; ++i) {
		Com_Printf(0, "  %4u  %s\n", sorted[i].second, sorted[i].first.c_str());
	}

	se::log::Info("entstats", "active=%u peak=%d max=%d unique_classes=%u",
		activeCount, numEntities, MAX_GENTITIES, static_cast<unsigned int>(sorted.size()));
	se::log::Flush();
}

void __cdecl Cmd_SE_StringStats_f() {
	std::uint32_t slServer = 0;
	std::uint32_t slClient = 0;

	kSys_EnterCriticalSection(kCritSect_SL);
	const auto* srvTable = *reinterpret_cast<const std::uint32_t* const*>(kScrStringGlobAddr);
	if (srvTable) {
		for (std::uint32_t i = 1; i < 0x8000u; ++i) {
			if ((srvTable[i * 2u] & 0x30000u) != 0u) ++slServer;
		}
	}
	const auto* cliTable = *reinterpret_cast<const std::uint32_t* const*>(kScrStringGlobAddr + 0x80u);
	if (cliTable) {
		for (std::uint32_t i = 1; i < 0x4000u; ++i) {
			if ((cliTable[i * 2u] & 0x30000u) != 0u) ++slClient;
		}
	}
	kSys_LeaveCriticalSection(kCritSect_SL);

	const int svState = *reinterpret_cast<const int*>(kSvStateAddr);
	std::uint32_t csUsed = 0;
	std::uint32_t csWeapons = 0;
	if (svState == 2) {
		const auto* csTable = reinterpret_cast<const std::uint16_t*>(kSvConfigstringsAddr);
		for (int i = 0; i < kMaxConfigstrings; ++i) {
			const std::uint16_t h = csTable[i];
			if (h == 0) continue;
			const char* s = kSL_ConvertToString(h, 0);
			if (s && *s) {
				++csUsed;
				if (i >= kCsWeaponsStart && i < kCsWeaponsStart + kCsWeaponsCount) {
					++csWeapons;
				}
			}
		}
	}

	Com_Printf(0, "[LMSE/stringstats] sl_server=%u/32767 sl_client=%u/16383 configstrings=%u/%d weapons_cs=%u/%d (sv_state=%d)\n",
		slServer, slClient, csUsed, kMaxConfigstrings, csWeapons, kCsWeaponsCount, svState);
	se::log::Info("stringstats", "sl_server=%u/32767 sl_client=%u/16383 configstrings=%u/%d weapons_cs=%u/%d sv_state=%d",
		slServer, slClient, csUsed, kMaxConfigstrings, csWeapons, kCsWeaponsCount, svState);
	se::log::Flush();
}

void CountScriptVmUsage(int inst, std::uint32_t& outVars, std::uint32_t& outThreads) {
	outVars = 0;
	outThreads = 0;
	const auto* varBase = *reinterpret_cast<const std::uint8_t* const*>(kScrVarGlobAddr + static_cast<std::uintptr_t>(inst) * 0x80u);
	if (!varBase) return;
	const std::uint32_t childStart = (inst == 0) ? 0x6000u : 0x4002u;
	constexpr std::uint32_t kChildSlots = 0xFFFDu;
	const std::uint8_t* cur = varBase + static_cast<std::size_t>(childStart + 1u) * 16u;
	for (std::uint32_t i = 0; i < kChildSlots; ++i) {
		const std::uint8_t flags = cur[8];
		if ((flags & 0x60u) != 0u) {
			++outVars;
			if ((flags & 0x1Fu) == 0x0Au) {
				++outThreads;
			}
		}
		cur += 16u;
	}
}

void __cdecl Cmd_SE_MemStats_f() {
	const bool pmemInit = (*reinterpret_cast<const std::uint8_t*>(kPMemInitializedAddr)) != 0;
	const std::uint32_t pmemTotal = pmemInit ? *reinterpret_cast<const std::uint32_t*>(kPMemTotalSizeAddr) : 0u;
	const std::uint32_t pmemLow = pmemInit ? *reinterpret_cast<const std::uint32_t*>(kPMemLowPosAddr) : 0u;
	const std::uint32_t pmemHighPos = pmemInit ? *reinterpret_cast<const std::uint32_t*>(kPMemHighPosAddr) : 0u;
	const std::uint32_t pmemHighUsed = (pmemTotal >= pmemHighPos) ? (pmemTotal - pmemHighPos) : 0u;
	const std::uint32_t pmemUsed = pmemLow + pmemHighUsed;
	const std::uint32_t pmemFree = (pmemHighPos >= pmemLow) ? (pmemHighPos - pmemLow) : 0u;

	const auto arena = se::compiler_arena::GetTelemetry();

	std::uint32_t srvVars = 0, srvThreads = 0;
	std::uint32_t cliVars = 0, cliThreads = 0;
	CountScriptVmUsage(0, srvVars, srvThreads);
	CountScriptVmUsage(1, cliVars, cliThreads);

	PROCESS_MEMORY_COUNTERS pmc{};
	pmc.cb = sizeof(pmc);
	GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));

	MEMORYSTATUSEX ms{};
	ms.dwLength = sizeof(ms);
	GlobalMemoryStatusEx(&ms);

	constexpr double kMiB = 1024.0 * 1024.0;
	const double pmemUsedMiB = static_cast<double>(pmemUsed) / kMiB;
	const double pmemTotalMiB = static_cast<double>(pmemTotal) / kMiB;
	const double pmemFreeMiB = static_cast<double>(pmemFree) / kMiB;
	const double arenaMiB = static_cast<double>(arena.total_bytes) / kMiB;
	const double wsMiB = static_cast<double>(pmc.WorkingSetSize) / kMiB;
	const double peakWsMiB = static_cast<double>(pmc.PeakWorkingSetSize) / kMiB;
	const double availVaMiB = static_cast<double>(ms.ullAvailVirtual) / kMiB;
	const double totalVaMiB = static_cast<double>(ms.ullTotalVirtual) / kMiB;

	Com_Printf(0, "[LMSE/memstats] PMem: used=%.1f/%.1f MiB (low=%.1f high=%.1f free=%.1f MiB)\n",
		pmemUsedMiB, pmemTotalMiB,
		static_cast<double>(pmemLow) / kMiB,
		static_cast<double>(pmemHighUsed) / kMiB,
		pmemFreeMiB);
	Com_Printf(0, "[LMSE/memstats] CompilerArena: %.1f MiB (expanded=%d inner_cap=%u owner=0x%08X)\n",
		arenaMiB, arena.expanded ? 1 : 0, arena.inner_capacity_bytes,
		static_cast<unsigned int>(arena.owner_ptr));
	Com_Printf(0, "[LMSE/memstats] ScriptVM: server vars=%u/65533 threads=%u | client vars=%u/65533 threads=%u\n",
		srvVars, srvThreads, cliVars, cliThreads);
	Com_Printf(0, "[LMSE/memstats] Process: ws=%.1f MiB peak_ws=%.1f MiB avail_va=%.1f/%.1f MiB\n",
		wsMiB, peakWsMiB, availVaMiB, totalVaMiB);

	se::log::Info("memstats",
		"pmem_used=%.1f/%.1fMiB pmem_free=%.1fMiB compiler_arena=%.1fMiB vm_srv_vars=%u/65533 vm_srv_threads=%u vm_cli_vars=%u/65533 ws=%.1fMiB avail_va=%.1fMiB",
		pmemUsedMiB, pmemTotalMiB, pmemFreeMiB, arenaMiB, srvVars, srvThreads, cliVars, wsMiB, availVaMiB);
	se::log::Flush();
}

void __cdecl Cmd_SE_DumpThreads_f() {
	scriptInstance_t inst = SCRIPTINSTANCE_SERVER;
	unsigned int maxCount = 64;
	if (Cmd_Argc() >= 2) {
		const char* arg1 = Cmd_Argv(1);
		if (arg1 && _stricmp(arg1, "client") == 0) {
			inst = SCRIPTINSTANCE_CLIENT;
		} else if (arg1 && std::atoi(arg1) > 0) {
			maxCount = static_cast<unsigned int>(std::atoi(arg1));
		}
	}
	SE_DumpActiveThreadsConsole(inst, maxCount);
}

void __cdecl Cmd_SE_OnActive_f() {
	const int argc = Cmd_Argc();
	if (argc < 3) {
		Com_Printf(0, "Usage: se_onactive <delay_ms> <command...>\n");
		return;
	}
	const char* delayStr = Cmd_Argv(1);
	const long long parsed = delayStr ? std::strtoll(delayStr, nullptr, 10) : 0;
	const std::uint64_t delayMs = (parsed > 0) ? static_cast<std::uint64_t>(parsed) : 0u;

	std::string cmd;
	for (int i = 2; i < argc; ++i) {
		const char* part = Cmd_Argv(i);
		if (!part || !*part) continue;
		if (!cmd.empty()) cmd.push_back(' ');
		cmd.append(part);
	}
	if (cmd.empty()) {
		return;
	}

	g_onActiveQueue.push_back(OnActiveEntry{delayMs, cmd});
	se::log::Info("onactive", "queued delay_ms=%llu cmd='%s' queue_size=%u",
		static_cast<unsigned long long>(delayMs), cmd.c_str(),
		static_cast<unsigned int>(g_onActiveQueue.size()));
}

} // namespace

void SE_OnActiveMarkServerLoaded() {
	g_onActiveServerLoaded = true;
	g_onActiveSinceMs = 0;
}

void SE_OnActiveMarkServerShutdown() {
	g_onActiveServerLoaded = false;
	g_onActiveSinceMs = 0;
}

void SE_TickOnActiveQueue() {
	// Drain event-driven headless probe pipe commands on main engine thread (1 atomic load when idle)
	if (g_pipeCmdPending.load(std::memory_order_acquire) != 0u) {
		std::deque<std::string> pending;
		{
			std::lock_guard<std::mutex> lock(g_pipeCmdMutex);
			pending.swap(g_pipeCmdQueue);
			g_pipeCmdPending.store(0u, std::memory_order_release);
		}
		for (auto& cmd : pending) {
			se::log::Info("pipe", "exec cmd='%s'", cmd.c_str());
			se::log::Flush();
			cmd.push_back('\n');
			Cbuf_AddText(0, cmd.c_str());
		}
	}

	if (g_onActiveQueue.empty()) {
		return;
	}

	const bool svRunning = (com_sv_running != nullptr && com_sv_running->current.enabled);
	const int clsState = *reinterpret_cast<const int*>(kClsStateAddr);
	if (!g_onActiveServerLoaded || !svRunning || clsState != kCaActive) {
		g_onActiveSinceMs = 0;
		return;
	}

	const std::uint64_t nowMs = GetTickCount64();
	if (g_onActiveSinceMs == 0) {
		g_onActiveSinceMs = nowMs;
		return;
	}

	const OnActiveEntry& front = g_onActiveQueue.front();
	if ((nowMs - g_onActiveSinceMs) < front.delayMs) {
		return;
	}

	std::string cmdToRun = std::move(g_onActiveQueue.front().cmd);
	g_onActiveQueue.pop_front();
	g_onActiveSinceMs = nowMs;

	se::log::Info("onactive", "exec cmd='%s' remaining=%u",
		cmdToRun.c_str(), static_cast<unsigned int>(g_onActiveQueue.size()));
	se::log::Flush();

	cmdToRun.push_back('\n');
	Cbuf_AddText(0, cmdToRun.c_str());
}

void SE_RegisterTelemetryCommands() {
	if (g_telemetryRegistered) return;
	g_telemetryRegistered = true;

	Cmd_AddCommandInternal("se_poolstats", Cmd_SE_PoolStats_f, &g_cmdPoolStats);
	Cmd_AddCommandInternal("se_entstats", Cmd_SE_EntStats_f, &g_cmdEntStats);
	Cmd_AddCommandInternal("se_stringstats", Cmd_SE_StringStats_f, &g_cmdStringStats);
	Cmd_AddCommandInternal("se_memstats", Cmd_SE_MemStats_f, &g_cmdMemStats);
	Cmd_AddCommandInternal("se_dumpthreads", Cmd_SE_DumpThreads_f, &g_cmdDumpThreads);
	Cmd_AddCommandInternal("se_onactive", Cmd_SE_OnActive_f, &g_cmdOnActive);
	Cmd_AddCommandInternal("se_plugins", Cmd_SE_Plugins_f, &g_cmdPlugins);
	se::log::Info("telemetry", "registered console commands: se_poolstats, se_entstats, se_stringstats, se_memstats, se_dumpthreads, se_onactive, se_plugins");
	StartHeadlessProbePipeIfEnabled();
}
