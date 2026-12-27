#include "stdafx.h"
#include "se_script_vm.hpp"

#include <cstring>

namespace se::vm {
namespace {

using GetNumParam_t = unsigned int(__cdecl*)(scriptInstance_t);
using GetType_t = int(__cdecl*)(unsigned int, scriptInstance_t);
using IsDefined_t = int(__cdecl*)(unsigned int, scriptInstance_t);
using GetInt_t = int(__cdecl*)(unsigned int, scriptInstance_t);
using GetFloat_t = float(__cdecl*)(unsigned int, scriptInstance_t);
using GetString_t = const char*(__cdecl*)(unsigned int, scriptInstance_t);
using GetVector_t = void(__cdecl*)(unsigned int, float*, scriptInstance_t);
using GetFunc_t = unsigned int(__cdecl*)(unsigned int, scriptInstance_t);
using GetObject_t = unsigned int(__cdecl*)(unsigned int, scriptInstance_t);
using GetEntityRef_t = scr_entref_t*(__cdecl*)(scr_entref_t*, unsigned int, scriptInstance_t);

using AddUndefined_t = void(__cdecl*)(scriptInstance_t);
using AddInt_t = void(__cdecl*)(int, scriptInstance_t);
using AddFloat_t = void(__cdecl*)(float, scriptInstance_t);
using AddString_t = void(__cdecl*)(const char*, scriptInstance_t);
using AddConstString_t = void(__cdecl*)(unsigned int, scriptInstance_t);
using AddVector_t = void(__cdecl*)(const float*, scriptInstance_t);
using AddObject_t = void(__cdecl*)(unsigned int, scriptInstance_t);
using AddEntity_t = void(__cdecl*)(gentity_s*, scriptInstance_t);
using AddEntityNum_t = void(__cdecl*)(int, unsigned int, scriptInstance_t, unsigned short);
using MakeArray_t = void(__cdecl*)(scriptInstance_t);
using AddArray_t = void(__cdecl*)(scriptInstance_t);
using AddArrayStringIndexed_t = void(__cdecl*)(unsigned int, scriptInstance_t);
using ClearOutParams_t = void(__cdecl*)(scriptInstance_t);

using ExecThread_t = unsigned short(__cdecl*)(scriptInstance_t, int, unsigned int);
using ExecThreadReturn_t = void(__cdecl*)(scriptInstance_t, int, unsigned int);
using ExecEntThreadNum_t = unsigned short(__cdecl*)(scriptInstance_t, int, unsigned int, int, unsigned int, unsigned short);
using FreeThread_t = void(__cdecl*)(unsigned short, scriptInstance_t);

using LoadScript_t = unsigned int(__cdecl*)(scriptInstance_t, const char*);
using GetFunctionHandle_t = int(__cdecl*)(scriptInstance_t, const char*, const char*);

using AllocThread_t = unsigned int(__cdecl*)(scriptInstance_t, unsigned int);
using GetEntityId_t = unsigned int(__cdecl*)(scriptInstance_t, int, unsigned int, unsigned short);
using GetObjectType_t = unsigned int(__cdecl*)(scriptInstance_t, unsigned int);
using RemoveRefToObject_t = void(__cdecl*)(scriptInstance_t, unsigned int);
using VM_Execute_t = unsigned int(__cdecl*)(scriptInstance_t, unsigned int, const char*, unsigned int);
using Sys_Milliseconds_t = int(__cdecl*)();

using SL_GetString_t = unsigned int(__cdecl*)(const char*, unsigned int, scriptInstance_t);
using SL_ConvertToString_t = const char*(__cdecl*)(unsigned int, scriptInstance_t);
using SL_RemoveRefToString_t = void(__cdecl*)(scriptInstance_t, unsigned int);

using SV_GameSendServerCommand_t = void(__cdecl*)(int, int, const char*);
using CL_AddReliableCommand_t = void(__cdecl*)(int, const char*);
using SV_Cmd_ArgvBuffer_t = void(__cdecl*)(int, char*, int);
using SV_Cmd_ConcatArgs_t = const char*(__cdecl*)(int);
using Sys_GetValue_t = void*(__cdecl*)(int);

const auto kGetNumParam = reinterpret_cast<GetNumParam_t>(0x005C6DA0u);
const auto kGetType = reinterpret_cast<GetType_t>(0x0043FAD0u);
const auto kIsDefined = reinterpret_cast<IsDefined_t>(0x005F9B80u);
const auto kGetInt = reinterpret_cast<GetInt_t>(0x004C1BB0u);
const auto kGetFloat = reinterpret_cast<GetFloat_t>(0x00473380u);
const auto kGetString = reinterpret_cast<GetString_t>(0x00567CB0u);
const auto kGetVector = reinterpret_cast<GetVector_t>(0x00462860u);
const auto kGetFunc = reinterpret_cast<GetFunc_t>(0x0043EFF0u);
const auto kGetObject = reinterpret_cast<GetObject_t>(0x005C72C0u);
const auto kGetEntityRef = reinterpret_cast<GetEntityRef_t>(0x00577DC0u);

const auto kAddUndefined = reinterpret_cast<AddUndefined_t>(0x004A2A20u);
const auto kAddInt = reinterpret_cast<AddInt_t>(0x0045DBB0u);
const auto kAddFloat = reinterpret_cast<AddFloat_t>(0x0065E540u);
const auto kAddString = reinterpret_cast<AddString_t>(0x005FD1F0u);
const auto kAddConstString = reinterpret_cast<AddConstString_t>(0x0068A130u);
const auto kAddVector = reinterpret_cast<AddVector_t>(0x00432940u);
const auto kAddObject = reinterpret_cast<AddObject_t>(0x0054DCF0u);
const auto kAddEntity = reinterpret_cast<AddEntity_t>(0x005DFC20u);
const auto kAddEntityNum = reinterpret_cast<AddEntityNum_t>(0x00433AF0u);
const auto kMakeArray = reinterpret_cast<MakeArray_t>(0x005C86D0u);
const auto kAddArray = reinterpret_cast<AddArray_t>(0x004F1F00u);
const auto kAddArrayStringIndexed = reinterpret_cast<AddArrayStringIndexed_t>(0x005B32A0u);
const auto kClearOutParams = reinterpret_cast<ClearOutParams_t>(0x00654D10u);

const auto kExecThread = reinterpret_cast<ExecThread_t>(0x005598E0u);
const auto kExecThreadReturn = reinterpret_cast<ExecThreadReturn_t>(0x00589720u);
const auto kExecEntThreadNum = reinterpret_cast<ExecEntThreadNum_t>(0x00669310u);
const auto kFreeThread = reinterpret_cast<FreeThread_t>(0x005DE2C0u);

const auto kLoadScript = reinterpret_cast<LoadScript_t>(0x00661AF0u);
const auto kGetFunctionHandle = reinterpret_cast<GetFunctionHandle_t>(0x004E3470u);

const auto kAllocThread = reinterpret_cast<AllocThread_t>(0x0069E140u);
const auto kGetEntityId = reinterpret_cast<GetEntityId_t>(0x004B7050u);
const auto kGetObjectType = reinterpret_cast<GetObjectType_t>(0x00584100u);
const auto kRemoveRefToObject = reinterpret_cast<RemoveRefToObject_t>(0x005517B0u);
const auto kVM_Execute = reinterpret_cast<VM_Execute_t>(0x008ACE60u);
const auto kSys_Milliseconds = reinterpret_cast<Sys_Milliseconds_t>(0x0062EF60u);

const auto kSL_GetString = reinterpret_cast<SL_GetString_t>(0x00463130u);
const auto kSL_ConvertToString = reinterpret_cast<SL_ConvertToString_t>(0x00687530u);
const auto kSL_RemoveRefToString = reinterpret_cast<SL_RemoveRefToString_t>(0x00545370u);

const auto kSV_GameSendServerCommand = reinterpret_cast<SV_GameSendServerCommand_t>(0x00543CF0u);
const auto kCL_AddReliableCommand = reinterpret_cast<CL_AddReliableCommand_t>(0x00669270u);
const auto kSV_Cmd_ArgvBuffer = reinterpret_cast<SV_Cmd_ArgvBuffer_t>(0x004DF5A0u);
const auto kSV_Cmd_ConcatArgs = reinterpret_cast<SV_Cmd_ConcatArgs_t>(0x004FB210u);
const auto kSys_GetValue = reinterpret_cast<Sys_GetValue_t>(0x0067D4F0u);

constexpr std::uintptr_t kScrVarGlobAddr = 0x032C8580u;
constexpr std::uintptr_t kScrVmPubAddr = 0x032C8738u;
constexpr std::size_t kScrVmPubStride = 0x4320u;

inline std::uint32_t& VmOutParamCount(scriptInstance_t inst) {
    return *reinterpret_cast<std::uint32_t*>(kScrVmPubAddr + static_cast<std::size_t>(inst) * kScrVmPubStride + 0x18u);
}

inline std::uint32_t& VmInParamCount(scriptInstance_t inst) {
    return *reinterpret_cast<std::uint32_t*>(kScrVmPubAddr + static_cast<std::size_t>(inst) * kScrVmPubStride + 0x1Cu);
}

inline VariableValue*& VmTop(scriptInstance_t inst) {
    return *reinterpret_cast<VariableValue**>(kScrVmPubAddr + static_cast<std::size_t>(inst) * kScrVmPubStride + 0x10u);
}

inline VariableValue* VmMaxStack(scriptInstance_t inst) {
    return *reinterpret_cast<VariableValue* const*>(kScrVmPubAddr + static_cast<std::size_t>(inst) * kScrVmPubStride + 0x04u);
}

void PushFunctionPointer(const char* codePos, scriptInstance_t inst) {
    ClearOutParams(inst);
    VariableValue*& top = VmTop(inst);
    if (top == VmMaxStack(inst)) {
        return;
    }
    ++top;
    ++VmOutParamCount(inst);
    top->type = kVarFunction;
    top->u.codePosValue = codePos;
}

} // namespace

unsigned int GetNumParam(scriptInstance_t inst) { return kGetNumParam(inst); }
int GetType(unsigned int index, scriptInstance_t inst) { return kGetType(index, inst); }
bool IsDefined(unsigned int index, scriptInstance_t inst) { return kIsDefined(index, inst) != 0; }
int GetInt(unsigned int index, scriptInstance_t inst) { return kGetInt(index, inst); }
float GetFloat(unsigned int index, scriptInstance_t inst) { return kGetFloat(index, inst); }
const char* GetString(unsigned int index, scriptInstance_t inst) { return kGetString(index, inst); }
void GetVector(unsigned int index, float* outVec3, scriptInstance_t inst) { kGetVector(index, outVec3, inst); }
unsigned int GetFunc(unsigned int index, scriptInstance_t inst) { return kGetFunc(index, inst); }
unsigned int GetObject(unsigned int index, scriptInstance_t inst) { return kGetObject(index, inst); }
scr_entref_t GetEntityRef(unsigned int index, scriptInstance_t inst) {
    scr_entref_t out{};
    kGetEntityRef(&out, index, inst);
    return out;
}

void AddUndefined(scriptInstance_t inst) { kAddUndefined(inst); }
void AddInt(int val, scriptInstance_t inst) { kAddInt(val, inst); }
void AddBool(bool val, scriptInstance_t inst) { kAddInt(val ? 1 : 0, inst); }
void AddFloat(float val, scriptInstance_t inst) { kAddFloat(val, inst); }
void AddString(const char* val, scriptInstance_t inst) { kAddString(val ? val : "", inst); }
void AddConstString(unsigned int strVal, scriptInstance_t inst) { kAddConstString(strVal, inst); }
void AddVector(const float* vec3, scriptInstance_t inst) { kAddVector(vec3, inst); }
void AddObject(unsigned int objId, scriptInstance_t inst) { kAddObject(objId, inst); }
void AddEntity(gentity_s* ent, scriptInstance_t inst) { kAddEntity(ent, inst); }
void AddEntityNum(int entnum, unsigned int classnum, scriptInstance_t inst, unsigned short clientNum) {
    kAddEntityNum(entnum, classnum, inst, clientNum);
}
void MakeArray(scriptInstance_t inst) { kMakeArray(inst); }
void AddArray(scriptInstance_t inst) { kAddArray(inst); }
void AddArrayStringIndexed(unsigned int strVal, scriptInstance_t inst) { kAddArrayStringIndexed(strVal, inst); }
void ClearOutParams(scriptInstance_t inst) { kClearOutParams(inst); }

unsigned short ExecThread(scriptInstance_t inst, int handle, unsigned int paramcount) {
    return kExecThread(inst, handle, paramcount);
}
void ExecThreadReturn(scriptInstance_t inst, int handle, unsigned int paramcount) {
    kExecThreadReturn(inst, handle, paramcount);
}
unsigned short ExecEntThreadNum(scriptInstance_t inst, int entnum, unsigned int classnum,
                                int handle, unsigned int paramcount, unsigned short clientNum) {
    return kExecEntThreadNum(inst, entnum, classnum, handle, paramcount, clientNum);
}
void FreeThread(unsigned short handle, scriptInstance_t inst) { kFreeThread(handle, inst); }

unsigned int LoadScript(scriptInstance_t inst, const char* filename) { return kLoadScript(inst, filename); }
int GetFunctionHandle(scriptInstance_t inst, const char* filename, const char* name) {
    return kGetFunctionHandle(inst, filename, name);
}

unsigned int AllocThread(scriptInstance_t inst, unsigned int selfObjId) { return kAllocThread(inst, selfObjId); }
unsigned int GetEntityId(scriptInstance_t inst, int entnum, unsigned int classnum, unsigned short clientNum) {
    return kGetEntityId(inst, entnum, classnum, clientNum);
}
unsigned int GetObjectType(scriptInstance_t inst, unsigned int objId) {
    if (!IsVmActive(inst) || objId == 0) return 0;
    return kGetObjectType(inst, objId);
}
void RemoveRefToObject(scriptInstance_t inst, unsigned int id) { kRemoveRefToObject(inst, id); }

bool ReadArrayOrStructChildren(scriptInstance_t inst, unsigned int parentId,
                               std::vector<ChildVarEntry>& outChildren) {
    outChildren.clear();
    if ((inst != SCRIPTINSTANCE_SERVER && inst != SCRIPTINSTANCE_CLIENT) ||
        parentId == 0 || gScrVarPub[inst].programBuffer == nullptr) return false;
    const auto* varBase = *reinterpret_cast<const std::uint8_t* const*>(
        kScrVarGlobAddr + static_cast<std::size_t>(inst) * 0x80u);
    if (!varBase) return false;

    const std::uint32_t childBaseIdx = (inst == SCRIPTINSTANCE_SERVER) ? 0x6000u : 0x4002u;
    const std::uint32_t objKeyLimit = (inst == SCRIPTINSTANCE_SERVER) ? 0x15FFEu : 0x14000u;

    std::uint16_t pos = *reinterpret_cast<const std::uint16_t*>(
        varBase + static_cast<std::size_t>(parentId) * 16u + 0x1Eu);

    std::size_t guard = 0;
    while (pos != 0 && guard < 4096u) {
        ++guard;
        const std::uint8_t* child = varBase + static_cast<std::size_t>(childBaseIdx + pos) * 16u;
        const std::uint32_t word8 = *reinterpret_cast<const std::uint32_t*>(child + 0x08u);
        const int valType = static_cast<int>(word8 & 0x1Fu);
        const std::uint32_t name = word8 >> 8;

        ChildVarEntry entry{};
        entry.rawName = name;
        entry.valueType = valType;
        std::memcpy(&entry.u, child + 0x04u, sizeof(VariableUnion));

        if (name < 0x10000u) {
            const char* kstr = SL_ConvertToString(name, inst);
            entry.isStringKey = true;
            entry.stringKey = kstr ? kstr : "";
        } else if (name >= objKeyLimit) {
            entry.isIntKey = true;
            entry.intKey = static_cast<int>(name - 0x800000u);
        } else {
            entry.isStringKey = true;
            entry.stringKey = std::to_string(name - 0x10000u);
        }

        outChildren.push_back(std::move(entry));

        const std::uint16_t nextSlot = *reinterpret_cast<const std::uint16_t*>(child + 0x0Eu);
        if (nextSlot == 0) break;
        pos = *reinterpret_cast<const std::uint16_t*>(
            varBase + static_cast<std::size_t>(childBaseIdx + nextSlot) * 16u);
    }
    return true;
}

void AddRefToObject(scriptInstance_t inst, unsigned int id) {
    if (!id) return;
    auto* varBase = *reinterpret_cast<std::uint8_t**>(kScrVarGlobAddr + static_cast<std::size_t>(inst) * 0x80u);
    if (!varBase) return;
    auto* refCount = reinterpret_cast<std::uint16_t*>(varBase + static_cast<std::size_t>(id) * 16u + 0x14u);
    ++(*refCount);
}

unsigned int SL_GetString(const char* str, unsigned int user, scriptInstance_t inst) {
    return kSL_GetString(str ? str : "", user, inst);
}
const char* SL_ConvertToString(unsigned int strVal, scriptInstance_t inst) {
    return kSL_ConvertToString(strVal, inst);
}
void SL_RemoveRefToString(scriptInstance_t inst, unsigned int strVal) {
    kSL_RemoveRefToString(inst, strVal);
}

void SV_GameSendServerCommand(int clientNum, int type, const char* text) {
    kSV_GameSendServerCommand(clientNum, type, text ? text : "");
}
void CL_AddReliableCommand(int localClientNum, const char* cmd) {
    kCL_AddReliableCommand(localClientNum, cmd ? cmd : "");
}
void SV_Cmd_ArgvBuffer(int arg, char* buffer, int bufferLength) {
    kSV_Cmd_ArgvBuffer(arg, buffer, bufferLength);
}
const char* SV_Cmd_ConcatArgs(int start) {
    return kSV_Cmd_ConcatArgs(start);
}
void* Sys_GetValue(int valueIndex) {
    return kSys_GetValue(valueIndex);
}

bool IsVmActive(scriptInstance_t inst) {
    if (inst != SCRIPTINSTANCE_SERVER && inst != SCRIPTINSTANCE_CLIENT) return false;
    const auto& vp = gScrVarPub[inst];
    return vp.programBuffer != nullptr && vp.endScriptBuffer != nullptr && vp.endScriptBuffer > vp.programBuffer;
}

const char* CodePosFromHandle(scriptInstance_t inst, unsigned int handle) {
    if (!IsVmActive(inst) || handle == 0) return nullptr;
    const char* pos = gScrVarPub[inst].programBuffer + handle;
    if (pos < gScrVarPub[inst].programBuffer || pos >= gScrVarPub[inst].endScriptBuffer) {
        return nullptr;
    }
    return pos;
}

unsigned int HandleFromCodePos(scriptInstance_t inst, const char* codePos) {
    if (!IsVmActive(inst) || !codePos) return 0;
    if (codePos < gScrVarPub[inst].programBuffer || codePos >= gScrVarPub[inst].endScriptBuffer) {
        return 0;
    }
    return static_cast<unsigned int>(codePos - gScrVarPub[inst].programBuffer);
}

SavedValue MakeIntValue(int v) {
    SavedValue sv{};
    sv.type = kVarInteger;
    sv.u.intValue = v;
    sv.valid = true;
    return sv;
}

SavedValue MakeFloatValue(float v) {
    SavedValue sv{};
    sv.type = kVarFloat;
    sv.u.floatValue = v;
    sv.valid = true;
    return sv;
}

SavedValue MakeStringValue(const char* s) {
    SavedValue sv{};
    sv.type = kVarString;
    sv.owned_str = s ? s : "";
    sv.valid = true;
    return sv;
}

SavedValue MakeVectorValue(const float* v3) {
    SavedValue sv{};
    sv.type = kVarVector;
    if (v3) {
        sv.owned_vec[0] = v3[0];
        sv.owned_vec[1] = v3[1];
        sv.owned_vec[2] = v3[2];
    }
    sv.valid = true;
    return sv;
}

SavedValue MakeEntityValue(gentity_s* ent, scriptInstance_t inst) {
    if (!ent || !IsVmActive(inst)) {
        return MakeUndefinedValue();
    }
    const int entnum = *reinterpret_cast<const int*>(ent);
    const unsigned int objId = GetEntityId(inst, entnum, 0, 0);
    if (!objId) {
        return MakeUndefinedValue();
    }
    SavedValue sv{};
    sv.type = kVarPointer;
    sv.u.pointerValue = objId;
    AddRefToObject(inst, objId);
    sv.valid = true;
    return sv;
}

SavedValue MakeUndefinedValue() {
    SavedValue sv{};
    sv.type = kVarUndefined;
    sv.valid = true;
    return sv;
}

SavedValue CaptureStackParam(unsigned int index, scriptInstance_t inst) {
    SavedValue sv{};
    if (!IsVmActive(inst) || index >= GetNumParam(inst)) {
        return MakeUndefinedValue();
    }
    const int t = GetType(index, inst);
    sv.type = t;
    sv.valid = true;
    switch (t) {
    case kVarUndefined:
        break;
    case kVarInteger:
        sv.u.intValue = GetInt(index, inst);
        break;
    case kVarFloat:
        sv.u.floatValue = GetFloat(index, inst);
        break;
    case kVarString:
    case kVarIString: {
        const char* s = GetString(index, inst);
        sv.type = kVarString;
        sv.owned_str = s ? s : "";
        break;
    }
    case kVarVector:
        GetVector(index, sv.owned_vec, inst);
        break;
    case kVarPointer: {
        const unsigned int objId = GetObject(index, inst);
        sv.u.pointerValue = objId;
        if (objId) {
            AddRefToObject(inst, objId);
        }
        break;
    }
    case kVarFunction: {
        const unsigned int off = GetFunc(index, inst);
        sv.u.codePosValue = CodePosFromHandle(inst, off);
        break;
    }
    default:
        sv.type = kVarUndefined;
        break;
    }
    return sv;
}

void PushSavedValue(const SavedValue& val, scriptInstance_t inst) {
    switch (val.type) {
    case kVarInteger:
        AddInt(val.u.intValue, inst);
        break;
    case kVarFloat:
        AddFloat(val.u.floatValue, inst);
        break;
    case kVarString:
        AddString(val.owned_str.c_str(), inst);
        break;
    case kVarVector:
        AddVector(val.owned_vec, inst);
        break;
    case kVarPointer:
        if (val.u.pointerValue) {
            AddObject(val.u.pointerValue, inst);
        } else {
            AddUndefined(inst);
        }
        break;
    case kVarFunction:
        if (val.u.codePosValue) {
            PushFunctionPointer(val.u.codePosValue, inst);
        } else {
            AddUndefined(inst);
        }
        break;
    case kVarUndefined:
    default:
        AddUndefined(inst);
        break;
    }
}

void ReleaseSavedValue(SavedValue& val, scriptInstance_t inst) {
    if (val.valid && val.type == kVarPointer && val.u.pointerValue && IsVmActive(inst)) {
        RemoveRefToObject(inst, val.u.pointerValue);
        val.u.pointerValue = 0;
    }
    val.valid = false;
}

void ReleaseSavedValues(std::vector<SavedValue>& vals, scriptInstance_t inst) {
    for (auto& v : vals) {
        ReleaseSavedValue(v, inst);
    }
    vals.clear();
}

bool ExecCallbackWithReturn(scriptInstance_t inst, unsigned int funcHandle,
                            const std::vector<SavedValue>& args, SavedValue& outRet) {
    outRet = MakeUndefinedValue();
    if (!IsVmActive(inst) || funcHandle == 0) {
        return false;
    }
    if (gScrVmPub[inst].function_count >= 28) {
        return false;
    }

    ClearOutParams(inst);
    // T5 VM expects arguments pushed in reverse order (last param first, param 0 last).
    for (std::size_t i = args.size(); i > 0; --i) {
        PushSavedValue(args[i - 1u], inst);
    }

    ExecThreadReturn(inst, static_cast<int>(funcHandle), static_cast<unsigned int>(args.size()));

    if (GetNumParam(inst) > 0) {
        outRet = CaptureStackParam(0, inst);
    }
    ClearOutParams(inst);
    return true;
}

bool ExecEntCallbackWithReturn(scriptInstance_t inst, scr_entref_t entref, unsigned int funcHandle,
                               const std::vector<SavedValue>& args, SavedValue& outRet) {
    outRet = MakeUndefinedValue();
    if (!IsVmActive(inst) || funcHandle == 0) {
        return false;
    }
    if (gScrVmPub[inst].function_count >= 28) {
        return false;
    }
    const char* codePos = CodePosFromHandle(inst, funcHandle);
    if (!codePos) {
        return false;
    }
    const unsigned int entId = GetEntityId(inst, entref.entnum, entref.classnum, entref.client);
    if (!entId) {
        return false;
    }

    ClearOutParams(inst);
    for (std::size_t i = args.size(); i > 0; --i) {
        PushSavedValue(args[i - 1u], inst);
    }

    if (gScrVmPub[inst].function_count == 0) {
        *reinterpret_cast<int*>(0x032D1E68u + static_cast<std::size_t>(inst) * 0x201Cu) = kSys_Milliseconds();
    }

    AddRefToObject(inst, entId);
    const unsigned int threadId = AllocThread(inst, entId);
    const unsigned int resId = kVM_Execute(inst, threadId, codePos, static_cast<unsigned int>(args.size()));
    RemoveRefToObject(inst, resId);
    ++VmInParamCount(inst);
    --VmOutParamCount(inst);

    if (GetNumParam(inst) > 0) {
        outRet = CaptureStackParam(0, inst);
    }
    ClearOutParams(inst);
    return true;
}

void AddArrayKeyInt(const char* key, int val, scriptInstance_t inst) {
    AddInt(val, inst);
    const unsigned int strId = se::vm::SL_GetString(key, 0, inst);
    AddArrayStringIndexed(strId, inst);
    se::vm::SL_RemoveRefToString(inst, strId);
}

void AddArrayKeyString(const char* key, const char* val, scriptInstance_t inst) {
    AddString(val, inst);
    const unsigned int strId = se::vm::SL_GetString(key, 0, inst);
    AddArrayStringIndexed(strId, inst);
    se::vm::SL_RemoveRefToString(inst, strId);
}

} // namespace se::vm
