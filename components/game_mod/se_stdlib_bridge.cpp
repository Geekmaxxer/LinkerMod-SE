#include "stdafx.h"
#include "se_stdlib_bridge.hpp"
#include "se_script_vm.hpp"

#include "../se_core/se_core.hpp"
#include "../se_core/se_json.hpp"
#include "../se_core/se_log.hpp"
#include "../se_core/se_manifest.hpp"
#include "../se_core/se_sandbox_fs.hpp"
#include "../se_core/se_script_registry.hpp"
#include "../se_core/se_stdlib.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

using Dvar_Reset_t = void(__cdecl*)(dvar_s* dvar, DvarSetSource setSource);
using Info_ValueForKey_t = const char*(__cdecl*)(const char* s, const char* key);

const auto kDvar_Reset = reinterpret_cast<Dvar_Reset_t>(0x0051D1C0u);
const auto kInfo_ValueForKey = reinterpret_cast<Info_ValueForKey_t>(0x004047D0u);

constexpr std::uintptr_t kSvsClientsPtrAddr = 0x0286D01Cu;
constexpr std::size_t kClientStride = 0x406C0u;
constexpr std::size_t kClientUserinfoOffset = 0x71Cu;

// Persistent string backing for dynamically registered DVARs & commands (never freed while engine runs)
std::deque<std::string> g_ownedStrings;
const char* InternOwnedString(std::string_view sv) {
    g_ownedStrings.emplace_back(sv);
    return g_ownedStrings.back().c_str();
}

// =========================================================================
// Sandbox Root Resolution (mods/<active_mod>/userdata)
// =========================================================================

std::string g_lastResolvedRootKey;

void EnsureSandboxRootConfigured() {
    std::string fsGame;
    if (fs_gameDirVar && fs_gameDirVar->current.string && *fs_gameDirVar->current.string) {
        fsGame = fs_gameDirVar->current.string;
    } else if (!se::manifest::GetActiveManifest().fs_game.empty()) {
        fsGame = se::manifest::GetActiveManifest().fs_game;
    }

    std::filesystem::path baseRoot = se::GetGameRoot();
    if (fs_homepath && fs_homepath->current.string && *fs_homepath->current.string) {
        std::filesystem::path hp(fs_homepath->current.string);
        std::error_code ec;
        if (std::filesystem::exists(hp, ec)) {
            baseRoot = hp;
        }
    }

    std::filesystem::path userdataRoot = fsGame.empty()
        ? (baseRoot / "main" / "userdata")
        : (baseRoot / fsGame / "userdata");

    const std::string key = userdataRoot.string();
    if (key != g_lastResolvedRootKey) {
        g_lastResolvedRootKey = key;
        se::sfs::GlobalFs().SetRoot(userdataRoot);
    }
}

// =========================================================================
// Bidirectional GSC/CSC <-> JsonValue Conversion
// =========================================================================

void PushJsonToVm(scriptInstance_t inst, const se::json::JsonValue& val, int depth = 0) {
    if (depth > 32) {
        se::vm::AddUndefined(inst);
        return;
    }
    switch (val.type) {
    case se::json::Type::Null:
        se::vm::AddUndefined(inst);
        break;
    case se::json::Type::Bool:
        se::vm::AddInt(val.boolVal ? 1 : 0, inst);
        break;
    case se::json::Type::Int:
        se::vm::AddInt(static_cast<int>(val.intVal), inst);
        break;
    case se::json::Type::Double:
        se::vm::AddFloat(static_cast<float>(val.doubleVal), inst);
        break;
    case se::json::Type::String:
        se::vm::AddString(val.strVal.c_str(), inst);
        break;
    case se::json::Type::Array:
        se::vm::MakeArray(inst);
        for (const auto& elem : val.arrayVal) {
            PushJsonToVm(inst, elem, depth + 1);
            se::vm::AddArray(inst);
        }
        break;
    case se::json::Type::Object:
        se::vm::MakeArray(inst);
        for (const auto& kv : val.objectVal) {
            PushJsonToVm(inst, kv.second, depth + 1);
            const unsigned int strId = se::vm::SL_GetString(kv.first.c_str(), 0, inst);
            se::vm::AddArrayStringIndexed(strId, inst);
            se::vm::SL_RemoveRefToString(inst, strId);
        }
        break;
    }
}

se::json::JsonValue ReadVmUnionToJson(scriptInstance_t inst, int valType, VariableUnion u,
                                      int depth, std::unordered_set<unsigned int>& visited) {
    if (depth > 32) {
        return se::json::JsonValue::MakeNull();
    }
    switch (valType) {
    case se::vm::kVarUndefined:
        return se::json::JsonValue::MakeNull();
    case se::vm::kVarInteger:
        return se::json::JsonValue::MakeInt(u.intValue);
    case se::vm::kVarFloat:
        return se::json::JsonValue::MakeDouble(static_cast<double>(u.floatValue));
    case se::vm::kVarString:
    case se::vm::kVarIString: {
        const char* s = se::vm::SL_ConvertToString(u.stringValue, inst);
        return se::json::JsonValue::MakeString(s ? s : "");
    }
    case se::vm::kVarVector: {
        se::json::JsonValue arr = se::json::JsonValue::MakeArray();
        if (u.vectorValue) {
            arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(u.vectorValue[0]));
            arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(u.vectorValue[1]));
            arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(u.vectorValue[2]));
        }
        return arr;
    }
    case se::vm::kVarPointer: {
        const unsigned int objId = u.pointerValue;
        if (!objId || visited.count(objId) > 0) {
            return se::json::JsonValue::MakeNull();
        }
        const unsigned int objType = se::vm::GetObjectType(inst, objId);
        if (objType != se::vm::kObjTypeArray && objType != se::vm::kObjTypeStruct) {
            return se::json::JsonValue::MakeNull();
        }
        visited.insert(objId);

        std::vector<se::vm::ChildVarEntry> children;
        se::vm::ReadArrayOrStructChildren(inst, objId, children);

        bool allContiguousInts = (objType == se::vm::kObjTypeArray) && !children.empty();
        if (allContiguousInts) {
            std::vector<int> indices;
            indices.reserve(children.size());
            for (const auto& c : children) {
                if (!c.isIntKey || c.intKey < 0) {
                    allContiguousInts = false;
                    break;
                }
                indices.push_back(c.intKey);
            }
            if (allContiguousInts) {
                std::sort(indices.begin(), indices.end());
                for (std::size_t i = 0; i < indices.size(); ++i) {
                    if (indices[i] != static_cast<int>(i)) {
                        allContiguousInts = false;
                        break;
                    }
                }
            }
        }

        se::json::JsonValue out;
        if (allContiguousInts) {
            out = se::json::JsonValue::MakeArray();
            out.arrayVal.resize(children.size());
            for (const auto& c : children) {
                out.arrayVal[static_cast<std::size_t>(c.intKey)] =
                    ReadVmUnionToJson(inst, c.valueType, c.u, depth + 1, visited);
            }
        } else if (objType == se::vm::kObjTypeArray && children.empty()) {
            out = se::json::JsonValue::MakeArray();
        } else {
            out = se::json::JsonValue::MakeObject();
            // Reverse LIFO list so insertion order is preserved
            for (std::size_t i = children.size(); i > 0; --i) {
                const auto& c = children[i - 1u];
                std::string k = c.isIntKey ? std::to_string(c.intKey) : c.stringKey;
                out.SetKey(std::move(k), ReadVmUnionToJson(inst, c.valueType, c.u, depth + 1, visited));
            }
        }

        visited.erase(objId);
        return out;
    }
    default:
        return se::json::JsonValue::MakeNull();
    }
}

se::json::JsonValue ReadParamToJson(unsigned int index, scriptInstance_t inst) {
    if (index >= se::vm::GetNumParam(inst)) {
        return se::json::JsonValue::MakeNull();
    }
    const int t = se::vm::GetType(index, inst);
    switch (t) {
    case se::vm::kVarUndefined:
        return se::json::JsonValue::MakeNull();
    case se::vm::kVarInteger:
        return se::json::JsonValue::MakeInt(se::vm::GetInt(index, inst));
    case se::vm::kVarFloat:
        return se::json::JsonValue::MakeDouble(static_cast<double>(se::vm::GetFloat(index, inst)));
    case se::vm::kVarString:
    case se::vm::kVarIString: {
        const char* s = se::vm::GetString(index, inst);
        return se::json::JsonValue::MakeString(s ? s : "");
    }
    case se::vm::kVarVector: {
        float v[3]{};
        se::vm::GetVector(index, v, inst);
        se::json::JsonValue arr = se::json::JsonValue::MakeArray();
        arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(v[0]));
        arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(v[1]));
        arr.arrayVal.push_back(se::json::JsonValue::MakeDouble(v[2]));
        return arr;
    }
    case se::vm::kVarPointer: {
        VariableUnion u{};
        u.pointerValue = se::vm::GetObject(index, inst);
        std::unordered_set<unsigned int> visited;
        return ReadVmUnionToJson(inst, se::vm::kVarPointer, u, 0, visited);
    }
    default:
        return se::json::JsonValue::MakeNull();
    }
}

double GetParamDouble(unsigned int index, scriptInstance_t inst) {
    const int t = se::vm::GetType(index, inst);
    if (t == se::vm::kVarInteger) return static_cast<double>(se::vm::GetInt(index, inst));
    if (t == se::vm::kVarFloat) return static_cast<double>(se::vm::GetFloat(index, inst));
    return 0.0;
}

bool GetParamBool(unsigned int index, scriptInstance_t inst, bool defaultVal = false) {
    if (index >= se::vm::GetNumParam(inst)) return defaultVal;
    const int t = se::vm::GetType(index, inst);
    if (t == se::vm::kVarInteger) return se::vm::GetInt(index, inst) != 0;
    if (t == se::vm::kVarFloat) return se::vm::GetFloat(index, inst) != 0.0f;
    return defaultVal;
}

std::string FormatDvarValueSafe(const dvar_s* d) {
    if (!d) return {};
    char buf[128]{};
    switch (d->type) {
    case DVAR_TYPE_BOOL:
        return d->current.enabled ? "1" : "0";
    case DVAR_TYPE_INT:
        std::snprintf(buf, sizeof(buf), "%d", d->current.integer);
        return buf;
    case DVAR_TYPE_FLOAT:
        std::snprintf(buf, sizeof(buf), "%g", d->current.value);
        return buf;
    case DVAR_TYPE_FLOAT_2:
        std::snprintf(buf, sizeof(buf), "%g %g", d->current.vector[0], d->current.vector[1]);
        return buf;
    case DVAR_TYPE_FLOAT_3:
        std::snprintf(buf, sizeof(buf), "%g %g %g", d->current.vector[0], d->current.vector[1], d->current.vector[2]);
        return buf;
    case DVAR_TYPE_FLOAT_4:
        std::snprintf(buf, sizeof(buf), "%g %g %g %g", d->current.vector[0], d->current.vector[1], d->current.vector[2], d->current.vector[3]);
        return buf;
    case DVAR_TYPE_ENUM:
        if (d->domain.enumeration.strings &&
            d->current.integer >= 0 &&
            d->current.integer < d->domain.enumeration.stringCount &&
            d->domain.enumeration.strings[d->current.integer]) {
            return d->domain.enumeration.strings[d->current.integer];
        }
        std::snprintf(buf, sizeof(buf), "%d", d->current.integer);
        return buf;
    case DVAR_TYPE_STRING:
        return d->current.string ? d->current.string : "";
    default:
        return {};
    }
}

// =========================================================================
// 1. Sandboxed File I/O Builtins (Server)
// =========================================================================

void __cdecl GScr_SE_FileOpen() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* rel = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    const char* mode = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    const int h = se::sfs::GlobalFs().Open(rel ? rel : "", mode ? mode : "");
    se::vm::AddInt(h, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_FileClose() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int h = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(se::sfs::GlobalFs().Close(h), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_FileReadAll() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    std::string data;
    bool ok = false;
    const int t0 = se::vm::GetType(0, SCRIPTINSTANCE_SERVER);
    if (t0 == se::vm::kVarInteger) {
        ok = se::sfs::GlobalFs().ReadAllHandle(se::vm::GetInt(0, SCRIPTINSTANCE_SERVER), data);
    } else if (t0 == se::vm::kVarString || t0 == se::vm::kVarIString) {
        const char* rel = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
        ok = se::sfs::GlobalFs().ReadAllPath(rel ? rel : "", data);
    }
    if (!ok) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddString(data.c_str(), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_FileReadLine() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    std::string line;
    bool eof = false;
    if (!se::sfs::GlobalFs().ReadLine(se::vm::GetInt(0, SCRIPTINSTANCE_SERVER), line, eof)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddString(line.c_str(), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_FileWrite() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const int t0 = se::vm::GetType(0, SCRIPTINSTANCE_SERVER);
    const char* data = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    bool ok = false;
    if (t0 == se::vm::kVarInteger) {
        ok = se::sfs::GlobalFs().Write(se::vm::GetInt(0, SCRIPTINSTANCE_SERVER), data ? data : "");
    } else if (t0 == se::vm::kVarString || t0 == se::vm::kVarIString) {
        const char* rel = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
        ok = se::sfs::GlobalFs().WriteAllPath(rel ? rel : "", data ? data : "");
    }
    se::vm::AddBool(ok, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_FileWriteLine() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int h = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    const char* line = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(se::sfs::GlobalFs().WriteLine(h, line ? line : ""), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_FileExists() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* rel = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(se::sfs::GlobalFs().Exists(rel ? rel : ""), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_FileDelete() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* rel = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(se::sfs::GlobalFs().Delete(rel ? rel : ""), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_FileSize() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddInt(-1, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* rel = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    std::int64_t sz = -1;
    if (!se::sfs::GlobalFs().FileSize(rel ? rel : "", sz)) {
        se::vm::AddInt(-1, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddInt(static_cast<int>(sz), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_ListFiles() {
    EnsureSandboxRootConfigured();
    const char* dir = (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) >= 1)
        ? se::vm::GetString(0, SCRIPTINSTANCE_SERVER) : "";
    const char* ext = (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) >= 2)
        ? se::vm::GetString(1, SCRIPTINSTANCE_SERVER) : "";
    std::vector<std::string> files;
    if (!se::sfs::GlobalFs().ListFiles(dir ? dir : "", ext ? ext : "", files)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    for (const auto& f : files) {
        se::vm::AddString(f.c_str(), SCRIPTINSTANCE_SERVER);
        se::vm::AddArray(SCRIPTINSTANCE_SERVER);
    }
}

void __cdecl GScr_SE_MakeDir() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* dir = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(se::sfs::GlobalFs().MakeDir(dir ? dir : ""), SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// 2. Native JSON Codec, Off-VM Docs & Cross-Map Storage
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_JSON_Parse() {
    if (se::vm::GetNumParam(Inst) < 1) {
        se::vm::AddUndefined(Inst);
        return;
    }
    const char* text = se::vm::GetString(0, Inst);
    se::json::JsonValue val;
    if (!text || !se::json::Parse(text, val)) {
        se::vm::AddUndefined(Inst);
        return;
    }
    PushJsonToVm(Inst, val);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_JSON_Stringify() {
    if (se::vm::GetNumParam(Inst) < 1) {
        se::vm::AddString("null", Inst);
        return;
    }
    const se::json::JsonValue val = ReadParamToJson(0, Inst);
    const bool pretty = GetParamBool(1, Inst, false);
    const std::string out = se::json::Stringify(val, pretty);
    se::vm::AddString(out.c_str(), Inst);
}

void __cdecl GScr_JSON_LoadFile() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* rel = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    std::string raw;
    se::json::JsonValue val;
    if (!rel || !se::sfs::GlobalFs().ReadAllPath(rel, raw) || !se::json::Parse(raw, val)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    PushJsonToVm(SCRIPTINSTANCE_SERVER, val);
}

void __cdecl GScr_JSON_SaveFile() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* rel = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    const se::json::JsonValue val = ReadParamToJson(1, SCRIPTINSTANCE_SERVER);
    const bool pretty = GetParamBool(2, SCRIPTINSTANCE_SERVER, true);
    const std::string text = se::json::Stringify(val, pretty);
    const bool ok = rel && se::sfs::GlobalFs().WriteAllPath(rel, text);
    se::vm::AddBool(ok, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DocCreate() {
    se::vm::AddInt(se::doc::GlobalDocs().Create(), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DocParse() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    const char* s = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    se::vm::AddInt(s ? se::doc::GlobalDocs().Parse(s) : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DocLoadFile() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddInt(0, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* rel = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    se::vm::AddInt(rel ? se::doc::GlobalDocs().LoadFile(se::sfs::GlobalFs(), rel) : 0, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DocSaveFile() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const int id = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    const char* rel = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    const bool pretty = GetParamBool(2, SCRIPTINSTANCE_SERVER, true);
    se::vm::AddBool(rel && se::doc::GlobalDocs().SaveFile(se::sfs::GlobalFs(), id, rel, pretty), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DocStringify() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    const int id = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    const bool pretty = GetParamBool(1, SCRIPTINSTANCE_SERVER, false);
    std::string out;
    if (!se::doc::GlobalDocs().Stringify(id, pretty, out)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddString(out.c_str(), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DocGet() {
    const unsigned int n = se::vm::GetNumParam(SCRIPTINSTANCE_SERVER);
    if (n < 2) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    const int id = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    const char* path = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    se::json::JsonValue val;
    if (se::doc::GlobalDocs().Get(id, path ? path : "", val)) {
        PushJsonToVm(SCRIPTINSTANCE_SERVER, val);
        return;
    }
    if (n >= 3) {
        se::vm::SavedValue def = se::vm::CaptureStackParam(2, SCRIPTINSTANCE_SERVER);
        se::vm::PushSavedValue(def, SCRIPTINSTANCE_SERVER);
        se::vm::ReleaseSavedValue(def, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DocSet() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 3) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int id = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    const char* path = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    se::json::JsonValue val = ReadParamToJson(2, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(se::doc::GlobalDocs().Set(id, path ? path : "", std::move(val)), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DocHas() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int id = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    const char* path = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(se::doc::GlobalDocs().Has(id, path ? path : ""), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DocDelete() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int id = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    const char* path = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(se::doc::GlobalDocs().Delete(id, path ? path : ""), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DocKeys() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    const int id = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    const char* path = (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) >= 2)
        ? se::vm::GetString(1, SCRIPTINSTANCE_SERVER) : "";
    std::vector<std::string> keys;
    if (!se::doc::GlobalDocs().Keys(id, path ? path : "", keys)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    for (const auto& k : keys) {
        se::vm::AddString(k.c_str(), SCRIPTINSTANCE_SERVER);
        se::vm::AddArray(SCRIPTINSTANCE_SERVER);
    }
}

void __cdecl GScr_SE_DocSize() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddInt(-1, SCRIPTINSTANCE_SERVER);
        return;
    }
    const int id = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    const char* path = (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) >= 2)
        ? se::vm::GetString(1, SCRIPTINSTANCE_SERVER) : "";
    se::vm::AddInt(se::doc::GlobalDocs().Size(id, path ? path : ""), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_DocDestroy() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddBool(se::doc::GlobalDocs().Destroy(se::vm::GetInt(0, SCRIPTINSTANCE_SERVER)), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_StorageSet() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 3) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* ns = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    const char* key = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    se::json::JsonValue val = ReadParamToJson(2, SCRIPTINSTANCE_SERVER);
    const bool ok = se::storage::GlobalStorage().Set(se::sfs::GlobalFs(), ns ? ns : "", key ? key : "", std::move(val));
    se::vm::AddBool(ok, SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_StorageGet() {
    const unsigned int n = se::vm::GetNumParam(SCRIPTINSTANCE_SERVER);
    if (n < 2) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* ns = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    const char* key = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    se::json::JsonValue val;
    if (se::storage::GlobalStorage().Get(se::sfs::GlobalFs(), ns ? ns : "", key ? key : "", val)) {
        PushJsonToVm(SCRIPTINSTANCE_SERVER, val);
        return;
    }
    if (n >= 3) {
        se::vm::SavedValue def = se::vm::CaptureStackParam(2, SCRIPTINSTANCE_SERVER);
        se::vm::PushSavedValue(def, SCRIPTINSTANCE_SERVER);
        se::vm::ReleaseSavedValue(def, SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_StorageHas() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* ns = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    const char* key = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(se::storage::GlobalStorage().Has(se::sfs::GlobalFs(), ns ? ns : "", key ? key : ""), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_StorageDelete() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* ns = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    const char* key = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(se::storage::GlobalStorage().Delete(se::sfs::GlobalFs(), ns ? ns : "", key ? key : ""), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_StorageKeys() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* ns = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    std::vector<std::string> keys;
    if (!se::storage::GlobalStorage().Keys(se::sfs::GlobalFs(), ns ? ns : "", keys)) {
        se::vm::AddUndefined(SCRIPTINSTANCE_SERVER);
        return;
    }
    se::vm::MakeArray(SCRIPTINSTANCE_SERVER);
    for (const auto& k : keys) {
        se::vm::AddString(k.c_str(), SCRIPTINSTANCE_SERVER);
        se::vm::AddArray(SCRIPTINSTANCE_SERVER);
    }
}

void __cdecl GScr_SE_StorageClear() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    EnsureSandboxRootConfigured();
    const char* ns = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    se::vm::AddBool(se::storage::GlobalStorage().Clear(se::sfs::GlobalFs(), ns ? ns : ""), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_SE_StorageFlush() {
    EnsureSandboxRootConfigured();
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) >= 1 &&
        (se::vm::GetType(0, SCRIPTINSTANCE_SERVER) == se::vm::kVarString ||
         se::vm::GetType(0, SCRIPTINSTANCE_SERVER) == se::vm::kVarIString)) {
        const char* ns = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
        if (ns && *ns) {
            se::vm::AddBool(se::storage::GlobalStorage().Flush(se::sfs::GlobalFs(), ns), SCRIPTINSTANCE_SERVER);
            return;
        }
    }
    se::vm::AddBool(se::storage::GlobalStorage().FlushAll(se::sfs::GlobalFs()), SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// 3. String, Regex, Base64, Hash, Bitwise, Math, Time & PRNG (Server + Client)
// =========================================================================

template <scriptInstance_t Inst>
void __cdecl Builtin_StrSplit() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n < 2) { se::vm::MakeArray(Inst); return; }
    const char* s = se::vm::GetString(0, Inst);
    const char* d = se::vm::GetString(1, Inst);
    const auto parts = se::stdlib::StrSplit(s ? s : "", d ? d : "");
    se::vm::MakeArray(Inst);
    for (const auto& p : parts) {
        se::vm::AddString(p.c_str(), Inst);
        se::vm::AddArray(Inst);
    }
}

template <scriptInstance_t Inst>
void __cdecl Builtin_StrJoin() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddString("", Inst); return; }
    const char* sep = se::vm::GetString(1, Inst);
    const se::json::JsonValue j = ReadParamToJson(0, Inst);
    std::vector<std::string> parts;
    if (j.type == se::json::Type::Array) {
        parts.reserve(j.arrayVal.size());
        for (const auto& elem : j.arrayVal) {
            if (elem.type == se::json::Type::String) parts.push_back(elem.strVal);
            else if (elem.type == se::json::Type::Int) parts.push_back(std::to_string(elem.intVal));
            else if (elem.type == se::json::Type::Double) parts.push_back(se::json::Stringify(elem));
            else if (elem.type == se::json::Type::Bool) parts.push_back(elem.boolVal ? "1" : "0");
            else parts.emplace_back();
        }
    }
    const std::string res = se::stdlib::StrJoin(parts, sep ? sep : "");
    se::vm::AddString(res.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_StrTrim() {
    const char* s = (se::vm::GetNumParam(Inst) >= 1) ? se::vm::GetString(0, Inst) : "";
    const std::string res = se::stdlib::StrTrim(s ? s : "");
    se::vm::AddString(res.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_StrReplace() {
    if (se::vm::GetNumParam(Inst) < 3) { se::vm::AddString("", Inst); return; }
    const char* s = se::vm::GetString(0, Inst);
    const char* from = se::vm::GetString(1, Inst);
    const char* to = se::vm::GetString(2, Inst);
    const std::string res = se::stdlib::StrReplace(s ? s : "", from ? from : "", to ? to : "");
    se::vm::AddString(res.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_StrStartsWith() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddBool(false, Inst); return; }
    const char* s = se::vm::GetString(0, Inst);
    const char* p = se::vm::GetString(1, Inst);
    se::vm::AddBool(se::stdlib::StrStartsWith(s ? s : "", p ? p : ""), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_StrEndsWith() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddBool(false, Inst); return; }
    const char* s = se::vm::GetString(0, Inst);
    const char* p = se::vm::GetString(1, Inst);
    se::vm::AddBool(se::stdlib::StrEndsWith(s ? s : "", p ? p : ""), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_StrContains() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddBool(false, Inst); return; }
    const char* s = se::vm::GetString(0, Inst);
    const char* p = se::vm::GetString(1, Inst);
    se::vm::AddBool(se::stdlib::StrContains(s ? s : "", p ? p : ""), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_StrIndexOf() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n < 2) { se::vm::AddInt(-1, Inst); return; }
    const char* s = se::vm::GetString(0, Inst);
    const char* sub = se::vm::GetString(1, Inst);
    const int startIdx = (n >= 3) ? se::vm::GetInt(2, Inst) : 0;
    se::vm::AddInt(se::stdlib::StrIndexOf(s ? s : "", sub ? sub : "", startIdx), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_StrToUpper() {
    const char* s = (se::vm::GetNumParam(Inst) >= 1) ? se::vm::GetString(0, Inst) : "";
    const std::string res = se::stdlib::StrToUpper(s ? s : "");
    se::vm::AddString(res.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_StrToLower() {
    const char* s = (se::vm::GetNumParam(Inst) >= 1) ? se::vm::GetString(0, Inst) : "";
    const std::string res = se::stdlib::StrToLower(s ? s : "");
    se::vm::AddString(res.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_RegexMatch() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddBool(false, Inst); return; }
    const char* s = se::vm::GetString(0, Inst);
    const char* pat = se::vm::GetString(1, Inst);
    se::vm::AddBool(se::stdlib::RegexMatch(s ? s : "", pat ? pat : ""), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_RegexReplace() {
    if (se::vm::GetNumParam(Inst) < 3) { se::vm::AddString("", Inst); return; }
    const char* s = se::vm::GetString(0, Inst);
    const char* pat = se::vm::GetString(1, Inst);
    const char* rep = se::vm::GetString(2, Inst);
    const std::string res = se::stdlib::RegexReplace(s ? s : "", pat ? pat : "", rep ? rep : "");
    se::vm::AddString(res.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_Base64Encode() {
    const char* s = (se::vm::GetNumParam(Inst) >= 1) ? se::vm::GetString(0, Inst) : "";
    const std::string res = se::stdlib::Base64Encode(s ? s : "");
    se::vm::AddString(res.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_Base64Decode() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddUndefined(Inst); return; }
    const char* s = se::vm::GetString(0, Inst);
    std::string out;
    if (!se::stdlib::Base64Decode(s ? s : "", out)) {
        se::vm::AddUndefined(Inst);
        return;
    }
    se::vm::AddString(out.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_CRC32() {
    const char* s = (se::vm::GetNumParam(Inst) >= 1) ? se::vm::GetString(0, Inst) : "";
    const std::uint32_t crc = se::stdlib::Crc32(s ? s : "");
    se::vm::AddInt(static_cast<int>(crc), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SHA256() {
    const char* s = (se::vm::GetNumParam(Inst) >= 1) ? se::vm::GetString(0, Inst) : "";
    const std::string hex = se::stdlib::Sha256Hex(s ? s : "");
    se::vm::AddString(hex.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_BitAnd() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddInt(0, Inst); return; }
    se::vm::AddInt(se::stdlib::BitAnd(se::vm::GetInt(0, Inst), se::vm::GetInt(1, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_BitOr() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddInt(0, Inst); return; }
    se::vm::AddInt(se::stdlib::BitOr(se::vm::GetInt(0, Inst), se::vm::GetInt(1, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_BitXor() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddInt(0, Inst); return; }
    se::vm::AddInt(se::stdlib::BitXor(se::vm::GetInt(0, Inst), se::vm::GetInt(1, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_BitNot() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddInt(0, Inst); return; }
    se::vm::AddInt(se::stdlib::BitNot(se::vm::GetInt(0, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_BitShl() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddInt(0, Inst); return; }
    se::vm::AddInt(se::stdlib::BitShl(se::vm::GetInt(0, Inst), se::vm::GetInt(1, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_BitShr() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddInt(0, Inst); return; }
    se::vm::AddInt(se::stdlib::BitShr(se::vm::GetInt(0, Inst), se::vm::GetInt(1, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_Clamp() {
    if (se::vm::GetNumParam(Inst) < 3) { se::vm::AddFloat(0.0f, Inst); return; }
    se::vm::AddFloat(static_cast<float>(se::stdlib::Clamp(
        GetParamDouble(0, Inst), GetParamDouble(1, Inst), GetParamDouble(2, Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_Lerp() {
    if (se::vm::GetNumParam(Inst) < 3) { se::vm::AddFloat(0.0f, Inst); return; }
    se::vm::AddFloat(static_cast<float>(se::stdlib::Lerp(
        GetParamDouble(0, Inst), GetParamDouble(1, Inst), GetParamDouble(2, Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SmoothStep() {
    if (se::vm::GetNumParam(Inst) < 3) { se::vm::AddFloat(0.0f, Inst); return; }
    se::vm::AddFloat(static_cast<float>(se::stdlib::SmoothStep(
        GetParamDouble(0, Inst), GetParamDouble(1, Inst), GetParamDouble(2, Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_Pow() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddFloat(0.0f, Inst); return; }
    se::vm::AddFloat(static_cast<float>(se::stdlib::Pow(
        GetParamDouble(0, Inst), GetParamDouble(1, Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_Log() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddFloat(0.0f, Inst); return; }
    se::vm::AddFloat(static_cast<float>(se::stdlib::Log(GetParamDouble(0, Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_Log10() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddFloat(0.0f, Inst); return; }
    se::vm::AddFloat(static_cast<float>(se::stdlib::Log10(GetParamDouble(0, Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_Atan2() {
    if (se::vm::GetNumParam(Inst) < 2) { se::vm::AddFloat(0.0f, Inst); return; }
    se::vm::AddFloat(static_cast<float>(se::stdlib::Atan2(
        GetParamDouble(0, Inst), GetParamDouble(1, Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_IsNaN() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddBool(false, Inst); return; }
    se::vm::AddBool(se::stdlib::IsNaN(GetParamDouble(0, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_IsFinite() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddBool(false, Inst); return; }
    se::vm::AddBool(se::stdlib::IsFinite(GetParamDouble(0, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_FloatToBits() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddInt(0, Inst); return; }
    se::vm::AddInt(se::stdlib::FloatToBits(static_cast<float>(GetParamDouble(0, Inst))), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_BitsToFloat() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddFloat(0.0f, Inst); return; }
    se::vm::AddFloat(se::stdlib::BitsToFloat(se::vm::GetInt(0, Inst)), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetUnixTime() {
    se::vm::AddInt(static_cast<int>(se::stdlib::GetUnixTime()), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetLocalTimeString() {
    const char* fmt = (se::vm::GetNumParam(Inst) >= 1) ? se::vm::GetString(0, Inst) : "%Y-%m-%d %H:%M:%S";
    const std::string out = se::stdlib::GetLocalTimeString(fmt ? fmt : "%Y-%m-%d %H:%M:%S");
    se::vm::AddString(out.c_str(), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_GetHighResTimeMs() {
    se::vm::AddFloat(static_cast<float>(se::stdlib::GetHighResTimeMs()), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_RngCreate() {
    const std::uint64_t seed = (se::vm::GetNumParam(Inst) >= 1)
        ? static_cast<std::uint64_t>(static_cast<std::uint32_t>(se::vm::GetInt(0, Inst)))
        : static_cast<std::uint64_t>(se::stdlib::GetUnixTime());
    se::vm::AddInt(se::stdlib::GlobalRng().Create(seed), Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_RngInt() {
    if (se::vm::GetNumParam(Inst) < 3) { se::vm::AddInt(0, Inst); return; }
    int outVal = 0;
    if (!se::stdlib::GlobalRng().NextInt(se::vm::GetInt(0, Inst), se::vm::GetInt(1, Inst), se::vm::GetInt(2, Inst), outVal)) {
        se::vm::AddUndefined(Inst);
        return;
    }
    se::vm::AddInt(outVal, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_RngFloat() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddFloat(0.0f, Inst); return; }
    float outVal = 0.0f;
    if (!se::stdlib::GlobalRng().NextFloat(se::vm::GetInt(0, Inst), outVal)) {
        se::vm::AddUndefined(Inst);
        return;
    }
    se::vm::AddFloat(outVal, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_RngDestroy() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddBool(false, Inst); return; }
    se::vm::AddBool(se::stdlib::GlobalRng().Destroy(se::vm::GetInt(0, Inst)), Inst);
}

// =========================================================================
// 4. Runtime DVAR & Command Engine
// =========================================================================

unsigned short ParseDvarFlagsParam(unsigned int idx, scriptInstance_t inst) {
    // Always include DVAR_EXTERNAL so script-registered dvars can be modified by GSC SetDvar()
    unsigned short flags = DVAR_EXTERNAL;
    if (idx >= se::vm::GetNumParam(inst)) return flags;
    const int t = se::vm::GetType(idx, inst);
    if (t == se::vm::kVarInteger) {
        // Only permit safe flags (ARCHIVE, USERINFO, SERVERINFO, CHEAT, SAVED, NORESTART)
        const unsigned int raw = static_cast<unsigned int>(se::vm::GetInt(idx, inst));
        flags |= static_cast<unsigned short>(raw & (DVAR_ARCHIVE | DVAR_USERINFO | DVAR_SERVERINFO | DVAR_CHEAT | DVAR_SAVED | DVAR_NORESTART));
        return flags;
    }
    if (t == se::vm::kVarString || t == se::vm::kVarIString) {
        const char* s = se::vm::GetString(idx, inst);
        if (!s) return flags;
        const std::string lower = se::stdlib::StrToLower(s);
        if (lower.find("archive") != std::string::npos) flags |= DVAR_ARCHIVE;
        if (lower.find("cheat") != std::string::npos) flags |= DVAR_CHEAT;
        if (lower.find("saved") != std::string::npos) flags |= DVAR_SAVED;
        return flags;
    }
    return flags;
}

bool ValidateDvarOrCmdName(const char* name) {
    if (!name || !*name) return false;
    const std::size_t len = std::strlen(name);
    if (len == 0 || len > 64u) return false;
    for (std::size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (!std::isalnum(c) && c != '_') return false;
    }
    return true;
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_RegisterDvarBool() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n < 2) { se::vm::AddBool(false, Inst); return; }
    const char* name = se::vm::GetString(0, Inst);
    if (!ValidateDvarOrCmdName(name)) { se::vm::AddBool(false, Inst); return; }
    const bool defVal = GetParamBool(1, Inst, false);
    const unsigned short flags = ParseDvarFlagsParam(2, Inst);
    const char* desc = (n >= 4 && se::vm::GetType(3, Inst) == se::vm::kVarString)
        ? se::vm::GetString(3, Inst) : "";
    const char* ownedName = InternOwnedString(name);
    const char* ownedDesc = InternOwnedString(desc ? desc : "");
    dvar_s* d = Dvar_RegisterBool(ownedName, defVal, flags, ownedDesc);
    se::vm::AddBool(d != nullptr, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_RegisterDvarInt() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n < 4) { se::vm::AddBool(false, Inst); return; }
    const char* name = se::vm::GetString(0, Inst);
    if (!ValidateDvarOrCmdName(name)) { se::vm::AddBool(false, Inst); return; }
    const int defVal = se::vm::GetInt(1, Inst);
    const int minVal = se::vm::GetInt(2, Inst);
    const int maxVal = se::vm::GetInt(3, Inst);
    const unsigned short flags = ParseDvarFlagsParam(4, Inst);
    const char* desc = (n >= 6 && se::vm::GetType(5, Inst) == se::vm::kVarString)
        ? se::vm::GetString(5, Inst) : "";
    const char* ownedName = InternOwnedString(name);
    const char* ownedDesc = InternOwnedString(desc ? desc : "");
    dvar_s* d = Dvar_RegisterInt(ownedName, defVal, minVal, maxVal, flags, ownedDesc);
    se::vm::AddBool(d != nullptr, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_RegisterDvarFloat() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n < 4) { se::vm::AddBool(false, Inst); return; }
    const char* name = se::vm::GetString(0, Inst);
    if (!ValidateDvarOrCmdName(name)) { se::vm::AddBool(false, Inst); return; }
    const float defVal = static_cast<float>(GetParamDouble(1, Inst));
    const float minVal = static_cast<float>(GetParamDouble(2, Inst));
    const float maxVal = static_cast<float>(GetParamDouble(3, Inst));
    const unsigned short flags = ParseDvarFlagsParam(4, Inst);
    const char* desc = (n >= 6 && se::vm::GetType(5, Inst) == se::vm::kVarString)
        ? se::vm::GetString(5, Inst) : "";
    const char* ownedName = InternOwnedString(name);
    const char* ownedDesc = InternOwnedString(desc ? desc : "");
    dvar_s* d = Dvar_RegisterFloat(ownedName, defVal, minVal, maxVal, flags, ownedDesc);
    se::vm::AddBool(d != nullptr, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_SE_RegisterDvarString() {
    const unsigned int n = se::vm::GetNumParam(Inst);
    if (n < 2) { se::vm::AddBool(false, Inst); return; }
    const char* name = se::vm::GetString(0, Inst);
    if (!ValidateDvarOrCmdName(name)) { se::vm::AddBool(false, Inst); return; }
    const char* defVal = se::vm::GetString(1, Inst);
    const unsigned short flags = ParseDvarFlagsParam(2, Inst);
    const char* desc = (n >= 4 && se::vm::GetType(3, Inst) == se::vm::kVarString)
        ? se::vm::GetString(3, Inst) : "";
    const char* ownedName = InternOwnedString(name);
    const char* ownedDef = InternOwnedString(defVal ? defVal : "");
    const char* ownedDesc = InternOwnedString(desc ? desc : "");
    dvar_s* d = Dvar_RegisterString(ownedName, ownedDef, flags, ownedDesc);
    se::vm::AddBool(d != nullptr, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_DvarExists() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddBool(false, Inst); return; }
    const char* name = se::vm::GetString(0, Inst);
    se::vm::AddBool(name && *name && Dvar_FindVar(name) != nullptr, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_DvarReset() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddBool(false, Inst); return; }
    const char* name = se::vm::GetString(0, Inst);
    dvar_s* d = (name && *name) ? Dvar_FindVar(name) : nullptr;
    if (!d) { se::vm::AddBool(false, Inst); return; }
    kDvar_Reset(d, DVAR_SOURCE_INTERNAL);
    se::vm::AddBool(true, Inst);
}

template <scriptInstance_t Inst>
void __cdecl Builtin_DvarGetType() {
    if (se::vm::GetNumParam(Inst) < 1) { se::vm::AddString("", Inst); return; }
    const char* name = se::vm::GetString(0, Inst);
    dvar_s* d = (name && *name) ? Dvar_FindVar(name) : nullptr;
    if (!d) { se::vm::AddString("", Inst); return; }
    const char* typeName = "";
    switch (d->type) {
    case DVAR_TYPE_BOOL: typeName = "bool"; break;
    case DVAR_TYPE_FLOAT: typeName = "float"; break;
    case DVAR_TYPE_FLOAT_2: typeName = "vec2"; break;
    case DVAR_TYPE_FLOAT_3: typeName = "vec3"; break;
    case DVAR_TYPE_FLOAT_4: typeName = "vec4"; break;
    case DVAR_TYPE_INT: typeName = "int"; break;
    case DVAR_TYPE_ENUM: typeName = "enum"; break;
    case DVAR_TYPE_STRING: typeName = "string"; break;
    case DVAR_TYPE_COLOR: typeName = "color"; break;
    case DVAR_TYPE_INT64: typeName = "int64"; break;
    default: typeName = "unknown"; break;
    }
    se::vm::AddString(typeName, Inst);
}

std::string LookupClientDvarValue(int clientNum, const char* dvarName) {
    if (!dvarName || !*dvarName || clientNum < 0) return {};
    const int maxClients = (com_maxclients != nullptr) ? com_maxclients->current.integer : 1;
    if (clientNum < maxClients) {
        const auto* clientsBase = *reinterpret_cast<const std::uint8_t* const*>(kSvsClientsPtrAddr);
        if (clientsBase) {
            const char* userinfo = reinterpret_cast<const char*>(
                clientsBase + static_cast<std::size_t>(clientNum) * kClientStride + kClientUserinfoOffset);
            if (userinfo && *userinfo) {
                const char* val = kInfo_ValueForKey(userinfo, dvarName);
                if (val && *val) {
                    return val;
                }
            }
        }
    }
    // Local host fallback for client 0 when requested dvar is not in userinfo
    if (clientNum == 0) {
        if (const dvar_s* d = Dvar_FindVar(dvarName)) {
            return FormatDvarValueSafe(d);
        }
    }
    return {};
}

void __cdecl Method_GetClientDvar(scr_entref_t entref) {
    if (entref.classnum != 0 || se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 1) {
        se::vm::AddString("", SCRIPTINSTANCE_SERVER);
        return;
    }
    const char* name = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    const std::string val = LookupClientDvarValue(static_cast<int>(entref.entnum), name);
    se::vm::AddString(val.c_str(), SCRIPTINSTANCE_SERVER);
}

void __cdecl GScr_GetClientDvar() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2) {
        se::vm::AddString("", SCRIPTINSTANCE_SERVER);
        return;
    }
    int clientNum = -1;
    const int t0 = se::vm::GetType(0, SCRIPTINSTANCE_SERVER);
    if (t0 == se::vm::kVarInteger) {
        clientNum = se::vm::GetInt(0, SCRIPTINSTANCE_SERVER);
    } else if (t0 == se::vm::kVarPointer) {
        const scr_entref_t ref = se::vm::GetEntityRef(0, SCRIPTINSTANCE_SERVER);
        if (ref.classnum == 0) clientNum = static_cast<int>(ref.entnum);
    }
    const char* name = se::vm::GetString(1, SCRIPTINSTANCE_SERVER);
    const std::string val = LookupClientDvarValue(clientNum, name);
    se::vm::AddString(val.c_str(), SCRIPTINSTANCE_SERVER);
}

// =========================================================================
// Dynamic Script Console Commands (64-slot static trampoline pool)
// =========================================================================

constexpr std::size_t kMaxScriptCmds = 64u;

struct ScriptCmdSlot {
    bool active = false;
    std::string name;
    const char* registeredName = nullptr;
    unsigned int funcHandle = 0;
    cmd_function_s engineCmd{};
};

std::array<ScriptCmdSlot, kMaxScriptCmds> g_scriptCmds{};

bool IsReservedConsoleCommand(const std::string& lowerName) {
    static const std::set<std::string> kReserved = {
        "quit", "exit", "map", "devmap", "map_restart", "fast_restart",
        "exec", "vstr", "set", "seta", "sets", "setu", "reset", "toggle",
        "bind", "unbind", "unbindall", "writeconfig", "cmd", "say", "say_team",
        "connect", "disconnect", "reconnect", "vid_restart", "snd_restart",
        "se_poolstats", "se_entstats", "se_stringstats", "se_memstats",
        "se_dumpthreads", "se_onactive", "se_plugins", "se_devoverlay"
    };
    return kReserved.count(lowerName) > 0;
}

void DispatchScriptCommand(std::size_t slotIdx) {
    if (slotIdx >= kMaxScriptCmds) return;
    const auto& slot = g_scriptCmds[slotIdx];
    if (!slot.active || slot.funcHandle == 0 || !se::vm::IsVmActive(SCRIPTINSTANCE_SERVER)) {
        return;
    }

    const int argc = Cmd_Argc();
    std::string rawArgs;
    for (int i = 1; i < argc; ++i) {
        const char* a = Cmd_Argv(i);
        if (!a) continue;
        if (!rawArgs.empty()) rawArgs.push_back(' ');
        rawArgs.append(a);
    }

    // Pass (cmdName, rawArgs, argc) to GSC callback via ExecCallbackWithReturn
    std::vector<se::vm::SavedValue> args;
    args.push_back(se::vm::MakeStringValue(slot.name.c_str()));
    args.push_back(se::vm::MakeStringValue(rawArgs.c_str()));
    args.push_back(se::vm::MakeIntValue(argc > 1 ? (argc - 1) : 0));

    se::vm::SavedValue ret{};
    se::vm::ExecCallbackWithReturn(SCRIPTINSTANCE_SERVER, slot.funcHandle, args, ret);
    se::vm::ReleaseSavedValue(ret, SCRIPTINSTANCE_SERVER);
    se::vm::ReleaseSavedValues(args, SCRIPTINSTANCE_SERVER);
}

template <std::size_t Slot>
void __cdecl ScriptCmdThunk() {
    DispatchScriptCommand(Slot);
}

using ThunkFn_t = void(__cdecl*)();

template <std::size_t... Is>
constexpr std::array<ThunkFn_t, sizeof...(Is)> MakeThunkTable(std::index_sequence<Is...>) {
    return {&ScriptCmdThunk<Is>...};
}

constexpr auto kScriptCmdThunks = MakeThunkTable(std::make_index_sequence<kMaxScriptCmds>{});

void __cdecl GScr_SE_RegisterCommand() {
    if (se::vm::GetNumParam(SCRIPTINSTANCE_SERVER) < 2 ||
        se::vm::GetType(1, SCRIPTINSTANCE_SERVER) != se::vm::kVarFunction) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const char* rawName = se::vm::GetString(0, SCRIPTINSTANCE_SERVER);
    if (!ValidateDvarOrCmdName(rawName)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const std::string lower = se::stdlib::StrToLower(rawName);
    if (IsReservedConsoleCommand(lower)) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }
    const unsigned int funcHandle = se::vm::GetFunc(1, SCRIPTINSTANCE_SERVER);
    if (funcHandle == 0) {
        se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
        return;
    }

    // Update existing dynamic command if already registered
    for (std::size_t i = 0; i < kMaxScriptCmds; ++i) {
        if (g_scriptCmds[i].active && g_scriptCmds[i].name == lower) {
            g_scriptCmds[i].funcHandle = funcHandle;
            se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
            return;
        }
    }

    for (std::size_t i = 0; i < kMaxScriptCmds; ++i) {
        if (!g_scriptCmds[i].active) {
            g_scriptCmds[i].active = true;
            g_scriptCmds[i].name = lower;
            g_scriptCmds[i].registeredName = InternOwnedString(lower);
            g_scriptCmds[i].funcHandle = funcHandle;
            std::memset(&g_scriptCmds[i].engineCmd, 0, sizeof(cmd_function_s));
            Cmd_AddCommandInternal(g_scriptCmds[i].registeredName, kScriptCmdThunks[i], &g_scriptCmds[i].engineCmd);
            se::vm::AddBool(true, SCRIPTINSTANCE_SERVER);
            return;
        }
    }

    se::vm::AddBool(false, SCRIPTINSTANCE_SERVER);
}

void UnregisterAllScriptCommands() {
    for (auto& slot : g_scriptCmds) {
        if (slot.active) {
            if (slot.registeredName) {
                Cmd_RemoveCommand(slot.registeredName);
            }
            slot.active = false;
            slot.name.clear();
            slot.registeredName = nullptr;
            slot.funcHandle = 0;
        }
    }
}

} // namespace

void SE_EnsureSandboxRootConfigured() {
    EnsureSandboxRootConfigured();
}

void SE_RegisterStdlibBuiltins() {
    using namespace se::script_reg;

    RegisterFeature("stdlib_3a");
    RegisterFeature("sandbox_fs");
    RegisterFeature("json");
    RegisterFeature("persistent_storage");
    RegisterFeature("runtime_dvars");

    auto regBoth = [](const char* name, void* srvFn, void* cliFn) {
        Register(Domain::ServerFunc, name, srvFn);
        Register(Domain::ClientFunc, name, cliFn);
    };

    // 1. Sandboxed File I/O (Server)
    Register(Domain::ServerFunc, "se_fileopen",      (void*)&GScr_SE_FileOpen);
    Register(Domain::ServerFunc, "se_fileclose",     (void*)&GScr_SE_FileClose);
    Register(Domain::ServerFunc, "se_filereadall",   (void*)&GScr_SE_FileReadAll);
    Register(Domain::ServerFunc, "se_filereadline",  (void*)&GScr_SE_FileReadLine);
    Register(Domain::ServerFunc, "se_filewrite",     (void*)&GScr_SE_FileWrite);
    Register(Domain::ServerFunc, "se_filewriteline", (void*)&GScr_SE_FileWriteLine);
    Register(Domain::ServerFunc, "se_fileexists",    (void*)&GScr_SE_FileExists);
    Register(Domain::ServerFunc, "se_filedelete",    (void*)&GScr_SE_FileDelete);
    Register(Domain::ServerFunc, "se_filesize",      (void*)&GScr_SE_FileSize);
    Register(Domain::ServerFunc, "se_listfiles",     (void*)&GScr_SE_ListFiles);
    Register(Domain::ServerFunc, "se_makedir",       (void*)&GScr_SE_MakeDir);

    // 2. JSON Codec, Off-VM Docs & Persistent Storage
    regBoth("json_parse",     (void*)&Builtin_JSON_Parse<SCRIPTINSTANCE_SERVER>,     (void*)&Builtin_JSON_Parse<SCRIPTINSTANCE_CLIENT>);
    regBoth("json_stringify", (void*)&Builtin_JSON_Stringify<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_JSON_Stringify<SCRIPTINSTANCE_CLIENT>);

    Register(Domain::ServerFunc, "json_loadfile",    (void*)&GScr_JSON_LoadFile);
    Register(Domain::ServerFunc, "json_savefile",    (void*)&GScr_JSON_SaveFile);

    Register(Domain::ServerFunc, "se_doccreate",     (void*)&GScr_SE_DocCreate);
    Register(Domain::ServerFunc, "se_docparse",      (void*)&GScr_SE_DocParse);
    Register(Domain::ServerFunc, "se_docloadfile",   (void*)&GScr_SE_DocLoadFile);
    Register(Domain::ServerFunc, "se_docsavefile",   (void*)&GScr_SE_DocSaveFile);
    Register(Domain::ServerFunc, "se_docstringify",  (void*)&GScr_SE_DocStringify);
    Register(Domain::ServerFunc, "se_docget",        (void*)&GScr_SE_DocGet);
    Register(Domain::ServerFunc, "se_docset",        (void*)&GScr_SE_DocSet);
    Register(Domain::ServerFunc, "se_dochas",        (void*)&GScr_SE_DocHas);
    Register(Domain::ServerFunc, "se_docdelete",     (void*)&GScr_SE_DocDelete);
    Register(Domain::ServerFunc, "se_dockeys",       (void*)&GScr_SE_DocKeys);
    Register(Domain::ServerFunc, "se_docsize",       (void*)&GScr_SE_DocSize);
    Register(Domain::ServerFunc, "se_docdestroy",    (void*)&GScr_SE_DocDestroy);

    Register(Domain::ServerFunc, "se_storageset",    (void*)&GScr_SE_StorageSet);
    Register(Domain::ServerFunc, "se_storageget",    (void*)&GScr_SE_StorageGet);
    Register(Domain::ServerFunc, "se_storagehas",    (void*)&GScr_SE_StorageHas);
    Register(Domain::ServerFunc, "se_storagedelete", (void*)&GScr_SE_StorageDelete);
    Register(Domain::ServerFunc, "se_storagekeys",   (void*)&GScr_SE_StorageKeys);
    Register(Domain::ServerFunc, "se_storageclear",  (void*)&GScr_SE_StorageClear);
    Register(Domain::ServerFunc, "se_storageflush",  (void*)&GScr_SE_StorageFlush);

    // 3. String, Regex, Base64, Hash, Bitwise, Math, Time & PRNG (Server + Client)
    regBoth("strsplit",              (void*)&Builtin_StrSplit<SCRIPTINSTANCE_SERVER>,              (void*)&Builtin_StrSplit<SCRIPTINSTANCE_CLIENT>);
    regBoth("strjoin",               (void*)&Builtin_StrJoin<SCRIPTINSTANCE_SERVER>,               (void*)&Builtin_StrJoin<SCRIPTINSTANCE_CLIENT>);
    regBoth("strtrim",               (void*)&Builtin_StrTrim<SCRIPTINSTANCE_SERVER>,               (void*)&Builtin_StrTrim<SCRIPTINSTANCE_CLIENT>);
    regBoth("strreplace",            (void*)&Builtin_StrReplace<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_StrReplace<SCRIPTINSTANCE_CLIENT>);
    regBoth("strstartswith",         (void*)&Builtin_StrStartsWith<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_StrStartsWith<SCRIPTINSTANCE_CLIENT>);
    regBoth("strendswith",           (void*)&Builtin_StrEndsWith<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_StrEndsWith<SCRIPTINSTANCE_CLIENT>);
    regBoth("strcontains",           (void*)&Builtin_StrContains<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_StrContains<SCRIPTINSTANCE_CLIENT>);
    regBoth("strindexof",            (void*)&Builtin_StrIndexOf<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_StrIndexOf<SCRIPTINSTANCE_CLIENT>);
    regBoth("strtoupper",            (void*)&Builtin_StrToUpper<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_StrToUpper<SCRIPTINSTANCE_CLIENT>);
    regBoth("strtolower",            (void*)&Builtin_StrToLower<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_StrToLower<SCRIPTINSTANCE_CLIENT>);
    regBoth("regexmatch",            (void*)&Builtin_RegexMatch<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_RegexMatch<SCRIPTINSTANCE_CLIENT>);
    regBoth("regexreplace",          (void*)&Builtin_RegexReplace<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_RegexReplace<SCRIPTINSTANCE_CLIENT>);
    regBoth("base64encode",          (void*)&Builtin_Base64Encode<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_Base64Encode<SCRIPTINSTANCE_CLIENT>);
    regBoth("base64decode",          (void*)&Builtin_Base64Decode<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_Base64Decode<SCRIPTINSTANCE_CLIENT>);
    regBoth("crc32",                 (void*)&Builtin_CRC32<SCRIPTINSTANCE_SERVER>,                 (void*)&Builtin_CRC32<SCRIPTINSTANCE_CLIENT>);
    regBoth("sha256",                (void*)&Builtin_SHA256<SCRIPTINSTANCE_SERVER>,                (void*)&Builtin_SHA256<SCRIPTINSTANCE_CLIENT>);
    regBoth("bitand",                (void*)&Builtin_BitAnd<SCRIPTINSTANCE_SERVER>,                (void*)&Builtin_BitAnd<SCRIPTINSTANCE_CLIENT>);
    regBoth("bitor",                 (void*)&Builtin_BitOr<SCRIPTINSTANCE_SERVER>,                 (void*)&Builtin_BitOr<SCRIPTINSTANCE_CLIENT>);
    regBoth("bitxor",                (void*)&Builtin_BitXor<SCRIPTINSTANCE_SERVER>,                (void*)&Builtin_BitXor<SCRIPTINSTANCE_CLIENT>);
    regBoth("bitnot",                (void*)&Builtin_BitNot<SCRIPTINSTANCE_SERVER>,                (void*)&Builtin_BitNot<SCRIPTINSTANCE_CLIENT>);
    regBoth("bitshl",                (void*)&Builtin_BitShl<SCRIPTINSTANCE_SERVER>,                (void*)&Builtin_BitShl<SCRIPTINSTANCE_CLIENT>);
    regBoth("bitshr",                (void*)&Builtin_BitShr<SCRIPTINSTANCE_SERVER>,                (void*)&Builtin_BitShr<SCRIPTINSTANCE_CLIENT>);
    regBoth("clamp",                 (void*)&Builtin_Clamp<SCRIPTINSTANCE_SERVER>,                 (void*)&Builtin_Clamp<SCRIPTINSTANCE_CLIENT>);
    regBoth("lerp",                  (void*)&Builtin_Lerp<SCRIPTINSTANCE_SERVER>,                  (void*)&Builtin_Lerp<SCRIPTINSTANCE_CLIENT>);
    regBoth("smoothstep",            (void*)&Builtin_SmoothStep<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_SmoothStep<SCRIPTINSTANCE_CLIENT>);
    regBoth("pow",                   (void*)&Builtin_Pow<SCRIPTINSTANCE_SERVER>,                   (void*)&Builtin_Pow<SCRIPTINSTANCE_CLIENT>);
    regBoth("log",                   (void*)&Builtin_Log<SCRIPTINSTANCE_SERVER>,                   (void*)&Builtin_Log<SCRIPTINSTANCE_CLIENT>);
    regBoth("log10",                 (void*)&Builtin_Log10<SCRIPTINSTANCE_SERVER>,                 (void*)&Builtin_Log10<SCRIPTINSTANCE_CLIENT>);
    regBoth("atan2",                 (void*)&Builtin_Atan2<SCRIPTINSTANCE_SERVER>,                 (void*)&Builtin_Atan2<SCRIPTINSTANCE_CLIENT>);
    regBoth("isnan",                 (void*)&Builtin_IsNaN<SCRIPTINSTANCE_SERVER>,                 (void*)&Builtin_IsNaN<SCRIPTINSTANCE_CLIENT>);
    regBoth("isfinite",              (void*)&Builtin_IsFinite<SCRIPTINSTANCE_SERVER>,              (void*)&Builtin_IsFinite<SCRIPTINSTANCE_CLIENT>);
    regBoth("floattobits",           (void*)&Builtin_FloatToBits<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_FloatToBits<SCRIPTINSTANCE_CLIENT>);
    regBoth("bitstofloat",           (void*)&Builtin_BitsToFloat<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_BitsToFloat<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getunixtime",        (void*)&Builtin_SE_GetUnixTime<SCRIPTINSTANCE_SERVER>,        (void*)&Builtin_SE_GetUnixTime<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_getlocaltimestring", (void*)&Builtin_SE_GetLocalTimeString<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_GetLocalTimeString<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_gethighrestimems",   (void*)&Builtin_SE_GetHighResTimeMs<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_GetHighResTimeMs<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_rngcreate",          (void*)&Builtin_SE_RngCreate<SCRIPTINSTANCE_SERVER>,          (void*)&Builtin_SE_RngCreate<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_rngint",             (void*)&Builtin_SE_RngInt<SCRIPTINSTANCE_SERVER>,             (void*)&Builtin_SE_RngInt<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_rngfloat",           (void*)&Builtin_SE_RngFloat<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_SE_RngFloat<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_rngdestroy",         (void*)&Builtin_SE_RngDestroy<SCRIPTINSTANCE_SERVER>,         (void*)&Builtin_SE_RngDestroy<SCRIPTINSTANCE_CLIENT>);

    // 4. Runtime DVAR & Command Engine
    regBoth("se_registerdvarbool",   (void*)&Builtin_SE_RegisterDvarBool<SCRIPTINSTANCE_SERVER>,   (void*)&Builtin_SE_RegisterDvarBool<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_registerdvarint",    (void*)&Builtin_SE_RegisterDvarInt<SCRIPTINSTANCE_SERVER>,    (void*)&Builtin_SE_RegisterDvarInt<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_registerdvarfloat",  (void*)&Builtin_SE_RegisterDvarFloat<SCRIPTINSTANCE_SERVER>,  (void*)&Builtin_SE_RegisterDvarFloat<SCRIPTINSTANCE_CLIENT>);
    regBoth("se_registerdvarstring", (void*)&Builtin_SE_RegisterDvarString<SCRIPTINSTANCE_SERVER>, (void*)&Builtin_SE_RegisterDvarString<SCRIPTINSTANCE_CLIENT>);
    regBoth("dvarexists",            (void*)&Builtin_DvarExists<SCRIPTINSTANCE_SERVER>,            (void*)&Builtin_DvarExists<SCRIPTINSTANCE_CLIENT>);
    regBoth("dvarreset",             (void*)&Builtin_DvarReset<SCRIPTINSTANCE_SERVER>,             (void*)&Builtin_DvarReset<SCRIPTINSTANCE_CLIENT>);
    regBoth("dvargettype",           (void*)&Builtin_DvarGetType<SCRIPTINSTANCE_SERVER>,           (void*)&Builtin_DvarGetType<SCRIPTINSTANCE_CLIENT>);

    Register(Domain::ServerFunc,   "se_registercommand", (void*)&GScr_SE_RegisterCommand);
    Register(Domain::ServerFunc,   "getclientdvar",      (void*)&GScr_GetClientDvar);
    Register(Domain::ServerMethod, "getclientdvar",      (void*)&Method_GetClientDvar);

    se::log::Info("stdlib_3a", "registered Wave 3A builtins (srv_funcs=%u srv_methods=%u cli_funcs=%u)",
        static_cast<unsigned int>(Count(Domain::ServerFunc)),
        static_cast<unsigned int>(Count(Domain::ServerMethod)),
        static_cast<unsigned int>(Count(Domain::ClientFunc)));
}

void SE_ShutdownStdlib(scriptInstance_t inst) {
    if (inst == SCRIPTINSTANCE_SERVER) {
        EnsureSandboxRootConfigured();
        se::storage::GlobalStorage().FlushAll(se::sfs::GlobalFs());
        se::sfs::GlobalFs().CloseAll();
        se::doc::GlobalDocs().ClearAll();
        se::stdlib::GlobalRng().ClearAll();
        UnregisterAllScriptCommands();
    }
}
