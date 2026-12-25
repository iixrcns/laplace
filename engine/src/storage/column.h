#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "common/types.h"

namespace ldb::storage {

// An in-memory column of one type. Physical layout by type:
//   Bool, Int64, Date → ints (Bool as 0/1, Date as days)
//   Float64           → dbls
//   String            → strs
// `valid` is empty when the column has no NULLs; otherwise valid[i] == 0 marks NULL.
// Value slots of NULL rows hold 0 / 0.0 / "".
struct Column {
  DataType type = DataType::Int64;
  std::vector<std::int64_t> ints;
  std::vector<double> dbls;
  std::vector<std::string> strs;
  std::vector<std::uint8_t> valid;

  Column() = default;
  explicit Column(DataType t) : type(t) {}

  std::size_t size() const;
  bool has_nulls() const { return !valid.empty(); }
  bool is_null(std::size_t i) const { return !valid.empty() && valid[i] == 0; }
  std::size_t null_count() const;
  void reserve(std::size_t n);
  void clear();

  // Appends a value; the variant alternative must match `type` (Int64 also accepted
  // for Float64 and Date columns). Returns false on a type mismatch.
  bool append(const Value& v);
  void append_null();
  Value get(std::size_t i) const;

  // Appends rows [from, from+count) of `other` (same type).
  void append_range(const Column& other, std::size_t from, std::size_t count);

 private:
  void mark_valid();
};

}  // namespace ldb::storage
