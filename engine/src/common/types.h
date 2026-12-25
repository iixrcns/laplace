#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace ldb {

// Column types (SPEC §4.2). DATE = days since 1970-01-01 stored as int32 range in int64.
enum class DataType : std::uint8_t { Bool = 0, Int64 = 1, Float64 = 2, String = 3, Date = 4 };

constexpr std::string_view type_name(DataType t) {
  switch (t) {
    case DataType::Bool: return "BOOL";
    case DataType::Int64: return "INT64";
    case DataType::Float64: return "FLOAT64";
    case DataType::String: return "STRING";
    case DataType::Date: return "DATE";
  }
  return "?";
}

std::optional<DataType> parse_type_name(std::string_view s);  // BOOL/BOOLEAN, INT/INT64/BIGINT, ...

// A single scalar value; monostate = NULL.
struct Date {
  std::int32_t days = 0;
  friend auto operator<=>(const Date&, const Date&) = default;
};
using Value = std::variant<std::monostate, bool, std::int64_t, double, std::string, Date>;

inline bool is_null(const Value& v) { return std::holds_alternative<std::monostate>(v); }

// "YYYY-MM-DD" <-> days since epoch (proleptic Gregorian).
std::optional<std::int32_t> parse_date(std::string_view s);
std::string format_date(std::int32_t days);

}  // namespace ldb
