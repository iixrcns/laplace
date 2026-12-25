#pragma once

#include <cstddef>
#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

#include "common/result.h"

namespace ldb {

// Crash-safe replace: write to `path.tmp`, fsync, rename over `path`, fsync the directory.
Result<> write_file_atomic(const std::filesystem::path& path, std::span<const std::byte> data);
Result<> write_file_atomic(const std::filesystem::path& path, std::string_view text);

Result<std::vector<std::byte>> read_file(const std::filesystem::path& path);
Result<std::string> read_text_file(const std::filesystem::path& path);

}  // namespace ldb
