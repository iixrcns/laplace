#include "exec/shard_exec.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <unordered_map>
#include <unordered_set>

#include "exec/eval.h"
#include "plan/binder.h"
#include "storage/segment.h"
#include "storage/table_store.h"

namespace ldb::exec {

using plan::AggKind;
using plan::BExpr;
using plan::BKind;
using plan::BoundQuery;
using privacy::PrivacyPlan;
using storage::Column;

// keys

void encode_value(const Value& v, std::string& out) {
  out.push_back(char(v.index()));
  auto put = [&](std::uint64_t x, int n) {
    for (int i = 0; i < n; ++i) out.push_back(char((x >> (8 * i)) & 0xFF));
  };
  if (auto* i = std::get_if<std::int64_t>(&v)) put(std::uint64_t(*i), 8);
  else if (auto* b = std::get_if<bool>(&v)) put(*b, 1);
  else if (auto* d = std::get_if<double>(&v)) put(std::bit_cast<std::uint64_t>(*d == 0.0 ? 0.0 : *d), 8);
  else if (auto* dt = std::get_if<Date>(&v)) put(std::uint32_t(dt->days), 4);
  else if (auto* s = std::get_if<std::string>(&v)) {
    put(s->size(), 4);
    out += *s;
  }
}

std::string encode_key(const std::vector<Value>& key) {
  std::string out;
  for (const auto& v : key) encode_value(v, out);
  return out;
}

namespace {

// Appends the same bytes as encode_value(c.get(i), out), but without building a Value.
// A Value copies strings, and doing that for every row was slow.
void encode_cell(const Column& c, std::size_t i, std::string& out) {
  auto put = [&](std::uint64_t x, int n) {
    for (int b = 0; b < n; ++b) out.push_back(char((x >> (8 * b)) & 0xFF));
  };
  if (c.is_null(i)) {
    out.push_back(char(0));  // std::monostate
    return;
  }
  switch (c.type) {
    case DataType::Bool:
      out.push_back(char(1));
      put(c.ints[i] != 0, 1);
      return;
    case DataType::Int64:
      out.push_back(char(2));
      put(std::uint64_t(c.ints[i]), 8);
      return;
    case DataType::Float64:
      out.push_back(char(3));
      put(std::bit_cast<std::uint64_t>(c.dbls[i] == 0.0 ? 0.0 : c.dbls[i]), 8);
      return;
    case DataType::String:
      out.push_back(char(4));
      put(c.strs[i].size(), 4);
      out += c.strs[i];
      return;
    case DataType::Date:
      out.push_back(char(5));
      put(std::uint32_t(std::int32_t(c.ints[i])), 4);
      return;
  }
}

struct StringHash {
  using is_transparent = void;
  std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};
// Gives every distinct encoded key a small dense id. Looking up a known key allocates nothing.
using Interner = std::unordered_map<std::string, std::uint32_t, StringHash, std::equal_to<>>;

std::uint32_t intern(Interner& m, std::vector<const std::string*>& names, const std::string& key, bool& fresh) {
  if (auto it = m.find(std::string_view(key)); it != m.end()) {
    fresh = false;
    return it->second;
  }
  auto [it, _] = m.emplace(key, std::uint32_t(names.size()));
  names.push_back(&it->first);  // unordered_map nodes are stable
  fresh = true;
  return it->second;
}

// rank[id] = position of names[id] in byte-wise order of the encoded keys.
std::vector<std::uint32_t> ranks_by_name(const std::vector<const std::string*>& names) {
  std::vector<std::uint32_t> order(names.size());
  for (std::uint32_t i = 0; i < order.size(); ++i) order[i] = i;
  std::ranges::sort(order, [&](std::uint32_t a, std::uint32_t b) { return *names[a] < *names[b]; });
  std::vector<std::uint32_t> rank(names.size());
  for (std::uint32_t r = 0; r < order.size(); ++r) rank[order[r]] = r;
  return rank;
}

}  // namespace

void PartialResult::merge(PartialResult&& other) {
  rows_scanned += other.rows_scanned;
  rows_after_filter += other.rows_after_filter;
  for (auto& [k, g] : other.groups) {
    auto [it, fresh] = groups.try_emplace(k, std::move(g));
    if (fresh) continue;
    GroupAcc& dst = it->second;
    dst.units += g.units;
    for (std::size_t i = 0; i < dst.aggs.size(); ++i) {
      dst.aggs[i].count += g.aggs[i].count;
      dst.aggs[i].sum_q += g.aggs[i].sum_q;
      dst.aggs[i].distinct.merge(g.aggs[i].distinct);
    }
  }
}

namespace {

void collect_slots(const BExpr& e, std::unordered_set<std::uint32_t>& out) {
  if (e.kind == BKind::Slot) out.insert(e.slot);
  for (const auto& a : e.args) collect_slots(*a, out);
}

// Rows of all tables joined so far: one column per global slot (unfilled slots empty).
struct Rows {
  std::vector<Column> cols;
  std::size_t n = 0;
};

Batch batch_of(const Rows& r) {
  Batch b;
  b.rows = r.n;
  for (const auto& c : r.cols) b.slots.push_back(&c);
  return b;
}

Result<> filter_rows(Rows& r, const std::vector<plan::BExprPtr>& preds) {
  for (const auto& p : preds) {
    if (r.n == 0) return {};
    auto mask = eval(*p, batch_of(r));
    if (!mask) return std::unexpected(mask.error());
    auto keep = true_rows(*mask);
    if (keep.size() == r.n) continue;
    for (auto& c : r.cols)
      if (c.size() == r.n) c = gather(c, keep);
    r.n = keep.size();
  }
  return {};
}

// Scans one shard of table `ti`, applying the conjuncts that only touch this table.
Result<Rows> scan_table(const BoundQuery& q, std::uint32_t ti, const std::filesystem::path& dir, std::uint32_t shard,
                        const std::vector<plan::BExprPtr>& preds, std::uint64_t& scanned, std::stop_token stop) {
  Rows out;
  out.cols.resize(q.slots.size());
  std::vector<std::uint32_t> my_slots;
  for (std::uint32_t s = 0; s < q.slots.size(); ++s)
    if (q.slots[s].table == ti) {
      my_slots.push_back(s);
      out.cols[s] = Column(q.slots[s].type);
    }
  auto segs = storage::shard_segments(dir / std::format("shard-{}", shard));
  if (!segs) return std::unexpected(segs.error());
  for (const auto& path : *segs) {
    if (stop.stop_requested()) return err(Code::QueryCanceled, "canceling statement due to user request");
    auto seg = storage::SegmentReader::open(path);
    if (!seg) return std::unexpected(seg.error());
    Rows part;
    part.cols.resize(q.slots.size());
    part.n = seg->row_count();
    scanned += part.n;
    for (auto s : my_slots) {
      auto idx = seg->column_index(q.slots[s].column);
      if (!idx) return err(Code::Corruption, std::format("segment {} lacks column {}", path.string(), q.slots[s].column));
      auto col = seg->read_column(*idx);
      if (!col) return std::unexpected(col.error());
      if (col->type != q.slots[s].type) return err(Code::Corruption, std::format("column {} has unexpected type", q.slots[s].column));
      part.cols[s] = std::move(*col);
    }
    LDB_TRY(filter_rows(part, preds));
    for (auto s : my_slots) out.cols[s].append_range(part.cols[s], 0, part.n);
    out.n += part.n;
  }
  return out;
}

// Inner hash join of `left` (tables < right_table) with `right` on the privacy unit.
Rows join_on_unit(const BoundQuery& q, Rows left, Rows right, std::uint32_t right_table) {
  const Column& lk = left.cols[q.tables[0].unit_slot];
  const Column& rk = right.cols[q.tables[right_table].unit_slot];
  std::unordered_map<std::string, std::vector<std::uint32_t>> build;
  std::string key;
  for (std::size_t i = 0; i < right.n; ++i) {
    if (rk.is_null(i)) continue;
    key.clear();
    encode_value(rk.get(i), key);
    build[key].push_back(std::uint32_t(i));
  }
  std::vector<std::uint32_t> li, ri;
  for (std::size_t i = 0; i < left.n; ++i) {
    if (lk.is_null(i)) continue;
    key.clear();
    encode_value(lk.get(i), key);
    auto it = build.find(key);
    if (it == build.end()) continue;
    for (auto r : it->second) {
      li.push_back(std::uint32_t(i));
      ri.push_back(r);
    }
  }
  Rows out;
  out.cols.resize(q.slots.size());
  out.n = li.size();
  for (std::uint32_t s = 0; s < q.slots.size(); ++s) {
    if (q.slots[s].table < right_table) out.cols[s] = gather(left.cols[s], li);
    else if (q.slots[s].table == right_table) out.cols[s] = gather(right.cols[s], ri);
  }
  return out;
}

std::int64_t quantize(const Column& c, std::size_t i, const privacy::AggPlan& ap) {
  std::int64_t q;
  if (c.type == DataType::Int64) {
    q = c.ints[i];
  } else {
    const double x = std::nearbyint(c.dbls[i] / ap.granularity);
    q = x < double(ap.lower_q) ? ap.lower_q : x > double(ap.upper_q) ? ap.upper_q : std::int64_t(x);
  }
  return std::clamp(q, ap.lower_q, ap.upper_q);
}

// Uniformly keeps `want` of the elements of `v` (partial Fisher–Yates), in place.
void sample_in_place(std::vector<std::uint32_t>& v, std::size_t want, privacy::Rng& rng) {
  if (v.size() <= want) return;
  for (std::size_t i = 0; i < want; ++i) {
    const std::size_t j = i + rng.uniform(v.size() - i);
    std::swap(v[i], v[j]);
  }
  v.resize(want);
}

}  // namespace

Result<PartialResult> execute_shard(const BoundQuery& q, const PrivacyPlan& plan,
                                    const std::vector<std::filesystem::path>& table_dirs, std::uint32_t shard,
                                    privacy::Rng& rng, std::stop_token stop) {
  PartialResult result;

  // Conditions that touch a single table go down into its scan.
  std::vector<std::vector<plan::BExprPtr>> pushed(q.tables.size());
  std::vector<plan::BExprPtr> residual;
  for (const auto& c : plan::conjuncts(q.where)) {
    std::unordered_set<std::uint32_t> slots;
    collect_slots(*c, slots);
    std::unordered_set<std::uint32_t> tables;
    for (auto s : slots) tables.insert(q.slots[s].table);
    if (tables.size() == 1) pushed[*tables.begin()].push_back(c);
    else residual.push_back(c);
  }
  for (const auto& on : q.join_on) residual.insert(residual.end(), on.begin(), on.end());

  auto rows = scan_table(q, 0, table_dirs[0], shard, pushed[0], result.rows_scanned, stop);
  if (!rows) return std::unexpected(rows.error());
  for (std::uint32_t t = 1; t < q.tables.size(); ++t) {
    auto right = scan_table(q, t, table_dirs[t], shard, pushed[t], result.rows_scanned, stop);
    if (!right) return std::unexpected(right.error());
    *rows = join_on_unit(q, std::move(*rows), std::move(*right), t);
  }
  LDB_TRY(filter_rows(*rows, residual));
  result.rows_after_filter = rows->n;
  if (stop.stop_requested()) return err(Code::QueryCanceled, "canceling statement due to user request");

  const Batch batch = batch_of(*rows);
  std::vector<Column> keys, args(q.aggs.size());
  for (const auto& k : q.group_keys) {
    auto c = eval(*k, batch);
    if (!c) return std::unexpected(c.error());
    keys.push_back(std::move(*c));
  }
  for (std::size_t a = 0; a < q.aggs.size(); ++a)
    if (q.aggs[a].arg) {
      auto c = eval(*q.aggs[a].arg, batch);
      if (!c) return std::unexpected(c.error());
      args[a] = std::move(*c);
    }

  std::unordered_set<std::string> domain;
  if (plan.selection == privacy::SelectionMode::PublicDomain)
    for (const auto& t : plan.domain) domain.insert(encode_key(t));

  // Rows → (unit id, group id). Units and group keys are interned by their encoded bytes.
  struct Entry {
    std::uint32_t unit, group, row;
  };
  const Column& unit = rows->cols[q.tables[0].unit_slot];
  Interner unit_ids, group_ids;
  std::vector<const std::string*> unit_names, group_names;
  std::vector<std::uint8_t> group_ok;          // inside the public domain (or no domain)
  std::vector<std::vector<Value>> group_keys;  // key tuple of the first row of each group
  std::vector<Entry> entries;
  entries.reserve(rows->n);
  std::string uk, gk;
  bool fresh = false;
  for (std::size_t i = 0; i < rows->n; ++i) {
    if (unit.is_null(i)) continue;
    gk.clear();
    for (const auto& k : keys) encode_cell(k, i, gk);
    const std::uint32_t g = intern(group_ids, group_names, gk, fresh);
    if (fresh) {
      group_ok.push_back(domain.empty() || domain.contains(gk));
      std::vector<Value> kv(keys.size());
      for (std::size_t k = 0; k < keys.size(); ++k) kv[k] = keys[k].get(i);
      group_keys.push_back(std::move(kv));
    }
    if (!group_ok[g]) continue;  // outside the public domain
    uk.clear();
    encode_cell(unit, i, uk);
    const std::uint32_t u = intern(unit_ids, unit_names, uk, fresh);
    entries.push_back({u, g, std::uint32_t(i)});
  }

  // Contribution bounding (SPEC §7.3): at most k groups per unit and m rows per group.
  // Don't touch the visiting order: units by the bytes of their encoded value, a unit's groups
  // by encoded key, rows as they came. Random draws depend on it, and the tests pin them.
  const auto unit_rank = ranks_by_name(unit_names);
  const auto group_rank = ranks_by_name(group_names);
  std::vector<Entry> sorted(entries.size());
  {
    // counting sort by unit rank (stable: rows stay in order within a unit)
    std::vector<std::uint32_t> start(unit_names.size() + 1, 0);
    for (const auto& e : entries) ++start[unit_rank[e.unit] + 1];
    for (std::size_t r = 1; r < start.size(); ++r) start[r] += start[r - 1];
    for (const auto& e : entries) sorted[start[unit_rank[e.unit]]++] = e;
  }
  entries.clear();
  entries.shrink_to_fit();

  std::vector<GroupAcc*> acc_of(group_names.size(), nullptr);
  std::vector<std::uint32_t> seg_begin, seg_group, pick, picked_rows;
  std::string enc;
  for (std::size_t lo = 0; lo < sorted.size();) {
    if (stop.stop_requested()) return err(Code::QueryCanceled, "canceling statement due to user request");
    std::size_t hi = lo + 1;
    while (hi < sorted.size() && sorted[hi].unit == sorted[lo].unit) ++hi;
    // order the unit's rows by group rank, rows of one group stay in order (insertion sort is
    // enough, a unit has few rows)
    for (std::size_t i = lo + 1; i < hi; ++i) {
      const Entry e = sorted[i];
      std::size_t j = i;
      for (; j > lo && group_rank[sorted[j - 1].group] > group_rank[e.group]; --j) sorted[j] = sorted[j - 1];
      sorted[j] = e;
    }
    seg_begin.clear();
    seg_group.clear();
    for (std::size_t i = lo; i < hi; ++i)
      if (i == lo || sorted[i].group != sorted[i - 1].group) {
        seg_begin.push_back(std::uint32_t(i));
        seg_group.push_back(sorted[i].group);
      }
    seg_begin.push_back(std::uint32_t(hi));

    pick.resize(seg_group.size());
    for (std::uint32_t i = 0; i < pick.size(); ++i) pick[i] = i;
    sample_in_place(pick, plan.k, rng);
    for (auto gi : pick) {
      const std::uint32_t g = seg_group[gi];
      GroupAcc*& accp = acc_of[g];
      if (!accp) {
        auto [it, fresh_group] = result.groups.try_emplace(*group_names[g]);
        accp = &it->second;
        if (fresh_group) {
          accp->key = group_keys[g];
          accp->aggs.resize(q.aggs.size());
        }
      }
      GroupAcc& acc = *accp;
      ++acc.units;
      picked_rows.clear();
      for (std::uint32_t i = seg_begin[gi]; i < seg_begin[gi + 1]; ++i) picked_rows.push_back(sorted[i].row);
      sample_in_place(picked_rows, plan.m, rng);
      for (auto r : picked_rows) {
        for (std::size_t a = 0; a < q.aggs.size(); ++a) {
          AggAcc& s = acc.aggs[a];
          const Column& c = args[a];
          switch (q.aggs[a].kind) {
            case AggKind::CountStar: ++s.count; break;
            case AggKind::Count:
              if (!c.is_null(r)) ++s.count;
              break;
            case AggKind::CountDistinct:
              if (!q.aggs[a].distinct_on_unit && !c.is_null(r)) {
                enc.clear();
                encode_cell(c, r, enc);
                s.distinct.insert(enc);
              }
              break;
            case AggKind::Sum:
            case AggKind::Avg:
              if (!c.is_null(r)) {
                s.sum_q += quantize(c, r, plan.aggs[a]);
                ++s.count;
              }
              break;
          }
        }
      }
    }
    lo = hi;
  }
  return result;
}

}  // namespace ldb::exec
