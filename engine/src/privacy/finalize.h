#pragma once

#include <string>
#include <vector>

#include "common/result.h"
#include "exec/shard_exec.h"
#include "plan/bound.h"
#include "privacy/analyzer.h"
#include "privacy/rng.h"

namespace ldb::privacy {

struct FinalResult {
  std::vector<std::string> names;
  std::vector<DataType> types;
  std::vector<std::vector<Value>> rows;
  std::uint64_t groups_released = 0;
};

// The release step (SPEC §7.4–7.5). Runs once per query, on the coordinator, over the merged
// partials: pick the groups, add discrete Laplace noise to every aggregate, and only then do
// HAVING / projection / DISTINCT / ORDER BY / LIMIT on the noisy values.
// Nothing un-noised leaves this function.
Result<FinalResult> finalize(const plan::BoundQuery& q, const PrivacyPlan& plan, exec::PartialResult&& partial,
                             Rng& rng);

}  // namespace ldb::privacy
