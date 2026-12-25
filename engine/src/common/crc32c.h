#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace ldb {

// CRC-32C (Castagnoli), software table implementation.
std::uint32_t crc32c(std::span<const std::byte> data, std::uint32_t seed = 0);

}  // namespace ldb
