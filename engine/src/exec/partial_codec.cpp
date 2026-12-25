#include "exec/partial_codec.h"

#include <format>

#include "common/bytes.h"

namespace ldb::exec {
namespace {

constexpr std::string_view kMagic = "LDBP";
constexpr std::uint32_t kVersion = 1;

void put_value(ByteWriter& w, const Value& v) {
  w.u8(std::uint8_t(v.index()));
  if (auto* i = std::get_if<std::int64_t>(&v)) w.i64(*i);
  else if (auto* b = std::get_if<bool>(&v)) w.u8(*b);
  else if (auto* d = std::get_if<double>(&v)) w.f64(*d);
  else if (auto* dt = std::get_if<Date>(&v)) w.u32(std::uint32_t(dt->days));
  else if (auto* s = std::get_if<std::string>(&v)) w.str(*s);
}

std::optional<Value> get_value(ByteReader& r) {
  switch (r.u8()) {
    case 0: return Value{};
    case 1: return Value{r.u8() != 0};
    case 2: return Value{r.i64()};
    case 3: return Value{r.f64()};
    case 4: return Value{r.str()};
    case 5: return Value{Date{std::int32_t(r.u32())}};
    default: return std::nullopt;
  }
}

}  // namespace

std::vector<std::byte> encode_partial(const PartialResult& p, std::size_t n_aggs) {
  ByteWriter w;
  w.raw(kMagic);
  w.u32(kVersion);
  w.u64(p.rows_scanned);
  w.u64(p.rows_after_filter);
  w.u32(std::uint32_t(n_aggs));
  w.u64(p.groups.size());
  for (const auto& [key, g] : p.groups) {
    w.str(key);
    w.u32(std::uint32_t(g.key.size()));
    for (const auto& v : g.key) put_value(w, v);
    w.u64(g.units);
    for (std::size_t a = 0; a < n_aggs; ++a) {
      const AggAcc& s = g.aggs[a];
      w.i64(s.count);
      const auto u = static_cast<unsigned __int128>(s.sum_q);
      w.u64(std::uint64_t(u));
      w.u64(std::uint64_t(u >> 64));
      w.u32(std::uint32_t(s.distinct.size()));
      for (const auto& d : s.distinct) w.str(d);
    }
  }
  return std::move(w.buf());
}

Result<PartialResult> decode_partial(std::span<const std::byte> data, std::size_t n_aggs) {
  auto bad = [](std::string what) { return err(Code::Corruption, "partial result: " + what); };
  ByteReader r(data);
  auto magic = r.bytes(4);
  if (!r.ok() || std::string_view(reinterpret_cast<const char*>(magic.data()), 4) != kMagic) return bad("bad magic");
  if (r.u32() != kVersion) return bad("unsupported version");
  PartialResult p;
  p.rows_scanned = r.u64();
  p.rows_after_filter = r.u64();
  if (r.u32() != n_aggs) return bad(std::format("aggregate count mismatch (expected {})", n_aggs));
  const std::uint64_t n = r.u64();
  for (std::uint64_t i = 0; i < n && r.ok(); ++i) {
    std::string key = r.str();
    GroupAcc g;
    const std::uint32_t nk = r.u32();
    if (nk > 1024) return bad("too many key columns");
    for (std::uint32_t k = 0; k < nk; ++k) {
      auto v = get_value(r);
      if (!v) return bad("bad value tag");
      g.key.push_back(std::move(*v));
    }
    g.units = r.u64();
    g.aggs.resize(n_aggs);
    for (std::size_t a = 0; a < n_aggs; ++a) {
      AggAcc& s = g.aggs[a];
      s.count = r.i64();
      const std::uint64_t lo = r.u64(), hi = r.u64();
      s.sum_q = static_cast<__int128>((static_cast<unsigned __int128>(hi) << 64) | lo);
      const std::uint32_t nd = r.u32();
      if (nd > r.remaining()) return bad("distinct set too large");
      for (std::uint32_t d = 0; d < nd && r.ok(); ++d) s.distinct.insert(r.str());
    }
    if (!p.groups.try_emplace(std::move(key), std::move(g)).second) return bad("duplicate group");
  }
  if (!r.ok() || r.remaining() != 0) return bad("truncated or trailing data");
  return p;
}

}  // namespace ldb::exec
