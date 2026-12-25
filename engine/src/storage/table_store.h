#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "common/result.h"
#include "storage/column.h"
#include "storage/segment.h"

namespace ldb::storage {

struct ColumnDef {
  std::string name;
  DataType type = DataType::Int64;
  friend bool operator==(const ColumnDef&, const ColumnDef&) = default;
};

// manifest.json of one shard directory (SPEC §4.1): the list of live segments.
struct Manifest {
  std::uint64_t version = 0;
  struct Entry {
    std::string file;
    std::uint32_t rows = 0;
  };
  std::vector<Entry> segments;

  std::uint64_t total_rows() const;
  static Result<Manifest> load(const std::filesystem::path& shard_dir);  // missing → empty
  Result<> save(const std::filesystem::path& shard_dir) const;           // atomic
};

// Appends rows to one shard, starting a new segment every kSegmentRows rows. Nobody sees the
// segments until finish() swaps in a new manifest, so a failed import changes nothing.
class ShardWriter {
 public:
  // With replace = true, finish() publishes ONLY the new segments (re-import). The old files are
  // deleted after the new manifest is safely on disk.
  static Result<ShardWriter> open(std::filesystem::path shard_dir, std::vector<ColumnDef> schema,
                                  bool replace = false);

  // `row` has one value per schema column (NULL allowed).
  Result<> append(const std::vector<Value>& row);
  Result<> finish();
  std::uint64_t rows_written() const { return rows_; }

 private:
  Result<> flush();

  std::filesystem::path dir_;
  std::vector<ColumnDef> schema_;
  std::vector<std::string> names_;
  std::vector<Column> buf_;
  Manifest manifest_;
  std::vector<std::string> superseded_;  // segment files to delete after a replacing finish()
  std::uint64_t next_seg_ = 1;
  std::uint64_t rows_ = 0;
};

// Lists segment files of a shard in manifest order.
Result<std::vector<std::filesystem::path>> shard_segments(const std::filesystem::path& shard_dir);

}  // namespace ldb::storage
