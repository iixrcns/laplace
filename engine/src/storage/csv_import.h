#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "common/result.h"
#include "storage/table_store.h"

namespace ldb::storage {

struct CsvField {
  std::string text;
  bool quoted = false;  // "" (quoted empty) is an empty string; unquoted empty is NULL
};

// RFC 4180 reader: comma separator, double-quote quoting with "" escape,
// CRLF or LF line ends, newlines allowed inside quotes.
class CsvReader {
 public:
  static Result<CsvReader> open(const std::filesystem::path& path);
  // Reads the next record; returns false at end of file.
  Result<bool> next(std::vector<CsvField>& out);
  std::uint64_t record_number() const { return records_; }  // 1-based, of the last record read
  std::uint64_t bytes_read() const { return bytes_; }

 private:
  int get();
  int peek();
  std::ifstream in_;
  std::vector<char> buf_;
  std::size_t pos_ = 0, len_ = 0;
  std::uint64_t records_ = 0, bytes_ = 0;
};

// Infers column types from the header and up to `sample_rows` data rows (SPEC §4.4):
// INT64 → FLOAT64 → DATE → BOOL → STRING; a column with only NULLs becomes STRING.
// Column names are lower-cased and trimmed.
Result<std::vector<ColumnDef>> infer_csv_schema(const std::filesystem::path& path,
                                                std::size_t sample_rows = 1000);

// Converts one CSV field to a value of `type`; unquoted empty → NULL.
Result<Value> convert_field(const CsvField& f, DataType type);

// Stable 64-bit hash of a privacy-unit value, used for shard routing.
std::uint64_t unit_hash(const Value& v);

struct ImportSpec {
  std::filesystem::path csv;
  std::vector<ColumnDef> schema;   // in CSV header order, names matching the header
  std::string privacy_unit;        // column name; empty for a public table
  std::uint32_t shard_count = 1;
  std::filesystem::path table_dir;  // shards go to table_dir/shard-<n>
  bool replace = true;               // re-import replaces the table's data (false: append)
};

struct ImportStats {
  std::uint64_t rows = 0;
  std::uint64_t rejected = 0;
  std::vector<std::uint64_t> shard_rows;
  std::vector<std::string> errors;  // first few rejection reasons
};

using ImportProgress = std::function<void(std::uint64_t bytes, std::uint64_t rows)>;

// Streams the CSV into shards by unit_hash(privacy_unit) % shard_count, so all rows of one
// unit end up together. Rows that don't convert or have no unit are rejected and counted.
// Shards are published only at the very end.
Result<ImportStats> import_csv(const ImportSpec& spec, const ImportProgress& progress = {});

}  // namespace ldb::storage
