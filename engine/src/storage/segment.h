#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "common/result.h"
#include "common/types.h"
#include "storage/column.h"

namespace ldb::storage {

inline constexpr std::size_t kSegmentRows = 65'536;
inline constexpr std::uint32_t kSegmentVersion = 1;

enum class Encoding : std::uint8_t { Plain = 0, BitPack = 1, Dict = 2, Rle = 3 };
enum class Compression : std::uint8_t { None = 0, Lz4 = 1, Zstd = 2 };

// Min/max of the non-NULL values: i/d for numeric types, s for strings. A string longer than
// kMaxStatString leaves the bound out, and then we just don't prune by it.
struct ColumnStats {
  bool has_minmax = false;
  std::int64_t min_i = 0, max_i = 0;
  double min_d = 0, max_d = 0;
  std::string min_s, max_s;
  std::uint32_t null_count = 0;
};
inline constexpr std::size_t kMaxStatString = 64;

struct ColumnMeta {
  std::string name;
  DataType type = DataType::Int64;
  Encoding encoding = Encoding::Plain;
  Compression compression = Compression::None;
  std::uint64_t offset = 0;    // of the stored chunk within the file
  std::uint64_t size = 0;      // stored (possibly compressed) bytes
  std::uint64_t raw_size = 0;  // encoded bytes before compression
  std::uint32_t crc = 0;       // crc32c of the stored bytes
  ColumnStats stats;
};

struct SegmentMeta {
  std::uint32_t row_count = 0;
  std::vector<ColumnMeta> columns;
};

struct WriteOptions {
  bool allow_compression = true;
  int zstd_level = 3;
};

// Writes one immutable segment (SPEC §4.3) atomically. All columns must have
// the same length, at most kSegmentRows.
Result<SegmentMeta> write_segment(const std::filesystem::path& path,
                                  const std::vector<std::string>& names,
                                  const std::vector<Column>& columns,
                                  const WriteOptions& opts = {});

// Reads a whole segment file into memory and validates magic, version and footer CRC.
// Column chunks are CRC-checked and decoded on demand.
class SegmentReader {
 public:
  static Result<SegmentReader> open(const std::filesystem::path& path);

  const SegmentMeta& meta() const { return meta_; }
  std::uint32_t row_count() const { return meta_.row_count; }
  std::optional<std::size_t> column_index(std::string_view name) const;
  Result<Column> read_column(std::size_t index) const;

 private:
  std::vector<std::byte> data_;
  SegmentMeta meta_;
};

// Exposed for tests.
std::vector<std::byte> encode_column(const Column& c, Encoding& chosen);
Result<Column> decode_column(DataType type, Encoding enc, std::span<const std::byte> data,
                             std::uint32_t rows);

}  // namespace ldb::storage
