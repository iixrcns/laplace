#include "common/types.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <format>

namespace ldb {

std::optional<DataType> parse_type_name(std::string_view s) {
  std::string u(s);
  std::ranges::transform(u, u.begin(), [](unsigned char c) { return std::toupper(c); });
  if (u == "BOOL" || u == "BOOLEAN") return DataType::Bool;
  if (u == "INT" || u == "INTEGER" || u == "INT64" || u == "BIGINT" || u == "INT8" ||
      u == "SMALLINT" || u == "INT4")
    return DataType::Int64;
  if (u == "FLOAT" || u == "FLOAT64" || u == "DOUBLE" || u == "FLOAT8" || u == "REAL" ||
      u == "NUMERIC" || u == "DECIMAL")
    return DataType::Float64;
  if (u == "STRING" || u == "TEXT" || u == "VARCHAR") return DataType::String;
  if (u == "DATE") return DataType::Date;
  return std::nullopt;
}

std::optional<std::int32_t> parse_date(std::string_view s) {
  if (s.size() != 10 || s[4] != '-' || s[7] != '-') return std::nullopt;
  int y = 0;
  unsigned m = 0, d = 0;
  auto num = [&](std::size_t at, std::size_t len, auto& out) {
    auto [p, ec] = std::from_chars(s.data() + at, s.data() + at + len, out);
    return ec == std::errc{} && p == s.data() + at + len;
  };
  if (!num(0, 4, y) || !num(5, 2, m) || !num(8, 2, d)) return std::nullopt;
  const std::chrono::year_month_day ymd{std::chrono::year{y}, std::chrono::month{m},
                                        std::chrono::day{d}};
  if (!ymd.ok()) return std::nullopt;
  return static_cast<std::int32_t>(std::chrono::sys_days{ymd}.time_since_epoch().count());
}

std::string format_date(std::int32_t days) {
  const std::chrono::year_month_day ymd{std::chrono::sys_days{std::chrono::days{days}}};
  return std::format("{:04}-{:02}-{:02}", int(ymd.year()), unsigned(ymd.month()),
                     unsigned(ymd.day()));
}

}  // namespace ldb
