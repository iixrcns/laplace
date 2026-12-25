#include "storage/segment.h"

#include <lz4.h>
#include <zstd.h>

#include <algorithm>
#include <cmath>
#include <bit>
#include <format>
#include <unordered_map>

#include "common/bytes.h"
#include "common/crc32c.h"
#include "common/fs.h"

namespace ldb::storage {
namespace {

constexpr std::string_view kMagic = "LAPLSEG1";
constexpr std::size_t kAlign = 64;

std::unexpected<Error> corrupt(std::string msg) { return err(Code::Corruption, std::move(msg)); }

unsigned bit_width_of(std::uint64_t range) {
  return range == 0 ? 0u : static_cast<unsigned>(64 - std::countl_zero(range));
}

std::size_t packed_bytes(std::size_t n, unsigned w) { return (n * w + 7) / 8; }

void pack(ByteWriter& out, const std::vector<std::uint64_t>& vals, unsigned w) {
  if (w == 0) return;
  std::vector<std::byte> buf(packed_bytes(vals.size(), w));
  std::size_t bit = 0;
  for (std::uint64_t v : vals) {
    for (unsigned b = 0; b < w;) {
      const std::size_t byte = bit / 8;
      const unsigned off = bit % 8;
      const unsigned take = std::min(8 - off, w - b);
      const auto chunk = static_cast<std::uint8_t>((v >> b) & ((1u << take) - 1));
      buf[byte] |= std::byte(chunk << off);
      b += take;
      bit += take;
    }
  }
  out.bytes(buf);
}

bool unpack(ByteReader& in, std::size_t n, unsigned w, std::vector<std::uint64_t>& out) {
  out.assign(n, 0);
  if (w == 0) return true;
  if (w > 64) return false;
  auto buf = in.bytes(packed_bytes(n, w));
  if (!in.ok()) return false;
  std::size_t bit = 0;
  for (std::size_t i = 0; i < n; ++i) {
    std::uint64_t v = 0;
    for (unsigned b = 0; b < w;) {
      const std::size_t byte = bit / 8;
      const unsigned off = bit % 8;
      const unsigned take = std::min(8 - off, w - b);
      const std::uint64_t chunk = (std::to_integer<std::uint64_t>(buf[byte]) >> off) & ((1u << take) - 1);
      v |= chunk << b;
      b += take;
      bit += take;
    }
    out[i] = v;
  }
  return true;
}

void put_plain_strings(ByteWriter& out, const std::vector<std::string>& strs) {
  std::uint32_t off = 0;
  out.u32(off);
  for (const auto& s : strs) out.u32(off += static_cast<std::uint32_t>(s.size()));
  for (const auto& s : strs) out.raw(s);
}

bool get_plain_strings(ByteReader& in, std::size_t n, std::vector<std::string>& out) {
  std::vector<std::uint32_t> offs(n + 1);
  for (auto& o : offs) o = in.u32();
  if (!in.ok() || offs[0] != 0) return false;
  for (std::size_t i = 0; i < n; ++i)
    if (offs[i + 1] < offs[i]) return false;
  auto body = in.bytes(offs[n]);
  if (!in.ok()) return false;
  out.resize(n);
  const char* p = reinterpret_cast<const char*>(body.data());
  for (std::size_t i = 0; i < n; ++i) out[i].assign(p + offs[i], offs[i + 1] - offs[i]);
  return true;
}

ColumnStats compute_stats(const Column& c) {
  ColumnStats st;
  st.null_count = static_cast<std::uint32_t>(c.null_count());
  const std::size_t n = c.size();
  for (std::size_t i = 0; i < n; ++i) {
    if (c.is_null(i)) continue;
    switch (c.type) {
      case DataType::Float64: {
        const double v = c.dbls[i];
        if (std::isnan(v)) break;
        if (!st.has_minmax) st.min_d = st.max_d = v;
        st.min_d = std::min(st.min_d, v);
        st.max_d = std::max(st.max_d, v);
        st.has_minmax = true;
        break;
      }
      case DataType::String: {
        const auto& v = c.strs[i];
        if (!st.has_minmax) st.min_s = st.max_s = v;
        if (v < st.min_s) st.min_s = v;
        if (v > st.max_s) st.max_s = v;
        st.has_minmax = true;
        break;
      }
      default: {
        const std::int64_t v = c.ints[i];
        if (!st.has_minmax) st.min_i = st.max_i = v;
        st.min_i = std::min(st.min_i, v);
        st.max_i = std::max(st.max_i, v);
        st.has_minmax = true;
      }
    }
  }
  if (c.type == DataType::String &&
      (st.min_s.size() > kMaxStatString || st.max_s.size() > kMaxStatString)) {
    st.has_minmax = false;
    st.min_s.clear();
    st.max_s.clear();
  }
  return st;
}

std::vector<std::byte> try_compress(std::span<const std::byte> raw, Compression& chosen,
                                    const WriteOptions& opts) {
  chosen = Compression::None;
  if (!opts.allow_compression || raw.size() < 256) return {};
  std::vector<std::byte> best;
  {
    std::vector<std::byte> out(static_cast<std::size_t>(LZ4_compressBound(int(raw.size()))));
    const int n = LZ4_compress_default(reinterpret_cast<const char*>(raw.data()),
                                       reinterpret_cast<char*>(out.data()), int(raw.size()),
                                       int(out.size()));
    if (n > 0) {
      out.resize(std::size_t(n));
      best = std::move(out);
      chosen = Compression::Lz4;
    }
  }
  {
    std::vector<std::byte> out(ZSTD_compressBound(raw.size()));
    const std::size_t n = ZSTD_compress(out.data(), out.size(), raw.data(), raw.size(), opts.zstd_level);
    if (!ZSTD_isError(n) && (best.empty() || n < best.size())) {
      out.resize(n);
      best = std::move(out);
      chosen = Compression::Zstd;
    }
  }
  if (best.empty() || best.size() * 10 > raw.size() * 9) {  // < 10% gain: not worth it
    chosen = Compression::None;
    return {};
  }
  return best;
}

}  // namespace

std::vector<std::byte> encode_column(const Column& c, Encoding& chosen) {
  ByteWriter out;
  const std::size_t n = c.size();
  out.u8(c.has_nulls() ? 1 : 0);
  if (c.has_nulls()) {
    std::vector<std::byte> bm((n + 7) / 8);
    for (std::size_t i = 0; i < n; ++i)
      if (!c.is_null(i)) bm[i / 8] |= std::byte(1u << (i % 8));
    out.bytes(bm);
  }

  switch (c.type) {
    case DataType::Float64:
      chosen = Encoding::Plain;
      for (double d : c.dbls) out.f64(d);
      break;

    case DataType::String: {
      std::unordered_map<std::string_view, std::uint32_t> ids;
      std::vector<std::string> dict;
      std::vector<std::uint64_t> codes(n);
      std::size_t plain = 4 * (n + 1);
      for (std::size_t i = 0; i < n; ++i) {
        plain += c.strs[i].size();
        auto [it, fresh] = ids.try_emplace(c.strs[i], static_cast<std::uint32_t>(dict.size()));
        if (fresh) dict.push_back(c.strs[i]);
        codes[i] = it->second;
      }
      std::size_t dict_bytes = 4 + 4 * (dict.size() + 1) + 1;
      for (const auto& s : dict) dict_bytes += s.size();
      const unsigned w = bit_width_of(dict.empty() ? 0 : dict.size() - 1);
      dict_bytes += packed_bytes(n, w);
      if (dict_bytes < plain) {
        chosen = Encoding::Dict;
        out.u32(static_cast<std::uint32_t>(dict.size()));
        put_plain_strings(out, dict);
        out.u8(static_cast<std::uint8_t>(w));
        pack(out, codes, w);
      } else {
        chosen = Encoding::Plain;
        put_plain_strings(out, c.strs);
      }
      break;
    }

    default: {  // Bool, Int64, Date
      std::int64_t lo = 0, hi = 0;
      bool first = true;
      std::size_t runs = 0;
      for (std::size_t i = 0; i < n; ++i) {
        if (i == 0 || c.ints[i] != c.ints[i - 1]) ++runs;
        if (c.is_null(i)) continue;
        if (first) lo = hi = c.ints[i], first = false;
        lo = std::min(lo, c.ints[i]);
        hi = std::max(hi, c.ints[i]);
      }
      const unsigned w = bit_width_of(static_cast<std::uint64_t>(hi) - static_cast<std::uint64_t>(lo));
      const std::size_t plain = 8 * n;
      const std::size_t bitpack = 9 + packed_bytes(n, w);
      const std::size_t rle = 4 + 12 * runs;
      if (rle < bitpack && rle < plain) {
        chosen = Encoding::Rle;
        out.u32(static_cast<std::uint32_t>(runs));
        for (std::size_t i = 0; i < n;) {
          std::size_t j = i;
          while (j < n && c.ints[j] == c.ints[i]) ++j;
          out.i64(c.ints[i]);
          out.u32(static_cast<std::uint32_t>(j - i));
          i = j;
        }
      } else if (bitpack < plain) {
        chosen = Encoding::BitPack;
        out.i64(lo);
        out.u8(static_cast<std::uint8_t>(w));
        std::vector<std::uint64_t> deltas(n);
        for (std::size_t i = 0; i < n; ++i)
          deltas[i] = c.is_null(i) ? 0 : static_cast<std::uint64_t>(c.ints[i]) - static_cast<std::uint64_t>(lo);
        pack(out, deltas, w);
      } else {
        chosen = Encoding::Plain;
        for (std::int64_t v : c.ints) out.i64(v);
      }
    }
  }
  return std::move(out.buf());
}

Result<Column> decode_column(DataType type, Encoding enc, std::span<const std::byte> data,
                             std::uint32_t rows) {
  ByteReader in(data);
  Column c(type);
  const std::size_t n = rows;
  const bool has_nulls = in.u8() != 0;
  if (has_nulls) {
    auto bm = in.bytes((n + 7) / 8);
    if (!in.ok()) return corrupt("truncated null bitmap");
    c.valid.resize(n);
    for (std::size_t i = 0; i < n; ++i)
      c.valid[i] = (std::to_integer<unsigned>(bm[i / 8]) >> (i % 8)) & 1;
  }

  switch (type) {
    case DataType::Float64:
      if (enc != Encoding::Plain) return corrupt("bad encoding for FLOAT64");
      c.dbls.resize(n);
      for (auto& d : c.dbls) d = in.f64();
      break;
    case DataType::String:
      if (enc == Encoding::Plain) {
        if (!get_plain_strings(in, n, c.strs)) return corrupt("bad string column");
      } else if (enc == Encoding::Dict) {
        std::vector<std::string> dict;
        const std::uint32_t dn = in.u32();
        if (!in.ok() || dn > n) return corrupt("bad dictionary size");
        if (!get_plain_strings(in, dn, dict)) return corrupt("bad dictionary");
        const unsigned w = in.u8();
        std::vector<std::uint64_t> codes;
        if (!unpack(in, n, w, codes)) return corrupt("bad dictionary codes");
        c.strs.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
          if (codes[i] >= dict.size()) return corrupt("dictionary code out of range");
          c.strs[i] = dict[codes[i]];
        }
      } else {
        return corrupt("bad encoding for STRING");
      }
      break;
    default:
      c.ints.resize(n);
      if (enc == Encoding::Plain) {
        for (auto& v : c.ints) v = in.i64();
      } else if (enc == Encoding::BitPack) {
        const std::int64_t base = in.i64();
        const unsigned w = in.u8();
        std::vector<std::uint64_t> d;
        if (!unpack(in, n, w, d)) return corrupt("bad bit-packed column");
        for (std::size_t i = 0; i < n; ++i)
          c.ints[i] = static_cast<std::int64_t>(static_cast<std::uint64_t>(base) + d[i]);
      } else if (enc == Encoding::Rle) {
        const std::uint32_t runs = in.u32();
        std::size_t i = 0;
        for (std::uint32_t r = 0; r < runs && in.ok(); ++r) {
          const std::int64_t v = in.i64();
          const std::uint32_t len = in.u32();
          if (i + len > n) return corrupt("RLE overflow");
          std::fill_n(c.ints.begin() + std::ptrdiff_t(i), len, v);
          i += len;
        }
        if (i != n) return corrupt("RLE length mismatch");
      } else {
        return corrupt("bad integer encoding");
      }
      if (has_nulls)
        for (std::size_t i = 0; i < n; ++i)
          if (!c.valid[i]) c.ints[i] = 0;
  }
  if (!in.ok() || in.remaining() != 0) return corrupt("column chunk size mismatch");
  return c;
}

Result<SegmentMeta> write_segment(const std::filesystem::path& path,
                                  const std::vector<std::string>& names,
                                  const std::vector<Column>& columns, const WriteOptions& opts) {
  if (names.size() != columns.size()) return err(Code::InvalidArgument, "names/columns mismatch");
  if (columns.empty()) return err(Code::InvalidArgument, "segment needs at least one column");
  const std::size_t rows = columns[0].size();
  if (rows > kSegmentRows) return err(Code::InvalidArgument, "too many rows for one segment");
  for (const auto& c : columns)
    if (c.size() != rows) return err(Code::InvalidArgument, "columns have different lengths");

  ByteWriter file;
  file.raw(kMagic);
  file.u32(kSegmentVersion);
  file.pad_to(kAlign);

  SegmentMeta meta;
  meta.row_count = static_cast<std::uint32_t>(rows);
  for (std::size_t i = 0; i < columns.size(); ++i) {
    ColumnMeta cm;
    cm.name = names[i];
    cm.type = columns[i].type;
    cm.stats = compute_stats(columns[i]);
    std::vector<std::byte> raw = encode_column(columns[i], cm.encoding);
    cm.raw_size = raw.size();
    std::vector<std::byte> comp = try_compress(raw, cm.compression, opts);
    const auto& stored = cm.compression == Compression::None ? raw : comp;
    cm.offset = file.size();
    cm.size = stored.size();
    cm.crc = crc32c(stored);
    file.bytes(stored);
    file.pad_to(kAlign);
    meta.columns.push_back(std::move(cm));
  }

  ByteWriter footer;
  footer.u32(meta.row_count);
  footer.u16(static_cast<std::uint16_t>(meta.columns.size()));
  for (const auto& cm : meta.columns) {
    footer.str(cm.name);
    footer.u8(static_cast<std::uint8_t>(cm.type));
    footer.u8(static_cast<std::uint8_t>(cm.encoding));
    footer.u8(static_cast<std::uint8_t>(cm.compression));
    footer.u64(cm.offset);
    footer.u64(cm.size);
    footer.u64(cm.raw_size);
    footer.u32(cm.crc);
    footer.u32(cm.stats.null_count);
    footer.u8(cm.stats.has_minmax ? 1 : 0);
    if (cm.type == DataType::String) {
      footer.str(cm.stats.min_s);
      footer.str(cm.stats.max_s);
    } else if (cm.type == DataType::Float64) {
      footer.f64(cm.stats.min_d);
      footer.f64(cm.stats.max_d);
    } else {
      footer.i64(cm.stats.min_i);
      footer.i64(cm.stats.max_i);
    }
  }
  file.bytes(footer.buf());
  file.u32(static_cast<std::uint32_t>(footer.size()));
  file.u32(crc32c(footer.buf()));
  file.raw(kMagic);

  LDB_TRY(write_file_atomic(path, file.buf()));
  return meta;
}

Result<SegmentReader> SegmentReader::open(const std::filesystem::path& path) {
  SegmentReader r;
  auto data = read_file(path);
  if (!data) return std::unexpected(data.error());
  r.data_ = std::move(*data);
  const auto& d = r.data_;
  const std::size_t trailer = 4 + 4 + kMagic.size();
  if (d.size() < kAlign + trailer) return corrupt(std::format("{}: file too small", path.string()));
  auto magic_at = [&](std::size_t off) {
    return std::equal(kMagic.begin(), kMagic.end(), reinterpret_cast<const char*>(d.data()) + off);
  };
  if (!magic_at(0) || !magic_at(d.size() - kMagic.size()))
    return corrupt(std::format("{}: bad magic", path.string()));

  ByteReader head{std::span(d).subspan(kMagic.size(), 4)};
  if (head.u32() != kSegmentVersion) return corrupt(std::format("{}: unsupported version", path.string()));

  ByteReader tail{std::span(d).subspan(d.size() - trailer, 8)};
  const std::uint32_t footer_len = tail.u32();
  const std::uint32_t footer_crc = tail.u32();
  if (footer_len > d.size() - trailer - kAlign) return corrupt(std::format("{}: bad footer length", path.string()));
  auto footer = std::span(d).subspan(d.size() - trailer - footer_len, footer_len);
  if (crc32c(footer) != footer_crc) return corrupt(std::format("{}: footer checksum mismatch", path.string()));

  ByteReader in(footer);
  r.meta_.row_count = in.u32();
  const std::uint16_t ncols = in.u16();
  for (std::uint16_t i = 0; i < ncols && in.ok(); ++i) {
    ColumnMeta cm;
    cm.name = in.str();
    cm.type = static_cast<DataType>(in.u8());
    cm.encoding = static_cast<Encoding>(in.u8());
    cm.compression = static_cast<Compression>(in.u8());
    cm.offset = in.u64();
    cm.size = in.u64();
    cm.raw_size = in.u64();
    cm.crc = in.u32();
    cm.stats.null_count = in.u32();
    cm.stats.has_minmax = in.u8() != 0;
    if (cm.type == DataType::String) {
      cm.stats.min_s = in.str();
      cm.stats.max_s = in.str();
    } else if (cm.type == DataType::Float64) {
      cm.stats.min_d = in.f64();
      cm.stats.max_d = in.f64();
    } else {
      cm.stats.min_i = in.i64();
      cm.stats.max_i = in.i64();
    }
    if (cm.offset + cm.size > d.size() - trailer - footer_len)
      return corrupt(std::format("{}: column {} out of bounds", path.string(), cm.name));
    r.meta_.columns.push_back(std::move(cm));
  }
  if (!in.ok() || in.remaining() != 0) return corrupt(std::format("{}: malformed footer", path.string()));
  return r;
}

std::optional<std::size_t> SegmentReader::column_index(std::string_view name) const {
  for (std::size_t i = 0; i < meta_.columns.size(); ++i)
    if (meta_.columns[i].name == name) return i;
  return std::nullopt;
}

Result<Column> SegmentReader::read_column(std::size_t index) const {
  if (index >= meta_.columns.size()) return err(Code::Internal, "column index out of range");
  const ColumnMeta& cm = meta_.columns[index];
  auto stored = std::span(data_).subspan(cm.offset, cm.size);
  if (crc32c(stored) != cm.crc) return corrupt(std::format("column {}: checksum mismatch", cm.name));
  std::vector<std::byte> raw;
  std::span<const std::byte> enc = stored;
  if (cm.compression == Compression::Lz4) {
    raw.resize(cm.raw_size);
    const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(stored.data()),
                                      reinterpret_cast<char*>(raw.data()), int(stored.size()),
                                      int(raw.size()));
    if (n < 0 || std::size_t(n) != cm.raw_size) return corrupt("lz4 decompression failed");
    enc = raw;
  } else if (cm.compression == Compression::Zstd) {
    raw.resize(cm.raw_size);
    const std::size_t n = ZSTD_decompress(raw.data(), raw.size(), stored.data(), stored.size());
    if (ZSTD_isError(n) || n != cm.raw_size) return corrupt("zstd decompression failed");
    enc = raw;
  } else if (cm.compression != Compression::None) {
    return corrupt("unknown compression");
  }
  return decode_column(cm.type, cm.encoding, enc, meta_.row_count);
}

}  // namespace ldb::storage
