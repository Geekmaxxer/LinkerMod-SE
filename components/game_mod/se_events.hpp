#pragma once

struct gentity_s;
struct weaponParms;

void SE_InstallEventHooks();

// Direct notifications invoked from existing LinkerMod hooks (no duplicate detours)
void SE_NotifyDvarChanged(const char* dvarName, const char* oldValue, const char* newValue);
void SE_NotifyPerkChange(gentity_s* player, const char* perkName, bool granted);
void SE_NotifyWeaponFire(gentity_s* attacker, const weaponParms* wp);
void SE_NotifyMantleEvent(gentity_s* player, bool started, const float* startPos, const float* endPos);

// Co-op Server <-> Client reliable message bus helpers
bool SE_SendNetMessageToClient(int clientNum, const char* channel, const char* payload);
bool SE_SendNetMessageToServer(const char* channel, const char* payload);
bool SE_HandleServerCommand(int cmd);
