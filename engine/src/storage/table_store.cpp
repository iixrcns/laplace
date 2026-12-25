#include "storage/table_store.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <format>
#include <system_error>

#include "common/fs.h"

namespace ldb::storage {

namespace fs = std::filesystem;
using json = nlohmann::json;

std::uint64_t Manifest::total_rows() const {
  std::uint64_t n = 0;
  for (const auto& s : segments) n += s.rows;
  return n;
}

Result<Manifest> Manifest::load(const fs::path& shard_dir) {
  Manifest m;
  const fs::path p = shard_dir / "manifest.json";
  std::error_code ec;
  if (!fs::exists(p, ec)) return m;
  auto text = read_text_file(p);
  if (!text) return std::unexpected(text.error());
  const json j = json::parse(*text, nullptr, /*allow_exceptions=*/false);
  if (j.is_discarded() || !j.is_object() || !j.contains("segments"))
    return err(Code::Corruption, std::format("{}: malformed manifest", p.string()));
  m.version = j.value("version", std::uint64_t{0});
  for (const auto& s : j["segments"]) {
    if (!s.is_object() || !s.contains("file") || !s.contains("rows"))
      return err(Code::Corruption, std::format("{}: malformed segment entry", p.string()));
    m.segments.push_back({s["file"].get<std::string>(), s["rows"].get<std::uint32_t>()});
  }
  return m;
}

Result<> Manifest::save(const fs::path& shard_dir) const {
  json segs = json::array();
  for (const auto& s : segments) segs.push_back({{"file", s.file}, {"rows", s.rows}});
  const json j = {{"version", version}, {"segments", segs}};
  return write_file_atomic(shard_dir / "manifest.json", j.dump(2));
}

Result<ShardWriter> ShardWriter::open(fs::path shard_dir, std::vector<ColumnDef> schema, bool replace) {
  std::error_code ec;
  fs::create_directories(shard_dir, ec);
  if (ec) return err(Code::IoError, std::format("create {}: {}", shard_dir.string(), ec.message()));
  ShardWriter w;
  w.dir_ = std::move(shard_dir);
  w.schema_ = std::move(schema);
  auto m = Manifest::load(w.dir_);
  if (!m) return std::unexpected(m.error());
  w.manifest_ = std::move(*m);
  if (replace) {
    for (const auto& seg : w.manifest_.segments) w.superseded_.push_back(seg.file);
    w.manifest_.segments.clear();
  }
  // Number on from the highest segment file, even one orphaned by an interrupted import.
  // Orphans are ignored or overwritten later.
  for (const auto& entry : fs::directory_iterator(w.dir_, ec)) {
    const std::string name = entry.path().filename().string();
    std::uint64_t n = 0;
    if (std::sscanf(name.c_str(), "seg-%lu.lseg", &n) == 1) w.next_seg_ = std::max(w.next_seg_, n + 1);
  }
  for (const auto& c : w.schema_) {
    w.names_.push_back(c.name);
    w.buf_.emplace_back(c.type);
  }
  return w;
}

Result<> ShardWriter::append(const std::vector<Value>& row) {
  if (row.size() != schema_.size()) return err(Code::InvalidArgument, "row width does not match schema");
  for (std::size_t i = 0; i < row.size(); ++i)
    if (!buf_[i].append(row[i]))
      return err(Code::TypeMismatch, std::format("value type does not match column {}", schema_[i].name));
  ++rows_;
  if (buf_[0].size() >= kSegmentRows) return flush();
  return {};
}

Result<> ShardWriter::flush() {
  if (buf_.empty() || buf_[0].size() == 0) return {};
  const std::string file = std::format("seg-{:06}.lseg", next_seg_++);
  auto meta = write_segment(dir_ / file, names_, buf_);
  if (!meta) return std::unexpected(meta.error());
  manifest_.segments.push_back({file, meta->row_count});
  for (auto& c : buf_) c.clear();
  return {};
}

Result<> ShardWriter::finish() {
  LDB_TRY(flush());
  ++manifest_.version;
  LDB_TRY(manifest_.save(dir_));
  // The new manifest is on disk. Nothing points to the old segments any more, delete them.
  for (const auto& f : superseded_) {
    std::error_code ec;
    fs::remove(dir_ / f, ec);
  }
  superseded_.clear();
  return {};
}

Result<std::vector<fs::path>> shard_segments(const fs::path& shard_dir) {
  auto m = Manifest::load(shard_dir);
  if (!m) return std::unexpected(m.error());
  std::vector<fs::path> out;
  for (const auto& s : m->segments) out.push_back(shard_dir / s.file);
  return out;
}

}  // namespace ldb::storage
