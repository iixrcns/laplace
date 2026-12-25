#include "common/crc32c.h"

#include <gtest/gtest.h>

#include <string_view>

namespace ldb {
namespace {

std::uint32_t crc_of(std::string_view s) {
  return crc32c(std::as_bytes(std::span(s.data(), s.size())));
}

TEST(Crc32c, KnownVectors) {
  EXPECT_EQ(crc_of(""), 0u);
  EXPECT_EQ(crc_of("123456789"), 0xE3069283u);  // standard check value
  EXPECT_EQ(crc_of("a"), 0xC1D04330u);
}

}  // namespace
}  // namespace ldb
