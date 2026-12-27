#include "se_debugger.hpp"

#include <algorithm>
#include <cctype>

namespace se::debugger {

extern "C" volatile std::uint8_t g_se_debugger_active = 0u;
extern "C" volatile std::uint8_t g_se_has_console_taps = 0u;

namespace {

bool ValidInst(int inst) {
    return inst == 0 || inst == 1;
}

std::string_view TrimAscii(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

bool PathsMatch(const std::string& bpFile, const std::string& resolvedNorm) {
    if (bpFile.empty() || resolvedNorm.empty()) return false;
    if (bpFile == resolvedNorm) return true;
    // Allow suffix match on path boundary (e.g. bp "w7_debug_probe.gsc" matches "scripts/zm/w7_debug_probe.gsc")
    if (resolvedNorm.size() > bpFile.size() &&
        resolvedNorm.ends_with(bpFile) &&
        resolvedNorm[resolvedNorm.size() - bpFile.size() - 1u] == '/') {
        return true;
    }
    if (bpFile.size() > resolvedNorm.size() &&
        bpFile.ends_with(resolvedNorm) &&
        bpFile[bpFile.size() - resolvedNorm.size() - 1u] == '/') {
        return true;
    }
    return false;
}

} // namespace

std::string NormalizeBreakpointFile(std::string_view rawFile) {
    std::string_view trimmed = TrimAscii(rawFile);
    std::string out;
    out.reserve(trimmed.size());
    for (char ch : trimmed) {
        if (ch == '\\') {
            out.push_back('/');
        } else {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
    }
    while (!out.empty() && out.front() == '/') {
        out.erase(out.begin());
    }
    return out;
}

void DebuggerState::RefreshActiveFlagUnlocked() {
    bool active = (step_mode_ != StepMode::None);
    if (!active) {
        for (const auto& bp : breakpoints_) {
            if (bp.enabled) {
                active = true;
                break;
            }
        }
    }
    g_se_debugger_active = active ? 1u : 0u;
}

void DebuggerState::RefreshConsoleTapFlagUnlocked() {
    const std::uint32_t cnt = static_cast<std::uint32_t>(console_taps_.size());
    console_tap_count_.store(cnt, std::memory_order_release);
    g_se_has_console_taps = (cnt > 0u) ? 1u : 0u;
}

std::uint32_t DebuggerState::AddBreakpoint(int inst, std::string_view file, std::uint32_t line,
                                           std::uintptr_t resolvedCodePos) {
    if (!ValidInst(inst) || line == 0u) return 0u;
    const std::string normFile = NormalizeBreakpointFile(file);
    if (normFile.empty()) return 0u;

    std::lock_guard<std::mutex> lock(mutex_);
    // Deduplicate identical (inst, file, line)
    for (auto& existing : breakpoints_) {
        if (existing.script_instance == inst && existing.line == line && existing.file == normFile) {
            existing.enabled = true;
            if (resolvedCodePos != 0) {
                existing.resolved_codepos = resolvedCodePos;
            }
            RefreshActiveFlagUnlocked();
            return existing.id;
        }
    }

    std::uint32_t id = next_bp_id_++;
    if (id == 0u) id = next_bp_id_++;

    Breakpoint bp{};
    bp.id = id;
    bp.script_instance = inst;
    bp.file = normFile;
    bp.line = line;
    bp.resolved_codepos = resolvedCodePos;
    bp.hit_count = 0u;
    bp.enabled = true;
    breakpoints_.push_back(std::move(bp));

    RefreshActiveFlagUnlocked();
    return id;
}

bool DebuggerState::RemoveBreakpoint(std::uint32_t id) {
    if (id == 0u) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = breakpoints_.begin(); it != breakpoints_.end(); ++it) {
        if (it->id == id) {
            breakpoints_.erase(it);
            RefreshActiveFlagUnlocked();
            return true;
        }
    }
    return false;
}

void DebuggerState::ClearBreakpoints() {
    std::lock_guard<std::mutex> lock(mutex_);
    breakpoints_.clear();
    RefreshActiveFlagUnlocked();
}

void DebuggerState::ClearBreakpointsForInstance(int inst) {
    if (!ValidInst(inst)) return;
    std::lock_guard<std::mutex> lock(mutex_);
    breakpoints_.erase(
        std::remove_if(breakpoints_.begin(), breakpoints_.end(),
                       [inst](const Breakpoint& bp) { return bp.script_instance == inst; }),
        breakpoints_.end());
    RefreshActiveFlagUnlocked();
}

std::vector<Breakpoint> DebuggerState::ListBreakpoints() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return breakpoints_;
}

bool DebuggerState::ResolveBreakpointAddress(std::uint32_t id, std::uintptr_t codePos) {
    if (id == 0u) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& bp : breakpoints_) {
        if (bp.id == id) {
            bp.resolved_codepos = codePos;
            return true;
        }
    }
    return false;
}

void DebuggerState::InvalidateResolvedAddresses(int inst) {
    if (!ValidInst(inst)) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& bp : breakpoints_) {
        if (bp.script_instance == inst) {
            bp.resolved_codepos = 0;
        }
    }
}

bool DebuggerState::HasUnresolvedBreakpoints(int inst) const {
    if (!ValidInst(inst)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& bp : breakpoints_) {
        if (bp.enabled && bp.script_instance == inst && bp.resolved_codepos == 0) {
            return true;
        }
    }
    return false;
}

BreakHit DebuggerState::ShouldBreakAt(int inst, std::uintptr_t codePos, int callDepth,
                                      std::string_view resolvedFile, std::uint32_t resolvedLine) {
    BreakHit hit{};
    if (g_se_debugger_active == 0u || !ValidInst(inst) || codePos == 0) {
        return hit;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    const bool hasLocation = (!resolvedFile.empty() && resolvedLine > 0u);
    const std::string normResolved = hasLocation ? NormalizeBreakpointFile(resolvedFile) : std::string{};

    // 1. Check one-shot skip after Continue on the exact paused codePos
    const bool skipBpHere = (skip_once_codepos_ != 0 && skip_once_inst_ == inst && skip_once_codepos_ == codePos);
    if (skip_once_codepos_ != 0 && skip_once_inst_ == inst && skip_once_codepos_ != codePos) {
        skip_once_codepos_ = 0;
        skip_once_inst_ = -1;
    }

    // 2. Check explicit breakpoints first (takes precedence so hit_count increments accurately)
    if (!skipBpHere) {
        for (auto& bp : breakpoints_) {
            if (!bp.enabled || bp.script_instance != inst) continue;
            bool matched = false;
            if (bp.resolved_codepos != 0 && bp.resolved_codepos == codePos) {
                matched = true;
            } else if (hasLocation && bp.line == resolvedLine && PathsMatch(bp.file, normResolved)) {
                matched = true;
                if (bp.resolved_codepos == 0) {
                    bp.resolved_codepos = codePos;
                }
            }
            if (matched) {
                ++bp.hit_count;
                step_mode_ = StepMode::None;
                step_inst_ = -1;
                hit.should_break = true;
                hit.breakpoint_id = bp.id;
                hit.is_step_hit = false;
                RefreshActiveFlagUnlocked();
                return hit;
            }
        }
    }

    // 3. Check step state machine
    if (step_mode_ != StepMode::None && (step_inst_ < 0 || step_inst_ == inst)) {
        const bool movedPos = (codePos != last_paused_codepos_);
        bool movedLine = movedPos;
        if (hasLocation && !last_paused_file_.empty() && last_paused_line_ > 0u) {
            movedLine = (resolvedLine != last_paused_line_) || (normResolved != last_paused_file_);
        }

        bool stepTriggered = false;
        switch (step_mode_) {
        case StepMode::StepInto:
            stepTriggered = movedPos && movedLine;
            break;
        case StepMode::StepOver:
            stepTriggered = (callDepth <= step_target_depth_) && movedPos && movedLine;
            break;
        case StepMode::StepOut:
            stepTriggered = (callDepth < step_target_depth_);
            break;
        case StepMode::None:
        default:
            break;
        }

        if (stepTriggered) {
            step_mode_ = StepMode::None;
            step_inst_ = -1;
            hit.should_break = true;
            hit.breakpoint_id = 0u;
            hit.is_step_hit = true;
            RefreshActiveFlagUnlocked();
            return hit;
        }
    }

    return hit;
}

void DebuggerState::EnterPause(int inst, std::uintptr_t codePos, int callDepth,
                               unsigned int localId, std::string_view file, std::uint32_t line) {
    std::lock_guard<std::mutex> lock(mutex_);
    paused_ctx_.paused = true;
    paused_ctx_.script_instance = inst;
    paused_ctx_.codepos = codePos;
    paused_ctx_.call_depth = callDepth;
    paused_ctx_.local_id = localId;
    paused_ctx_.file = NormalizeBreakpointFile(file);
    paused_ctx_.line = line;

    last_paused_codepos_ = codePos;
    last_paused_file_ = paused_ctx_.file;
    last_paused_line_ = line;

    resume_requested_.store(false, std::memory_order_release);
    paused_.store(true, std::memory_order_release);
}

void DebuggerState::ExitPause() {
    std::lock_guard<std::mutex> lock(mutex_);
    paused_ctx_.paused = false;
    paused_.store(false, std::memory_order_release);
    resume_requested_.store(false, std::memory_order_release);
    RefreshActiveFlagUnlocked();
}

bool DebuggerState::IsPaused() const {
    return paused_.load(std::memory_order_acquire);
}

bool DebuggerState::IsResumeRequested() const {
    return resume_requested_.load(std::memory_order_acquire);
}

bool DebuggerState::HasActiveStep() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return step_mode_ != StepMode::None;
}

StepMode DebuggerState::GetStepMode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return step_mode_;
}

PausedContext DebuggerState::GetPausedContext() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return paused_ctx_;
}

bool DebuggerState::Continue() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!paused_.load(std::memory_order_acquire)) {
        return false;
    }
    step_mode_ = StepMode::None;
    step_inst_ = -1;
    skip_once_codepos_ = paused_ctx_.codepos;
    skip_once_inst_ = paused_ctx_.script_instance;
    RefreshActiveFlagUnlocked();
    resume_requested_.store(true, std::memory_order_release);
    return true;
}

bool DebuggerState::StepOver() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!paused_.load(std::memory_order_acquire)) {
        return false;
    }
    step_mode_ = StepMode::StepOver;
    step_inst_ = paused_ctx_.script_instance;
    step_target_depth_ = paused_ctx_.call_depth;
    skip_once_codepos_ = paused_ctx_.codepos;
    skip_once_inst_ = paused_ctx_.script_instance;
    RefreshActiveFlagUnlocked();
    resume_requested_.store(true, std::memory_order_release);
    return true;
}

bool DebuggerState::StepInto() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!paused_.load(std::memory_order_acquire)) {
        return false;
    }
    step_mode_ = StepMode::StepInto;
    step_inst_ = paused_ctx_.script_instance;
    step_target_depth_ = paused_ctx_.call_depth;
    skip_once_codepos_ = paused_ctx_.codepos;
    skip_once_inst_ = paused_ctx_.script_instance;
    RefreshActiveFlagUnlocked();
    resume_requested_.store(true, std::memory_order_release);
    return true;
}

bool DebuggerState::StepOut() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!paused_.load(std::memory_order_acquire)) {
        return false;
    }
    step_mode_ = StepMode::StepOut;
    step_inst_ = paused_ctx_.script_instance;
    step_target_depth_ = paused_ctx_.call_depth;
    skip_once_codepos_ = paused_ctx_.codepos;
    skip_once_inst_ = paused_ctx_.script_instance;
    RefreshActiveFlagUnlocked();
    resume_requested_.store(true, std::memory_order_release);
    return true;
}

void DebuggerState::RequestEmergencyResume() {
    std::lock_guard<std::mutex> lock(mutex_);
    step_mode_ = StepMode::None;
    step_inst_ = -1;
    skip_once_codepos_ = paused_ctx_.codepos;
    skip_once_inst_ = paused_ctx_.script_instance;
    RefreshActiveFlagUnlocked();
    resume_requested_.store(true, std::memory_order_release);
}

std::uint32_t DebuggerState::RegisterBreakpointHitTap(LmseBreakpointHitCb cb, void* userData) {
    if (!cb) return 0u;
    std::lock_guard<std::mutex> lock(mutex_);
    std::uint32_t h = next_tap_handle_++;
    if (h == 0u) h = next_tap_handle_++;
    bp_taps_.push_back(BpTapEntry{h, cb, userData});
    return h;
}

std::uint32_t DebuggerState::RegisterConsoleTap(LmseConsoleOutputCb cb, void* userData) {
    if (!cb) return 0u;
    std::lock_guard<std::mutex> lock(mutex_);
    std::uint32_t h = next_tap_handle_++;
    if (h == 0u) h = next_tap_handle_++;
    console_taps_.push_back(ConsoleTapEntry{h, cb, userData});
    RefreshConsoleTapFlagUnlocked();
    return h;
}

std::uint32_t DebuggerState::RegisterScriptReloadTap(LmseScriptReloadCb cb, void* userData) {
    if (!cb) return 0u;
    std::lock_guard<std::mutex> lock(mutex_);
    std::uint32_t h = next_tap_handle_++;
    if (h == 0u) h = next_tap_handle_++;
    reload_taps_.push_back(ReloadTapEntry{h, cb, userData});
    return h;
}

bool DebuggerState::UnregisterConsoleTap(std::uint32_t handle) {
    if (handle == 0u) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = console_taps_.begin(); it != console_taps_.end(); ++it) {
        if (it->handle == handle) {
            console_taps_.erase(it);
            RefreshConsoleTapFlagUnlocked();
            return true;
        }
    }
    return false;
}

bool DebuggerState::UnregisterScriptReloadTap(std::uint32_t handle) {
    if (handle == 0u) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = reload_taps_.begin(); it != reload_taps_.end(); ++it) {
        if (it->handle == handle) {
            reload_taps_.erase(it);
            return true;
        }
    }
    return false;
}

bool DebuggerState::UnregisterTap(std::uint32_t handle) {
    if (handle == 0u) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = bp_taps_.begin(); it != bp_taps_.end(); ++it) {
        if (it->handle == handle) {
            bp_taps_.erase(it);
            return true;
        }
    }
    for (auto it = console_taps_.begin(); it != console_taps_.end(); ++it) {
        if (it->handle == handle) {
            console_taps_.erase(it);
            RefreshConsoleTapFlagUnlocked();
            return true;
        }
    }
    for (auto it = reload_taps_.begin(); it != reload_taps_.end(); ++it) {
        if (it->handle == handle) {
            reload_taps_.erase(it);
            return true;
        }
    }
    return false;
}

bool DebuggerState::HasConsoleTaps() const {
    return console_tap_count_.load(std::memory_order_acquire) > 0u;
}

void DebuggerState::DispatchBreakpointHit(int inst, std::uint32_t bpId, const char* file,
                                          std::uint32_t line, std::uint32_t column) {
    std::vector<BpTapEntry> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (bp_taps_.empty()) return;
        snapshot = bp_taps_;
    }
    const char* safeFile = file ? file : "";
    for (const auto& tap : snapshot) {
        if (tap.cb) {
            tap.cb(static_cast<int32_t>(inst), bpId, safeFile, line, column, tap.userData);
        }
    }
}

void DebuggerState::DispatchConsoleOutput(int channel, const char* message) {
    if (!message || !HasConsoleTaps()) return;
    thread_local bool inConsoleDispatch = false;
    if (inConsoleDispatch) return;

    std::vector<ConsoleTapEntry> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (console_taps_.empty()) return;
        snapshot = console_taps_;
    }

    inConsoleDispatch = true;
    for (const auto& tap : snapshot) {
        if (tap.cb) {
            tap.cb(static_cast<int32_t>(channel), message, tap.userData);
        }
    }
    inConsoleDispatch = false;
}

void DebuggerState::DispatchScriptReload(int inst, const char* scriptPath, std::uint32_t reboundCount,
                                         bool succeeded, const char* errorMessage) {
    std::vector<ReloadTapEntry> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (reload_taps_.empty()) return;
        snapshot = reload_taps_;
    }
    const char* safePath = scriptPath ? scriptPath : "";
    const char* safeErr = errorMessage ? errorMessage : "";
    for (const auto& tap : snapshot) {
        if (tap.cb) {
            tap.cb(static_cast<int32_t>(inst), safePath, reboundCount,
                   succeeded ? 1 : 0, safeErr, tap.userData);
        }
    }
}

void DebuggerState::OnMapShutdown(int inst) {
    if (!ValidInst(inst)) return;
    std::lock_guard<std::mutex> lock(mutex_);

    if (paused_.load(std::memory_order_acquire) && paused_ctx_.script_instance == inst) {
        resume_requested_.store(true, std::memory_order_release);
    }
    if (step_inst_ == inst) {
        step_mode_ = StepMode::None;
        step_inst_ = -1;
    }
    if (skip_once_inst_ == inst) {
        skip_once_codepos_ = 0;
        skip_once_inst_ = -1;
    }
    for (auto& bp : breakpoints_) {
        if (bp.script_instance == inst) {
            bp.resolved_codepos = 0;
        }
    }
    RefreshActiveFlagUnlocked();
}

void DebuggerState::ResetAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    breakpoints_.clear();
    next_bp_id_ = 1u;
    step_mode_ = StepMode::None;
    step_inst_ = -1;
    step_target_depth_ = 0;
    skip_once_codepos_ = 0;
    skip_once_inst_ = -1;
    last_paused_codepos_ = 0;
    last_paused_file_.clear();
    last_paused_line_ = 0;
    paused_ctx_ = {};
    paused_.store(false, std::memory_order_release);
    resume_requested_.store(false, std::memory_order_release);
    bp_taps_.clear();
    console_taps_.clear();
    reload_taps_.clear();
    next_tap_handle_ = 1u;
    g_se_debugger_active = 0u;
    RefreshConsoleTapFlagUnlocked();
}

DebuggerState& GlobalDebugger() {
    static DebuggerState instance;
    return instance;
}

} // namespace se::debugger
