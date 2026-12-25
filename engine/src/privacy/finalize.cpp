#include "privacy/finalize.h"

#include <algorithm>
#include <limits>
#include <numeric>

#include "exec/eval.h"
#include "privacy/noise.h"

namespace ldb::privacy {

using exec::AggAcc;
using exec::GroupAcc;
using plan::AggKind;
using storage::Column;

namespace {

std::int64_t saturate(__int128 v) {
  constexpr __int128 lo = std::numeric_limits<std::int64_t>::min();
  constexpr __int128 hi = std::numeric_limits<std::int64_t>::max();
  return std::int64_t(std::clamp(v, lo, hi));
}

__int128 noisy(__int128 v, Rational scale, Rng& rng) { return v + discrete_laplace(rng, scale); }

// Noisy value of one aggregate for one released group.
Value release(const plan::BoundAgg& a, const AggPlan& ap, const GroupAcc& g, const AggAcc& s, Rng& rng) {
  switch (a.kind) {
    case AggKind::CountStar:
    case AggKind::Count:
      return std::int64_t(std::max<std::int64_t>(0, saturate(noisy(s.count, ap.scale, rng))));
    case AggKind::CountDistinct: {
      const __int128 exact = a.distinct_on_unit ? __int128(g.units) : __int128(s.distinct.size());
      return std::int64_t(std::max<std::int64_t>(0, saturate(noisy(exact, ap.scale, rng))));
    }
    case AggKind::Sum: {
      const std::int64_t q = saturate(noisy(s.sum_q, ap.scale, rng));
      if (a.result_type == DataType::Int64) return q;
      return double(q) * ap.granularity;
    }
    case AggKind::Avg: {
      const double sum = double(saturate(noisy(s.sum_q, ap.scale, rng))) * ap.granularity;
      const double cnt = double(std::max<std::int64_t>(1, saturate(noisy(s.count, ap.count_scale, rng))));
      return std::clamp(sum / cnt, ap.lower, ap.upper);
    }
  }
  return {};
}

}  // namespace

Result<FinalResult> finalize(const plan::BoundQuery& q, const PrivacyPlan& plan, exec::PartialResult&& partial,
                             Rng& rng) {
  // which groups are released
  std::vector<const GroupAcc*> released;
  std::vector<GroupAcc> synthetic;  // empty groups (no rows) that must still be released
  auto empty_group = [&](std::vector<Value> key) {
    GroupAcc g;
    g.key = std::move(key);
    g.aggs.resize(q.aggs.size());
    return g;
  };
  switch (plan.selection) {
    case SelectionMode::None: {
      auto it = partial.groups.find(exec::encode_key({}));
      if (it != partial.groups.end()) {
        released.push_back(&it->second);
      } else {
        synthetic.push_back(empty_group({}));
      }
      break;
    }
    case SelectionMode::PublicDomain: {
      synthetic.reserve(plan.domain.size());
      for (const auto& key : plan.domain) {
        auto it = partial.groups.find(exec::encode_key(key));
        if (it != partial.groups.end()) released.push_back(&it->second);
        else synthetic.push_back(empty_group(key));
      }
      break;
    }
    case SelectionMode::Threshold:
      // Empty groups are not in `partial`, and that's on purpose. Testing a zero count against
      // the threshold could only release phantom groups made of pure noise, and we don't know
      // their keys anyway. Every group that exists gets its own fresh noisy test.
      for (const auto& [k, g] : partial.groups)
        if (noisy(g.units, plan.selection_scale, rng) >= plan.tau) released.push_back(&g);
      break;
  }
  for (const auto& g : synthetic) released.push_back(&g);
  // Sort by key, so the output order doesn't give away which groups came from the data.
  std::ranges::sort(released, [](const GroupAcc* a, const GroupAcc* b) {
    for (std::size_t i = 0; i < a->key.size(); ++i)
      if (int c = exec::compare_values(a->key[i], b->key[i]); c != 0) return c < 0;
    return false;
  });

  // noisy post-aggregation batch: [keys..., aggs...]
  const std::size_t nk = q.group_keys.size();
  std::vector<Column> cols;
  for (std::size_t k = 0; k < nk; ++k) cols.emplace_back(q.group_keys[k]->type);
  for (const auto& a : q.aggs) cols.emplace_back(a.result_type);
  for (const GroupAcc* g : released) {
    for (std::size_t k = 0; k < nk; ++k)
      if (!cols[k].append(g->key[k])) cols[k].append_null();
    for (std::size_t a = 0; a < q.aggs.size(); ++a)
      cols[nk + a].append(release(q.aggs[a], plan.aggs[a], *g, g->aggs[a], rng));
  }
  exec::Batch batch;
  batch.rows = released.size();
  for (const auto& c : cols) batch.slots.push_back(&c);

  // HAVING
  std::vector<std::uint32_t> keep(batch.rows);
  std::iota(keep.begin(), keep.end(), 0u);
  if (q.having) {
    auto mask = exec::eval(*q.having, batch);
    if (!mask) return std::unexpected(mask.error());
    keep = exec::true_rows(*mask);
  }

  // projection & ordering keys
  std::vector<Column> out_cols, order_cols;
  for (const auto& o : q.outputs) {
    auto c = exec::eval(*o.expr, batch);
    if (!c) return std::unexpected(c.error());
    out_cols.push_back(exec::gather(*c, keep));
  }
  for (const auto& o : q.order_by) {
    auto c = exec::eval(*o.expr, batch);
    if (!c) return std::unexpected(c.error());
    order_cols.push_back(exec::gather(*c, keep));
  }

  FinalResult res;
  res.groups_released = released.size();
  for (std::size_t i = 0; i < q.outputs.size(); ++i) {
    res.names.push_back(q.outputs[i].name);
    res.types.push_back(q.outputs[i].expr->type);
  }
  std::vector<std::size_t> order(keep.size());
  std::iota(order.begin(), order.end(), 0u);
  if (!q.order_by.empty())
    std::ranges::stable_sort(order, [&](std::size_t a, std::size_t b) {
      for (std::size_t k = 0; k < q.order_by.size(); ++k) {
        int c = exec::compare_values(order_cols[k].get(a), order_cols[k].get(b));
        if (q.order_by[k].desc) c = -c;
        if (c != 0) return c < 0;
      }
      return false;
    });
  std::vector<std::string> seen;
  for (std::size_t r : order) {
    std::vector<Value> row;
    for (const auto& c : out_cols) row.push_back(c.get(r));
    if (q.distinct) {
      const std::string k = exec::encode_key(row);
      if (std::ranges::find(seen, k) != seen.end()) continue;
      seen.push_back(k);
    }
    res.rows.push_back(std::move(row));
    if (q.limit && std::int64_t(res.rows.size()) >= *q.limit) break;
  }
  return res;
}

}  // namespace ldb::privacy
