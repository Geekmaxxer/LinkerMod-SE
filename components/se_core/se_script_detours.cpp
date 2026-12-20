#include "se_script_detours.hpp"

#include <array>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace se::detours {

extern "C" volatile std::uint8_t g_se_has_detours_flag[2] = {0, 0};

namespace {

struct HookLink {
    std::uint32_t handle = 0;
    std::uintptr_t hook_codepos = 0;
};

struct DetourChain {
    std::uintptr_t replacement_target = 0;
    std::vector<HookLink> hooks; // oldest -> newest; hooks.back() runs first

    bool Empty() const {
        return replacement_target == 0 && hooks.empty();
    }
};

struct InstanceDetours {
    std::unordered_map<std::uintptr_t, DetourChain> chains;
    std::unordered_map<std::uint32_t, std::uintptr_t> handle_to_orig;
    std::uintptr_t bypass_orig_pos = 0;
    std::uint32_t next_handle = 1;
};

struct DetourState {
    std::mutex mutex;
    std::array<InstanceDetours, 2> insts;
};

DetourState& State() {
    static DetourState s;
    return s;
}

bool ValidInst(int inst) {
    return inst == 0 || inst == 1;
}

void UpdateActiveFlagUnlocked(int inst, const InstanceDetours& id) {
    g_se_has_detours_flag[inst] = id.chains.empty() ? 0u : 1u;
}

} // namespace

bool ReplaceFunc(int inst, std::uintptr_t orig_pos, std::uintptr_t new_pos) {
    if (!ValidInst(inst) || !orig_pos || !new_pos || orig_pos == new_pos) {
        return false;
    }
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& id = st.insts[static_cast<std::size_t>(inst)];
    id.chains[orig_pos].replacement_target = new_pos;
    UpdateActiveFlagUnlocked(inst, id);
    return true;
}

std::uint32_t HookFunc(int inst, std::uintptr_t orig_pos, std::uintptr_t hook_pos) {
    if (!ValidInst(inst) || !orig_pos || !hook_pos || orig_pos == hook_pos) {
        return 0;
    }
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& id = st.insts[static_cast<std::size_t>(inst)];
    std::uint32_t handle = id.next_handle++;
    if (handle == 0) handle = id.next_handle++;

    auto& chain = id.chains[orig_pos];
    chain.hooks.push_back(HookLink{handle, hook_pos});
    id.handle_to_orig[handle] = orig_pos;
    UpdateActiveFlagUnlocked(inst, id);
    return handle;
}

bool UnhookFunc(int inst, std::uint32_t handle) {
    if (!ValidInst(inst) || handle == 0) {
        return false;
    }
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& id = st.insts[static_cast<std::size_t>(inst)];
    const auto h_it = id.handle_to_orig.find(handle);
    if (h_it == id.handle_to_orig.end()) {
        return false;
    }
    const std::uintptr_t orig_pos = h_it->second;
    id.handle_to_orig.erase(h_it);

    const auto c_it = id.chains.find(orig_pos);
    if (c_it != id.chains.end()) {
        auto& hooks = c_it->second.hooks;
        for (auto it = hooks.begin(); it != hooks.end(); ++it) {
            if (it->handle == handle) {
                hooks.erase(it);
                break;
            }
        }
        if (c_it->second.Empty()) {
            id.chains.erase(c_it);
        }
    }
    UpdateActiveFlagUnlocked(inst, id);
    return true;
}

NextTarget ResolveNextForHandle(int inst, std::uint32_t handle) {
    NextTarget out{};
    if (!ValidInst(inst) || handle == 0) {
        return out;
    }
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto& id = st.insts[static_cast<std::size_t>(inst)];
    const auto h_it = id.handle_to_orig.find(handle);
    if (h_it == id.handle_to_orig.end()) {
        return out;
    }
    const std::uintptr_t orig_pos = h_it->second;
    const auto c_it = id.chains.find(orig_pos);
    if (c_it == id.chains.end()) {
        return out;
    }
    const auto& chain = c_it->second;
    for (std::size_t i = 0; i < chain.hooks.size(); ++i) {
        if (chain.hooks[i].handle == handle) {
            if (i > 0) {
                out.target_pos = chain.hooks[i - 1].hook_codepos;
                out.bypass_orig_pos = 0;
                out.valid = true;
            } else if (chain.replacement_target != 0) {
                out.target_pos = chain.replacement_target;
                out.bypass_orig_pos = 0;
                out.valid = true;
            } else {
                out.target_pos = orig_pos;
                out.bypass_orig_pos = orig_pos;
                out.valid = true;
            }
            return out;
        }
    }
    return out;
}

NextTarget ResolveRawOriginal(int inst, std::uintptr_t orig_pos) {
    NextTarget out{};
    if (!ValidInst(inst) || !orig_pos) {
        return out;
    }
    out.target_pos = orig_pos;
    out.bypass_orig_pos = orig_pos;
    out.valid = true;
    return out;
}

void SetBypassNext(int inst, std::uintptr_t orig_pos) {
    if (!ValidInst(inst)) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.insts[static_cast<std::size_t>(inst)].bypass_orig_pos = orig_pos;
}

void ClearBypassNext(int inst) {
    if (!ValidInst(inst)) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.insts[static_cast<std::size_t>(inst)].bypass_orig_pos = 0;
}

std::uintptr_t ResolveVmCallTarget(int inst, std::uintptr_t codepos) {
    if (!ValidInst(inst) || !codepos) {
        return codepos;
    }
    if (g_se_has_detours_flag[inst] == 0u) {
        return codepos;
    }
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& id = st.insts[static_cast<std::size_t>(inst)];
    if (id.bypass_orig_pos != 0 && id.bypass_orig_pos == codepos) {
        id.bypass_orig_pos = 0;
        return codepos;
    }
    const auto it = id.chains.find(codepos);
    if (it == id.chains.end()) {
        return codepos;
    }
    if (!it->second.hooks.empty()) {
        return it->second.hooks.back().hook_codepos;
    }
    if (it->second.replacement_target != 0) {
        return it->second.replacement_target;
    }
    return codepos;
}

void ResetInstance(int inst) {
    if (!ValidInst(inst)) return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto& id = st.insts[static_cast<std::size_t>(inst)];
    id.chains.clear();
    id.handle_to_orig.clear();
    id.bypass_orig_pos = 0;
    id.next_handle = 1;
    g_se_has_detours_flag[inst] = 0u;
}

void ResetAll() {
    ResetInstance(0);
    ResetInstance(1);
}

std::size_t ActiveDetourCount(int inst) {
    if (!ValidInst(inst)) return 0;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto& id = st.insts[static_cast<std::size_t>(inst)];
    std::size_t total = 0;
    for (const auto& kv : id.chains) {
        total += kv.second.hooks.size();
        if (kv.second.replacement_target != 0) {
            ++total;
        }
    }
    return total;
}

} // namespace se::detours
