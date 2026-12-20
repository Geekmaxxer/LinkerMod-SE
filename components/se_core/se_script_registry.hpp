#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace se::script_reg {

enum class Domain {
    ServerFunc = 0,
    ServerMethod = 1,
    ClientFunc = 2,
    ClientMethod = 3,
    Count = 4
};

struct BuiltinEntry {
    std::string name;
    void* fn = nullptr;
    bool developer_only = false;
    std::string owner;
};

std::string NormalizeName(std::string_view name);
bool IsValidBuiltinName(std::string_view name);

bool Register(Domain domain, std::string_view name, void* fn,
              bool developer_only = false, std::string_view owner = "lmse");
bool RegisterOrUpdate(Domain domain, std::string_view name, void* fn,
                      bool developer_only = false, std::string_view owner = "lmse");
const BuiltinEntry* Find(Domain domain, std::string_view name);
bool Exists(Domain domain, std::string_view name);
std::vector<std::string> ListNames(Domain domain);
std::size_t Count(Domain domain);
void ClearAll();

void RegisterFeature(std::string_view name);
bool HasFeature(std::string_view name);
std::vector<std::string> ListFeatures();

void RegisterPluginName(std::string_view name);
void ClearPlugins();
bool HasPlugin(std::string_view name);

} // namespace se::script_reg
