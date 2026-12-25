#include "dist/fragment.h"

#include <algorithm>
#include <atomic>
#include <format>
#include <numeric>
#include <thread>

#include "plan/binder.h"
#include "privacy/rng.h"
#include "sql/parser.h"

namespace ldb::dist {

FragmentSpec make_fragment(std::string query_id, std::uint64_t dataset, std::string canonical_sql,
                           const privacy::PrivacyPlan& plan, std::vector<std::uint32_t> shards) {
  FragmentSpec f;
  f.query_id = std::move(query_id);
  f.dataset = dataset;
  f.sql = std::move(canonical_sql);
  f.k = plan.k;
  f.m = plan.m;
  f.selection = plan.selection;
  f.domain = plan.domain;
  for (const auto& a : plan.aggs) f.aggs.push_back({a.granularity, a.lower_q, a.upper_q});
  f.shards = std::move(shards);
  return f;
}

Result<exec::PartialResult> run_local(const catalog::Catalog& catalog, const plan::BoundQuery& q,
                                      const privacy::PrivacyPlan& plan, const std::vector<std::uint32_t>& shards,
                                      unsigned threads, std::stop_token stop) {
  std::vector<std::filesystem::path> dirs;
  for (const auto& t : q.tables) dirs.push_back(catalog.table_dir(q.dataset->id, t.name));
  std::vector<Result<exec::PartialResult>> parts(shards.size(), err(Code::Internal, "not run"));
  {
    std::atomic<std::size_t> next{0};
    std::vector<std::jthread> pool;
    const unsigned n = std::max(1u, std::min<unsigned>(threads, unsigned(shards.size())));
    for (unsigned w = 0; w < n; ++w)
      pool.emplace_back([&] {
        privacy::SecureRng rng;
        for (std::size_t i; (i = next.fetch_add(1)) < shards.size();)
          parts[i] = exec::execute_shard(q, plan, dirs, shards[i], rng, stop);
      });
  }
  exec::PartialResult merged;
  for (auto& p : parts) {
    if (!p) return std::unexpected(p.error());
    merged.merge(std::move(*p));
  }
  return merged;
}

Result<exec::PartialResult> LocalShardRunner::run(const plan::BoundQuery& q, const privacy::PrivacyPlan& plan,
                                                  const std::string&, const std::string&, std::stop_token stop) {
  std::vector<std::uint32_t> shards(q.dataset->shard_count);
  std::iota(shards.begin(), shards.end(), 0u);
  return run_local(catalog_, q, plan, shards, threads_, stop);
}

Result<exec::PartialResult> run_fragment(const catalog::Catalog& catalog, const FragmentSpec& spec, unsigned threads,
                                         std::stop_token stop, std::size_t* n_aggs) {
  auto ds = catalog.dataset(spec.dataset);
  if (!ds) return err(Code::InvalidArgument, std::format("worker: dataset {} not in catalog", spec.dataset));
  auto st = sql::parse_one(spec.sql);
  if (!st) return std::unexpected(st.error());
  auto* sel = std::get_if<sql::SelectStmt>(&*st);
  if (!sel) return err(Code::InvalidArgument, "worker: fragment SQL is not a SELECT");
  auto q = plan::bind(*sel, ds);
  if (!q) return std::unexpected(q.error());
  if (q->aggs.size() != spec.aggs.size())
    return err(Code::Internal, "worker: aggregate list differs from the coordinator's (catalog out of sync?)");
  for (std::uint32_t s : spec.shards)
    if (s >= ds->shard_count) return err(Code::InvalidArgument, std::format("worker: shard {} out of range", s));

  privacy::PrivacyPlan plan;
  plan.k = spec.k;
  plan.m = spec.m;
  plan.selection = spec.selection;
  plan.domain = spec.domain;
  for (std::size_t i = 0; i < spec.aggs.size(); ++i) {
    privacy::AggPlan ap;
    ap.kind = q->aggs[i].kind;
    ap.granularity = spec.aggs[i].granularity;
    ap.lower_q = spec.aggs[i].lower_q;
    ap.upper_q = spec.aggs[i].upper_q;
    plan.aggs.push_back(ap);
  }
  if (n_aggs) *n_aggs = q->aggs.size();
  return run_local(catalog, *q, plan, spec.shards, threads, stop);
}

}  // namespace ldb::dist
