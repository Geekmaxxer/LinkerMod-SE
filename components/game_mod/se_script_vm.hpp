#pragma once

#include "cscr_main.h"
#include "cscr_vm.h"

#include <cstdint>
#include <string>
#include <vector>

struct gentity_s;

namespace se::vm {

constexpr int kVarUndefined = 0;
constexpr int kVarPointer = 1;
constexpr int kVarString = 2;
constexpr int kVarIString = 3;
constexpr int kVarVector = 4;
constexpr int kVarFloat = 5;
constexpr int kVarInteger = 6;
constexpr int kVarCodePos = 7;
constexpr int kVarPreCodePos = 8;
constexpr int kVarFunction = 9;
constexpr int kVarStack = 10;
constexpr int kVarAnimation = 11;

// Verified retail BlackOps.exe (0x00400000) script VM helpers
unsigned int GetNumParam(scriptInstance_t inst);
int GetType(unsigned int index, scriptInstance_t inst);
bool IsDefined(unsigned int index, scriptInstance_t inst);
int GetInt(unsigned int index, scriptInstance_t inst);
float GetFloat(unsigned int index, scriptInstance_t inst);
const char* GetString(unsigned int index, scriptInstance_t inst);
void GetVector(unsigned int index, float* outVec3, scriptInstance_t inst);
unsigned int GetFunc(unsigned int index, scriptInstance_t inst);
unsigned int GetObject(unsigned int index, scriptInstance_t inst);
scr_entref_t GetEntityRef(unsigned int index, scriptInstance_t inst);

void AddUndefined(scriptInstance_t inst);
void AddInt(int val, scriptInstance_t inst);
void AddBool(bool val, scriptInstance_t inst);
void AddFloat(float val, scriptInstance_t inst);
void AddString(const char* val, scriptInstance_t inst);
void AddConstString(unsigned int strVal, scriptInstance_t inst);
void AddVector(const float* vec3, scriptInstance_t inst);
void AddObject(unsigned int objId, scriptInstance_t inst);
void AddEntity(gentity_s* ent, scriptInstance_t inst);
void AddEntityNum(int entnum, unsigned int classnum, scriptInstance_t inst, unsigned short clientNum = 0);
void MakeArray(scriptInstance_t inst);
void AddArray(scriptInstance_t inst);
void AddArrayStringIndexed(unsigned int strVal, scriptInstance_t inst);
void ClearOutParams(scriptInstance_t inst);

unsigned short ExecThread(scriptInstance_t inst, int handle, unsigned int paramcount);
void ExecThreadReturn(scriptInstance_t inst, int handle, unsigned int paramcount);
unsigned short ExecEntThreadNum(scriptInstance_t inst, int entnum, unsigned int classnum,
                                int handle, unsigned int paramcount, unsigned short clientNum = 0);
void FreeThread(unsigned short handle, scriptInstance_t inst);

unsigned int LoadScript(scriptInstance_t inst, const char* filename);
int GetFunctionHandle(scriptInstance_t inst, const char* filename, const char* name);

unsigned int AllocThread(scriptInstance_t inst, unsigned int selfObjId);
unsigned int GetEntityId(scriptInstance_t inst, int entnum, unsigned int classnum, unsigned short clientNum = 0);
unsigned int GetObjectType(scriptInstance_t inst, unsigned int objId);
void RemoveRefToObject(scriptInstance_t inst, unsigned int id);
void AddRefToObject(scriptInstance_t inst, unsigned int id);

constexpr unsigned int kObjTypeObject = 0x11u;
constexpr unsigned int kObjTypeEntity = 0x13u;
constexpr unsigned int kObjTypeArray = 0x14u;
constexpr unsigned int kObjTypeStruct = 0x15u;

struct ChildVarEntry {
    bool isIntKey = false;
    bool isStringKey = false;
    int intKey = 0;
    std::uint32_t rawName = 0u;
    std::string stringKey;
    int valueType = kVarUndefined;
    VariableUnion u{};
};

bool ReadArrayOrStructChildren(scriptInstance_t inst, unsigned int parentId,
                               std::vector<ChildVarEntry>& outChildren);

unsigned int SL_GetString(const char* str, unsigned int user, scriptInstance_t inst);
const char* SL_ConvertToString(unsigned int strVal, scriptInstance_t inst);
void SL_RemoveRefToString(scriptInstance_t inst, unsigned int strVal);

void SV_GameSendServerCommand(int clientNum, int type, const char* text);
void CL_AddReliableCommand(int localClientNum, const char* cmd);
void SV_Cmd_ArgvBuffer(int arg, char* buffer, int bufferLength);
const char* SV_Cmd_ConcatArgs(int start);
void* Sys_GetValue(int valueIndex);

bool IsVmActive(scriptInstance_t inst);
const char* CodePosFromHandle(scriptInstance_t inst, unsigned int handle);
unsigned int HandleFromCodePos(scriptInstance_t inst, const char* codePos);

struct SavedValue {
    int type = kVarUndefined;
    VariableUnion u{};
    std::string owned_str;
    float owned_vec[3]{0.0f, 0.0f, 0.0f};
    bool valid = false;
};

SavedValue MakeIntValue(int v);
SavedValue MakeFloatValue(float v);
SavedValue MakeStringValue(const char* s);
SavedValue MakeVectorValue(const float* v3);
SavedValue MakeEntityValue(gentity_s* ent, scriptInstance_t inst);
SavedValue MakeUndefinedValue();

SavedValue CaptureStackParam(unsigned int index, scriptInstance_t inst);
void PushSavedValue(const SavedValue& val, scriptInstance_t inst);
void ReleaseSavedValue(SavedValue& val, scriptInstance_t inst);
void ReleaseSavedValues(std::vector<SavedValue>& vals, scriptInstance_t inst);

// Pushes args in reverse order (last arg first, param 0 last), executes callback,
// captures returned VariableValue into outRet, and leaves VM stack balanced.
bool ExecCallbackWithReturn(scriptInstance_t inst, unsigned int funcHandle,
                            const std::vector<SavedValue>& args, SavedValue& outRet);
bool ExecEntCallbackWithReturn(scriptInstance_t inst, scr_entref_t entref, unsigned int funcHandle,
                               const std::vector<SavedValue>& args, SavedValue& outRet);

void AddArrayKeyInt(const char* key, int val, scriptInstance_t inst);
void AddArrayKeyString(const char* key, const char* val, scriptInstance_t inst);

} // namespace se::vm
