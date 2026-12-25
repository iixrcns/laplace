#include "storage/column.h"

#include <algorithm>

namespace ldb::storage {

std::size_t Column::size() const {
  switch (type) {
    case DataType::Float64: return dbls.size();
    case DataType::String: return strs.size();
    default: return ints.size();
  }
}

std::size_t Column::null_count() const {
  return valid.empty() ? 0 : static_cast<std::size_t>(std::ranges::count(valid, 0));
}

void Column::reserve(std::size_t n) {
  switch (type) {
    case DataType::Float64: dbls.reserve(n); break;
    case DataType::String: strs.reserve(n); break;
    default: ints.reserve(n);
  }
}

void Column::clear() {
  ints.clear();
  dbls.clear();
  strs.clear();
  valid.clear();
}

void Column::mark_valid() {
  if (!valid.empty()) valid.push_back(1);
}

bool Column::append(const Value& v) {
  if (ldb::is_null(v)) {
    append_null();
    return true;
  }
  switch (type) {
    case DataType::Bool:
      if (auto* b = std::get_if<bool>(&v)) {
        ints.push_back(*b ? 1 : 0);
        break;
      }
      return false;
    case DataType::Int64:
      if (auto* i = std::get_if<std::int64_t>(&v)) {
        ints.push_back(*i);
        break;
      }
      return false;
    case DataType::Date:
      if (auto* d = std::get_if<Date>(&v)) {
        ints.push_back(d->days);
        break;
      }
      return false;
    case DataType::Float64:
      if (auto* d = std::get_if<double>(&v)) {
        dbls.push_back(*d);
        break;
      }
      if (auto* i = std::get_if<std::int64_t>(&v)) {
        dbls.push_back(static_cast<double>(*i));
        break;
      }
      return false;
    case DataType::String:
      if (auto* s = std::get_if<std::string>(&v)) {
        strs.push_back(*s);
        break;
      }
      return false;
  }
  mark_valid();
  return true;
}

void Column::append_null() {
  if (valid.empty()) valid.assign(size(), 1);
  switch (type) {
    case DataType::Float64: dbls.push_back(0.0); break;
    case DataType::String: strs.emplace_back(); break;
    default: ints.push_back(0);
  }
  valid.push_back(0);
}

Value Column::get(std::size_t i) const {
  if (is_null(i)) return std::monostate{};
  switch (type) {
    case DataType::Bool: return ints[i] != 0;
    case DataType::Int64: return ints[i];
    case DataType::Date: return Date{static_cast<std::int32_t>(ints[i])};
    case DataType::Float64: return dbls[i];
    case DataType::String: return strs[i];
  }
  return std::monostate{};
}

void Column::append_range(const Column& other, std::size_t from, std::size_t count) {
  const std::size_t before = size();
  switch (type) {
    case DataType::Float64:
      dbls.insert(dbls.end(), other.dbls.begin() + from, other.dbls.begin() + from + count);
      break;
    case DataType::String:
      strs.insert(strs.end(), other.strs.begin() + from, other.strs.begin() + from + count);
      break;
    default:
      ints.insert(ints.end(), other.ints.begin() + from, other.ints.begin() + from + count);
  }
  if (other.has_nulls()) {
    if (valid.empty()) valid.assign(before, 1);
    valid.insert(valid.end(), other.valid.begin() + from, other.valid.begin() + from + count);
  } else if (!valid.empty()) {
    valid.insert(valid.end(), count, 1);
  }
}

}  // namespace ldb::storage
