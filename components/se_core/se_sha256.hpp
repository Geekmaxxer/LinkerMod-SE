#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace se {

std::string Sha256Hex(const void* data, std::size_t length);
std::string Sha256File(const std::filesystem::path& path);

} // namespace se
