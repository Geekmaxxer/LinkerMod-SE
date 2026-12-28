#pragma once

#include "../../sdk/include/lmse/lmse_debug.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace se::debugger {

// Lock-free 1-byte active flag checked directly in VM_Execute_0 at 0x008A8E06.
// 0 when zero enabled breakpoints exist and step mode is StepMode::None.
extern "C" volatile std::uint8_t g_se_debugger_active;

// Lock-free 1-byte active flag checked in Com_PrintMessageSink at 0x0043C520.
// 0 when zero console taps are registered.
extern "C" volatile std::uint8_t g_se_has_console_taps;

enum class StepMode : std::uint8_t {
    None = 0,
    StepInto = 1,
    StepOver = 2,
    StepOut = 3,
};

struct Breakpoint {
    std::uint32_t id = 0;
    int script_instance = 0; // 0 = server GSC, 1 = client CSC
    std::string file;        // lowercase, forward slashes
    std::uint32_t line = 0;
    std::uintptr_t resolved_codepos = 0;
    std::uint32_t hit_count = 0;
    bool enabled = true;
};

struct BreakHit {
    bool should_break = false;
    std::uint32_t breakpoint_id = 0;
    bool is_step_hit = false;
};

struct PausedContext {
    bool paused = false;
    int script_instance = 0;
    std::uintptr_t codepos = 0;
    int call_depth = 0;
    unsigned int local_id = 0;
    unsigned int thread_id = 0;
    std::string file;
    std::uint32_t line = 0;
};

using TapFaultCallback = void(*)(std::uint32_t pluginId, const char* context,
                                 unsigned long excCode, const void* excAddr);

// Normalizes a source file path for breakpoint matching (lowercase, forward slashes).
std::string NormalizeBreakpointFile(std::string_view rawFile);

class DebuggerState {
public:
    DebuggerState() = default;

    // Breakpoint management
    std::uint32_t AddBreakpoint(int inst, std::string_view file, std::uint32_t line,
                                std::uintptr_t resolvedCodePos = 0);
    bool RemoveBreakpoint(std::uint32_t id);
    void ClearBreakpoints();
    void ClearBreakpointsForInstance(int inst);
    std::vector<Breakpoint> ListBreakpoints() const;
    bool ResolveBreakpointAddress(std::uint32_t id, std::uintptr_t codePos);
    void InvalidateResolvedAddresses(int inst);
    bool HasUnresolvedBreakpoints(int inst) const;

    // Evaluates whether execution should pause at (inst, codePos, callDepth).
    // Optionally accepts resolvedFile/resolvedLine for unresolved breakpoints or line-level stepping,
    // and threadId (root thread localId) to keep stepping pinned to the stepped thread.
    BreakHit ShouldBreakAt(int inst, std::uintptr_t codePos, int callDepth,
                           std::string_view resolvedFile = {}, std::uint32_t resolvedLine = 0,
                           unsigned int threadId = 0u);

    // Pause / step state machine
    void EnterPause(int inst, std::uintptr_t codePos, int callDepth,
                    unsigned int localId, std::string_view file, std::uint32_t line,
                    unsigned int threadId = 0u);
    void ExitPause();
    bool IsPaused() const;
    bool IsResumeRequested() const;
    bool HasActiveStep() const;
    StepMode GetStepMode() const;
    PausedContext GetPausedContext() const;

    bool Continue();
    bool StepOver();
    bool StepInto();
    bool StepOut();
    void RequestEmergencyResume();

    // Callback registries (unified handle space for UnregisterTap / LmseDebugApi::UnregisterCallback)
    std::uint32_t RegisterBreakpointHitTap(LmseBreakpointHitCb cb, void* userData, std::uint32_t pluginId = 0u);
    std::uint32_t RegisterConsoleTap(LmseConsoleOutputCb cb, void* userData, std::uint32_t pluginId = 0u);
    std::uint32_t RegisterScriptReloadTap(LmseScriptReloadCb cb, void* userData, std::uint32_t pluginId = 0u);
    bool UnregisterConsoleTap(std::uint32_t handle);
    bool UnregisterScriptReloadTap(std::uint32_t handle);
    bool UnregisterTap(std::uint32_t handle);
    bool RemoveTapByHandle(std::uint32_t handle);
    void RemoveTapsForPlugin(std::uint32_t pluginId);
    void SetTapFaultCallback(TapFaultCallback cb);

    bool HasConsoleTaps() const;

    void DispatchBreakpointHit(int inst, std::uint32_t bpId, const char* file,
                               std::uint32_t line, std::uint32_t column);
    void DispatchConsoleOutput(int channel, const char* message);
    void DispatchScriptReload(int inst, const char* scriptPath, std::uint32_t reboundCount,
                              bool succeeded, const char* errorMessage);

    // Lifecycle teardown
    void OnMapShutdown(int inst);
    void ResetAll();

private:
    struct BpTapEntry {
        std::uint32_t handle = 0;
        std::uint32_t pluginId = 0;
        LmseBreakpointHitCb cb = nullptr;
        void* userData = nullptr;
    };

    struct ConsoleTapEntry {
        std::uint32_t handle = 0;
        std::uint32_t pluginId = 0;
        LmseConsoleOutputCb cb = nullptr;
        void* userData = nullptr;
    };

    struct ReloadTapEntry {
        std::uint32_t handle = 0;
        std::uint32_t pluginId = 0;
        LmseScriptReloadCb cb = nullptr;
        void* userData = nullptr;
    };

    void RefreshActiveFlagUnlocked();
    void RefreshConsoleTapFlagUnlocked();
    void HandleTapFault(std::uint32_t handle, std::uint32_t pluginId, const char* context,
                        unsigned long excCode, const void* excAddr);

    mutable std::mutex mutex_;
    std::vector<Breakpoint> breakpoints_;
    std::uint32_t next_bp_id_ = 1u;

    StepMode step_mode_ = StepMode::None;
    int step_inst_ = -1;
    int step_target_depth_ = 0;
    unsigned int step_thread_id_ = 0u;
    std::string step_origin_file_;
    std::uint32_t step_origin_line_ = 0u;

    std::uintptr_t skip_once_codepos_ = 0;
    int skip_once_inst_ = -1;
    std::uintptr_t last_paused_codepos_ = 0;
    std::string last_paused_file_;
    std::uint32_t last_paused_line_ = 0;

    std::atomic<bool> paused_{false};
    std::atomic<bool> resume_requested_{false};
    PausedContext paused_ctx_{};

    std::uint32_t next_tap_handle_ = 1u;
    std::vector<BpTapEntry> bp_taps_;
    std::vector<ConsoleTapEntry> console_taps_;
    std::vector<ReloadTapEntry> reload_taps_;
    std::atomic<std::uint32_t> console_tap_count_{0u};
    std::atomic<TapFaultCallback> tap_fault_cb_{nullptr};
};

DebuggerState& GlobalDebugger();

} // namespace se::debugger
