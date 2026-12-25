#include "storage/csv_import.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>

namespace ldb::storage {
namespace {

std::string trim_lower(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  std::string out(s);
  std::ranges::transform(out, out.begin(), [](unsigned char c) { return std::tolower(c); });
  return out;
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

std::optional<std::int64_t> as_int(std::string_view s) {
  s = trim(s);
  if (!s.empty() && s.front() == '+') s.remove_prefix(1);
  std::int64_t v = 0;
  auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || p != s.data() + s.size() || s.empty()) return std::nullopt;
  return v;
}

std::optional<double> as_double(std::string_view s) {
  s = trim(s);
  if (!s.empty() && s.front() == '+') s.remove_prefix(1);
  double v = 0;
  auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || p != s.data() + s.size() || s.empty() || !std::isfinite(v)) return std::nullopt;
  return v;
}

std::optional<bool> as_bool(std::string_view s) {
  const std::string l = trim_lower(s);
  if (l == "true" || l == "t") return true;
  if (l == "false" || l == "f") return false;
  return std::nullopt;
}

std::uint64_t mix(std::uint64_t z) {
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}

}  // namespace

// CsvReader

Result<CsvReader> CsvReader::open(const std::filesystem::path& path) {
  CsvReader r;
  r.in_.open(path, std::ios::binary);
  if (!r.in_) return err(Code::IoError, std::format("cannot open {}", path.string()));
  r.buf_.resize(1 << 20);
  return r;
}

int CsvReader::peek() {
  if (pos_ == len_) {
    in_.read(buf_.data(), std::streamsize(buf_.size()));
    len_ = static_cast<std::size_t>(in_.gcount());
    pos_ = 0;
    if (len_ == 0) return EOF;
  }
  return static_cast<unsigned char>(buf_[pos_]);
}

int CsvReader::get() {
  const int c = peek();
  if (c != EOF) {
    ++pos_;
    ++bytes_;
  }
  return c;
}

Result<bool> CsvReader::next(std::vector<CsvField>& out) {
  out.clear();
  if (peek() == EOF) return false;
  ++records_;
  CsvField f;
  for (;;) {
    int c = get();
    if (c == '"' && f.text.empty() && !f.quoted) {
      f.quoted = true;
      for (;;) {
        c = get();
        if (c == EOF)
          return err(Code::InvalidArgument, std::format("CSV record {}: unterminated quote", records_));
        if (c == '"') {
          if (peek() == '"') {
            get();
            f.text.push_back('"');
            continue;
          }
          break;
        }
        f.text.push_back(static_cast<char>(c));
      }
      c = get();
      if (c != ',' && c != '\n' && c != '\r' && c != EOF)
        return err(Code::InvalidArgument,
                   std::format("CSV record {}: unexpected character after closing quote", records_));
    }
    if (c == ',') {
      out.push_back(std::move(f));
      f = {};
      continue;
    }
    if (c == '\r') {
      if (peek() == '\n') get();
      c = '\n';
    }
    if (c == '\n' || c == EOF) {
      out.push_back(std::move(f));
      return true;
    }
    f.text.push_back(static_cast<char>(c));
  }
}

// schema inference & conversion

Result<std::vector<ColumnDef>> infer_csv_schema(const std::filesystem::path& path, std::size_t sample_rows) {
  auto r = CsvReader::open(path);
  if (!r) return std::unexpected(r.error());
  std::vector<CsvField> rec;
  auto got = r->next(rec);
  if (!got) return std::unexpected(got.error());
  if (!*got) return err(Code::InvalidArgument, "CSV file is empty (header required)");

  std::vector<ColumnDef> cols;
  for (const auto& f : rec) {
    std::string name = trim_lower(f.text);
    if (name.empty()) return err(Code::InvalidArgument, "CSV header has an empty column name");
    if (std::ranges::any_of(cols, [&](const ColumnDef& c) { return c.name == name; }))
      return err(Code::InvalidArgument, std::format("duplicate column name \"{}\"", name));
    cols.push_back({std::move(name), DataType::String});
  }
  struct Fit {
    bool i = true, d = true, date = true, b = true, any = false;
  };
  std::vector<Fit> fit(cols.size());
  for (std::size_t n = 0; n < sample_rows; ++n) {
    got = r->next(rec);
    if (!got) return std::unexpected(got.error());
    if (!*got) break;
    if (rec.size() != cols.size())
      return err(Code::InvalidArgument,
                 std::format("CSV record {} has {} fields, header has {}", r->record_number(), rec.size(), cols.size()));
    for (std::size_t c = 0; c < cols.size(); ++c) {
      const auto& f = rec[c];
      if (!f.quoted && trim(f.text).empty()) continue;  // NULL fits everything
      fit[c].any = true;
      fit[c].i = fit[c].i && as_int(f.text).has_value();
      fit[c].d = fit[c].d && as_double(f.text).has_value();
      fit[c].date = fit[c].date && parse_date(trim(f.text)).has_value();
      fit[c].b = fit[c].b && as_bool(f.text).has_value();
    }
  }
  for (std::size_t c = 0; c < cols.size(); ++c) {
    const Fit& x = fit[c];
    cols[c].type = !x.any ? DataType::String
                   : x.i  ? DataType::Int64
                   : x.d  ? DataType::Float64
                   : x.date ? DataType::Date
                   : x.b    ? DataType::Bool
                            : DataType::String;
  }
  return cols;
}

Result<Value> convert_field(const CsvField& f, DataType type) {
  if (!f.quoted && trim(f.text).empty()) return Value{};
  auto bad = [&] {
    return err(Code::TypeMismatch, std::format("invalid {} value \"{}\"", type_name(type), f.text));
  };
  switch (type) {
    case DataType::Int64:
      if (auto v = as_int(f.text)) return Value{*v};
      return bad();
    case DataType::Float64:
      if (auto v = as_double(f.text)) return Value{*v};
      return bad();
    case DataType::Date:
      if (auto v = parse_date(trim(f.text))) return Value{Date{*v}};
      return bad();
    case DataType::Bool:
      if (auto v = as_bool(f.text)) return Value{*v};
      return bad();
    case DataType::String:
      return Value{f.text};
  }
  return bad();
}

std::uint64_t unit_hash(const Value& v) {
  // FNV-1a over (type tag, canonical bytes), then a 64-bit finalizer. Never change this:
  // existing shards were laid out by this hash, on every build and platform.
  std::uint64_t h = 0xcbf29ce484222325ull;
  auto feed = [&](std::uint64_t x, int n) {
    for (int i = 0; i < n; ++i) {
      h ^= (x >> (8 * i)) & 0xFF;
      h *= 0x100000001b3ull;
    }
  };
  feed(v.index(), 1);
  if (auto* i = std::get_if<std::int64_t>(&v)) feed(static_cast<std::uint64_t>(*i), 8);
  else if (auto* b = std::get_if<bool>(&v)) feed(*b, 1);
  else if (auto* d = std::get_if<double>(&v)) feed(std::bit_cast<std::uint64_t>(*d), 8);
  else if (auto* dt = std::get_if<Date>(&v)) feed(static_cast<std::uint32_t>(dt->days), 4);
  else if (auto* s = std::get_if<std::string>(&v))
    for (unsigned char c : *s) feed(c, 1);
  return mix(h);
}

// import

Result<ImportStats> import_csv(const ImportSpec& spec, const ImportProgress& progress) {
  if (spec.shard_count == 0) return err(Code::InvalidArgument, "shard_count must be >= 1");
  auto r = CsvReader::open(spec.csv);
  if (!r) return std::unexpected(r.error());
  std::vector<CsvField> rec;
  auto got = r->next(rec);
  if (!got) return std::unexpected(got.error());
  if (!*got) return err(Code::InvalidArgument, "CSV file is empty (header required)");

  // Map schema columns to CSV positions by header name.
  std::vector<std::size_t> pos(spec.schema.size());
  for (std::size_t i = 0; i < spec.schema.size(); ++i) {
    auto it = std::ranges::find_if(rec, [&](const CsvField& f) { return trim_lower(f.text) == spec.schema[i].name; });
    if (it == rec.end())
      return err(Code::InvalidArgument, std::format("column \"{}\" not found in CSV header", spec.schema[i].name));
    pos[i] = static_cast<std::size_t>(it - rec.begin());
  }
  const std::size_t width = rec.size();
  std::optional<std::size_t> unit_col;
  if (!spec.privacy_unit.empty()) {
    auto it = std::ranges::find_if(spec.schema, [&](const ColumnDef& c) { return c.name == spec.privacy_unit; });
    if (it == spec.schema.end())
      return err(Code::InvalidArgument, std::format("privacy unit column \"{}\" is not in the schema", spec.privacy_unit));
    unit_col = static_cast<std::size_t>(it - spec.schema.begin());
  }

  std::vector<ShardWriter> shards;
  for (std::uint32_t s = 0; s < spec.shard_count; ++s) {
    auto w = ShardWriter::open(spec.table_dir / std::format("shard-{}", s), spec.schema, spec.replace);
    if (!w) return std::unexpected(w.error());
    shards.push_back(std::move(*w));
  }

  ImportStats st;
  st.shard_rows.assign(spec.shard_count, 0);
  auto reject = [&](std::string why) {
    ++st.rejected;
    if (st.errors.size() < 10) st.errors.push_back(std::format("record {}: {}", r->record_number(), why));
  };
  std::vector<Value> row(spec.schema.size());
  for (;;) {
    got = r->next(rec);
    if (!got) return std::unexpected(got.error());
    if (!*got) break;
    if (rec.size() == 1 && !rec[0].quoted && rec[0].text.empty()) continue;  // blank line
    if (rec.size() != width) {
      reject(std::format("{} fields, expected {}", rec.size(), width));
      continue;
    }
    bool ok = true;
    for (std::size_t i = 0; i < spec.schema.size() && ok; ++i) {
      auto v = convert_field(rec[pos[i]], spec.schema[i].type);
      if (!v) {
        reject(std::format("column {}: {}", spec.schema[i].name, v.error().message));
        ok = false;
      } else {
        row[i] = std::move(*v);
      }
    }
    if (!ok) continue;
    std::size_t shard = 0;
    if (unit_col) {
      if (is_null(row[*unit_col])) {
        reject("missing privacy unit");
        continue;
      }
      shard = unit_hash(row[*unit_col]) % spec.shard_count;
    } else {
      shard = st.rows % spec.shard_count;
    }
    LDB_TRY(shards[shard].append(row));
    ++st.shard_rows[shard];
    ++st.rows;
    if (progress && st.rows % 65'536 == 0) progress(r->bytes_read(), st.rows);
  }
  for (auto& w : shards) LDB_TRY(w.finish());
  if (progress) progress(r->bytes_read(), st.rows);
  return st;
}

}  // namespace ldb::storage
