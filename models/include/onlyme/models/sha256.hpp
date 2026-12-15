#pragma once

#include <filesystem>
#include <string>

namespace onlyme::models {

bool sha256_file_hex(const std::filesystem::path& path, std::string& hex_out, std::string& err);

}  // namespace onlyme::models
