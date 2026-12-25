#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

#include "catalog/catalog.h"
#include "common/result.h"
#include "exec/shard_exec.h"
#include "plan/bound.h"
#include "privacy/analyzer.h"

namespace ldb::dist {

// What a node needs to run the row phase on some shards (SPEC §9). Bounding parameters go over
// the wire, noise parameters don't: workers have no business knowing them.
struct FragmentSpec {
  std::string query_id;
  std::uint64_t dataset = 0;
  std::string sql;  // canonical SELECT
  std::uint32_t k = 1, m = 1;
  privacy::SelectionMode selection = privacy::SelectionMode::None;
  std::vector<std::vector<Value>> domain;
  struct Bounds {
    double granularity = 1;
    std::int64_t lower_q = 0, upper_q = 0;
  };
  std::vector<Bounds> aggs;
  std::vector<std::uint32_t> shards;
};

FragmentSpec make_fragment(std::string query_id, std::uint64_t dataset, std::string canonical_sql,
                           const privacy::PrivacyPlan& plan, std::vector<std::uint32_t> shards);

// Worker side: binds the SQL against the local catalog (schema only), rebuilds the
// bounding plan from the spec, executes every listed shard and merges the partials.
Result<exec::PartialResult> run_fragment(const catalog::Catalog& catalog, const FragmentSpec& spec,
                                         unsigned threads, std::stop_token stop, std::size_t* n_aggs = nullptr);

// Runs a query's row phase somewhere: locally (thread pool over shards) or on workers.
class ShardRunner {
 public:
  virtual ~ShardRunner() = default;
  virtual Result<exec::PartialResult> run(const plan::BoundQuery& q, const privacy::PrivacyPlan& plan,
                                          const std::string& query_id, const std::string& canonical_sql,
                                          std::stop_token stop) = 0;
};

class LocalShardRunner final : public ShardRunner {
 public:
  LocalShardRunner(const catalog::Catalog& catalog, unsigned threads) : catalog_(catalog), threads_(threads) {}
  Result<exec::PartialResult> run(const plan::BoundQuery& q, const privacy::PrivacyPlan& plan,
                                  const std::string& query_id, const std::string& canonical_sql,
                                  std::stop_token stop) override;

 private:
  const catalog::Catalog& catalog_;
  unsigned threads_;
};

// Executes the listed shards of `q` in parallel on this node.
Result<exec::PartialResult> run_local(const catalog::Catalog& catalog, const plan::BoundQuery& q,
                                      const privacy::PrivacyPlan& plan, const std::vector<std::uint32_t>& shards,
                                      unsigned threads, std::stop_token stop);

}  // namespace ldb::dist
