#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <stop_token>
#include <string>
#include <vector>

#include "common/result.h"
#include "plan/bound.h"
#include "privacy/analyzer.h"
#include "privacy/rng.h"

namespace ldb::exec {

// Partial aggregate state of one group, mergeable across shards and workers.
// Shards are disjoint in privacy units, so unit counts simply add up.
struct AggAcc {
  std::int64_t count = 0;              // COUNT / AVG count
  __int128 sum_q = 0;                  // SUM / AVG sum in quanta (clamped)
  std::set<std::string> distinct;      // COUNT(DISTINCT non-unit) encoded values
};

struct GroupAcc {
  std::vector<Value> key;
  std::uint64_t units = 0;             // distinct privacy units contributing (after bounding)
  std::vector<AggAcc> aggs;
};

struct PartialResult {
  std::map<std::string, GroupAcc> groups;  // encoded key → state (ordered: deterministic output)
  std::uint64_t rows_scanned = 0;
  std::uint64_t rows_after_filter = 0;

  void merge(PartialResult&& other);
};

// Stable binary encoding of a value / key tuple, for hashing and set membership.
void encode_value(const Value& v, std::string& out);
std::string encode_key(const std::vector<Value>& key);

// Row phase of `q` on one shard (SPEC §6, §7.3): scan, filter, join on the privacy unit, build
// group keys, cut each unit down to k groups × m rows, add up the partials.
// `table_dirs[i]` is the directory of q.tables[i], the one with shard-<n> inside.
// `rng` picks what gets cut. Only SecureRng is thread-safe.
Result<PartialResult> execute_shard(const plan::BoundQuery& q, const privacy::PrivacyPlan& plan,
                                    const std::vector<std::filesystem::path>& table_dirs, std::uint32_t shard,
                                    privacy::Rng& rng, std::stop_token stop);

}  // namespace ldb::exec
