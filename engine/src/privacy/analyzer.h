#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "common/result.h"
#include "plan/bound.h"
#include "privacy/budget_ledger.h"
#include "privacy/noise.h"

namespace ldb::privacy {

// Per-query privacy parameters (SPEC §7.1), already defaulted from the policy.
struct QueryParams {
  std::uint64_t eps_micro = 0;
  std::uint64_t delta_pico = 0;     // used only by threshold partition selection
  std::uint32_t max_groups = 1;     // k
  std::uint32_t max_rows = 10;      // m
  std::uint32_t selection_share_pct = 50;  // share of ε spent on partition selection
};

enum class SelectionMode {
  None,          // no GROUP BY: one group, always released
  PublicDomain,  // all keys have public domains: release the full domain product
  Threshold,     // noisy distinct-unit count must reach tau
};

// One noise mechanism applied to one aggregate (AVG has two: sum and count).
struct Mechanism {
  std::string aggregate;           // canonical SQL of the aggregate
  std::string part;                // "count", "sum", "distinct count", "avg.sum", "avg.count"
  std::uint64_t sensitivity = 0;   // L1, in quanta
  std::uint64_t eps_micro = 0;
  Rational scale;                  // discrete Laplace scale = sensitivity / ε
  double ci95 = 0;                 // 95% half-width in output units (display only)
  int agg_index = -1;              // index into BoundQuery::aggs, -1 for partition selection
};

struct AggPlan {
  plan::AggKind kind = plan::AggKind::CountStar;
  std::uint64_t sensitivity = 0;   // of the main value (count or sum in quanta)
  Rational scale;                  // main value noise
  Rational count_scale;            // AVG only: noise of the count
  // SUM/AVG: values are quantised q = round(v / granularity) and clamped to [lower_q, upper_q].
  double granularity = 1.0;
  std::int64_t lower_q = 0, upper_q = 0;
  double lower = 0, upper = 0;     // original bounds, to clamp AVG output
};

struct PrivacyPlan {
  std::uint32_t k = 1, m = 1;
  SelectionMode selection = SelectionMode::None;
  std::uint64_t selection_eps_micro = 0;
  Rational selection_scale;        // DLap scale for the distinct-unit count
  std::int64_t tau = 0;            // release threshold
  std::vector<std::vector<Value>> domain;  // PublicDomain: every key tuple
  std::vector<AggPlan> aggs;       // parallel to BoundQuery::aggs
  std::vector<Mechanism> mechanisms;
  Budget cost;                     // exactly what the mechanisms consume
};

// Checks the privacy rules (SPEC §7.2), then works out mechanisms, sensitivities and cost
// (§7.3–7.5). A broken rule gives LDB01 with a hint, too large an ε gives LDB04.
Result<PrivacyPlan> analyze(const plan::BoundQuery& q, const QueryParams& p);

}  // namespace ldb::privacy
