#pragma once

#include <cstddef>
#include <cstdint>

namespace se::detours {

// Fast 1-byte per-instance active flag read directly from x86 inline asm at 0x008AAEA3.
extern "C" volatile std::uint8_t g_se_has_detours_flag[2];

struct NextTarget {
    std::uintptr_t target_pos = 0;
    std::uintptr_t bypass_orig_pos = 0;
    bool valid = false;
};

bool ReplaceFunc(int inst, std::uintptr_t orig_pos, std::uintptr_t new_pos);
std::uint32_t HookFunc(int inst, std::uintptr_t orig_pos, std::uintptr_t hook_pos);
bool UnhookFunc(int inst, std::uint32_t handle);

NextTarget ResolveNextForHandle(int inst, std::uint32_t handle);
NextTarget ResolveRawOriginal(int inst, std::uintptr_t orig_pos);

void SetBypassNext(int inst, std::uintptr_t orig_pos);
void ClearBypassNext(int inst);

std::uintptr_t ResolveVmCallTarget(int inst, std::uintptr_t codepos);

void ResetInstance(int inst);
void ResetAll();
std::size_t ActiveDetourCount(int inst);

} // namespace se::detours
