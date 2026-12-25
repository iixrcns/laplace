#include "privacy/analyzer.h"

#include <cmath>
#include <format>
#include <limits>

namespace ldb::privacy {
namespace {

using plan::AggKind;
using plan::BExpr;
using plan::BKind;
using plan::BoundQuery;

constexpr std::size_t kMaxDomainProduct = 100'000;

std::unexpected<Error> violation(std::string msg, std::string hint) {
  return err(Code::PrivacyViolation, std::move(msg), std::move(hint));
}

bool refers_to_unit(const BExpr& e, const BoundQuery& q) {
  if (e.kind == BKind::Slot && q.slots[e.slot].info && q.slots[e.slot].info->is_privacy_unit) return true;
  for (const auto& a : e.args)
    if (refers_to_unit(*a, q)) return true;
  return false;
}

bool is_unit_slot(const BExpr& e, const BoundQuery& q, std::uint32_t table) {
  return e.kind == BKind::Slot && q.slots[e.slot].table == table && q.slots[e.slot].info->is_privacy_unit;
}

Result<std::uint64_t> mul(std::uint64_t a, std::uint64_t b) {
  std::uint64_t r = 0;
  if (__builtin_mul_overflow(a, b, &r))
    return violation("contribution bounds are too large", "narrow the column bounds or lower max_groups/max_rows");
  return r;
}

double ci_of(Rational scale, double unit) { return double(dlap_ci_halfwidth(scale, 0.95)) * unit; }

}  // namespace

Result<PrivacyPlan> analyze(const BoundQuery& q, const QueryParams& p) {
  const auto& policy = q.dataset->policy;

  // parameters
  if (p.eps_micro == 0) return err(Code::InvalidArgument, "laplace.epsilon must be positive");
  if (p.eps_micro > policy.max_epsilon_micro)
    return err(Code::EpsilonTooLarge,
               std::format("requested ε={:.6f} exceeds the per-query maximum ε={:.6f}", p.eps_micro / 1e6,
                           policy.max_epsilon_micro / 1e6),
               "lower laplace.epsilon");
  if (p.max_groups == 0 || p.max_groups > 1000) return err(Code::InvalidArgument, "laplace.max_groups must be in 1..1000");
  if (p.max_rows == 0 || p.max_rows > 10000) return err(Code::InvalidArgument, "laplace.max_rows must be in 1..10000");
  if (p.selection_share_pct == 0 || p.selection_share_pct >= 100)
    return err(Code::InvalidArgument, "laplace.selection_share must be in 1..99");

  // rules (SPEC §7.2)
  if (q.select_star)
    return violation("SELECT * would reveal individual records",
                     "select aggregates instead, e.g. SELECT COUNT(*) FROM ... GROUP BY ...");
  if (!q.has_aggregation)
    return violation("queries must aggregate: individual rows cannot be returned",
                     "use COUNT, COUNT(DISTINCT), SUM or AVG, optionally with GROUP BY");
  for (const auto& t : q.tables)
    if (!t.info->privacy_unit())
      return violation(std::format("table \"{}\" has no privacy unit column", t.name),
                       "only tables keyed by the dataset's privacy unit can be queried");
  for (std::size_t j = 0; j < q.join_on.size(); ++j) {
    const auto right = std::uint32_t(j + 1);
    bool linked = false;
    for (const auto& c : q.join_on[j]) {
      if (c->kind != BKind::Binary || c->op != sql::Op::Eq) continue;
      const BExpr& a = *c->args[0];
      const BExpr& b = *c->args[1];
      for (std::uint32_t left = 0; left < right && !linked; ++left)
        linked = (is_unit_slot(a, q, left) && is_unit_slot(b, q, right)) ||
                 (is_unit_slot(b, q, left) && is_unit_slot(a, q, right));
    }
    if (!linked)
      return violation(std::format("JOIN with \"{}\" must be on the privacy unit", q.tables[right].alias),
                       std::format("add ON {}.{} = {}.{}", q.tables[0].alias, q.dataset->privacy_unit,
                                   q.tables[right].alias, q.dataset->privacy_unit));
  }
  for (std::size_t i = 0; i < q.group_keys.size(); ++i)
    if (refers_to_unit(*q.group_keys[i], q))
      return violation("GROUP BY the privacy unit would reveal individual records",
                       "group by a coarser attribute (e.g. department, region, month)");

  PrivacyPlan plan;
  plan.k = p.max_groups;
  plan.m = p.max_rows;
  const std::uint64_t km = std::uint64_t(p.max_groups) * p.max_rows;

  // partition selection mode
  if (q.group_keys.empty()) {
    plan.selection = SelectionMode::None;
  } else {
    bool all_public = true;
    std::size_t product = 1;
    for (std::size_t i = 0; i < q.group_keys.size() && all_public; ++i) {
      const auto& slot = q.group_key_slot[i];
      const catalog::ColumnInfo* info = slot ? q.slots[*slot].info : nullptr;
      if (!info || !info->public_domain) {
        all_public = false;
        break;
      }
      product *= info->public_domain->size();
      if (product > kMaxDomainProduct) all_public = false;
    }
    if (all_public) {
      plan.selection = SelectionMode::PublicDomain;
      plan.domain = {{}};
      for (std::size_t i = 0; i < q.group_keys.size(); ++i) {
        const auto& dom = *q.slots[*q.group_key_slot[i]].info->public_domain;
        std::vector<std::vector<Value>> next;
        next.reserve(plan.domain.size() * dom.size());
        for (const auto& prefix : plan.domain)
          for (const auto& v : dom) {
            auto t = prefix;
            t.push_back(v);
            next.push_back(std::move(t));
          }
        plan.domain = std::move(next);
      }
    } else {
      plan.selection = SelectionMode::Threshold;
      if (p.delta_pico == 0)
        return violation("GROUP BY on a column without a public domain needs δ > 0",
                         "SET laplace.delta, or ask the owner to declare the column's public domain");
    }
  }

  // budget split
  std::uint64_t parts = 0;
  for (const auto& a : q.aggs) parts += a.kind == AggKind::Avg ? 2 : 1;
  std::uint64_t eps_agg = p.eps_micro;
  if (plan.selection == SelectionMode::Threshold) {
    plan.selection_eps_micro = parts == 0 ? p.eps_micro : p.eps_micro * p.selection_share_pct / 100;
    if (plan.selection_eps_micro == 0) return err(Code::InvalidArgument, "epsilon too small for partition selection");
    eps_agg = p.eps_micro - plan.selection_eps_micro;
  }
  const std::uint64_t eps_part = parts == 0 ? 0 : eps_agg / parts;
  if (parts > 0 && eps_part == 0)
    return err(Code::InvalidArgument, std::format("epsilon too small to split across {} aggregate(s)", parts),
               "raise laplace.epsilon or use fewer aggregates");

  // selection threshold
  if (plan.selection == SelectionMode::Threshold) {
    auto scale = laplace_scale(p.max_groups, plan.selection_eps_micro);
    if (!scale) return std::unexpected(scale.error());
    plan.selection_scale = *scale;
    // A partition that exists only because of one unit has distinct-unit count 1.
    // Each of its ≤ k partitions is released with P(1 + X ≥ τ) = q^{τ-1}/(1+q),
    // q = e^{-1/b}; a union bound over k partitions must stay below δ:
    //   τ = 1 + ⌈b · ln(k / ((1+q) δ))⌉.
    const double b = scale->to_double();
    const double qq = std::exp(-1.0 / b);
    const double delta = double(p.delta_pico) / 1e12;
    const double t = b * std::log(double(p.max_groups) / ((1.0 + qq) * delta));
    plan.tau = 1 + std::int64_t(std::ceil(std::max(0.0, t))) + 1;  // +1: margin for floating error
    plan.mechanisms.push_back({"partition selection", "distinct units", p.max_groups, plan.selection_eps_micro,
                               *scale, ci_of(*scale, 1)});
  }

  // aggregates
  for (const auto& a : q.aggs) {
    AggPlan ap;
    ap.kind = a.kind;
    switch (a.kind) {
      case AggKind::CountStar:
      case AggKind::Count:
        ap.sensitivity = km;
        break;
      case AggKind::CountDistinct:
        ap.sensitivity = a.distinct_on_unit ? p.max_groups : km;
        break;
      case AggKind::Sum:
      case AggKind::Avg: {
        const catalog::ColumnInfo* info = a.arg_slot ? q.slots[*a.arg_slot].info : nullptr;
        if (!info)
          return violation(std::format("{}: SUM and AVG are only allowed on a plain column", a.text),
                           "aggregate a column directly, e.g. SUM(amount); transform it before import if needed");
        if (!info->lower || !info->upper)
          return violation(std::format("{}: column \"{}\" has no contribution bounds", a.text, info->name),
                           "the data owner must set lower and upper bounds for this column");
        ap.lower = *info->lower;
        ap.upper = *info->upper;
        ap.granularity = info->type == DataType::Int64 ? 1.0 : q.dataset->float_granularity;
        if (std::fabs(ap.lower / ap.granularity) > 1e15 || std::fabs(ap.upper / ap.granularity) > 1e15)
          return violation(std::format("{}: column bounds are too wide for the granularity", a.text),
                           "narrow the bounds or increase the dataset's float granularity");
        ap.lower_q = std::int64_t(std::floor(ap.lower / ap.granularity));
        ap.upper_q = std::int64_t(std::ceil(ap.upper / ap.granularity));
        const std::uint64_t mag = std::max<std::uint64_t>(
            {std::uint64_t(ap.lower_q < 0 ? -ap.lower_q : ap.lower_q),
             std::uint64_t(ap.upper_q < 0 ? -ap.upper_q : ap.upper_q), 1});
        auto s = mul(km, mag);
        if (!s) return std::unexpected(s.error());
        ap.sensitivity = *s;
        break;
      }
    }
    auto scale = laplace_scale(ap.sensitivity, eps_part);
    if (!scale) return std::unexpected(scale.error());
    ap.scale = *scale;
    const char* part = a.kind == AggKind::Sum ? "sum"
                       : a.kind == AggKind::Avg ? "avg.sum"
                       : a.kind == AggKind::CountDistinct ? "distinct count"
                                                          : "count";
    const int ai = int(plan.aggs.size());
    plan.mechanisms.push_back({a.text, part, ap.sensitivity, eps_part, ap.scale,
                               ci_of(ap.scale, a.kind == AggKind::Sum || a.kind == AggKind::Avg ? ap.granularity : 1),
                               ai});
    if (a.kind == AggKind::Avg) {
      auto cs = laplace_scale(km, eps_part);
      if (!cs) return std::unexpected(cs.error());
      ap.count_scale = *cs;
      plan.mechanisms.push_back({a.text, "avg.count", km, eps_part, *cs, ci_of(*cs, 1), ai});
    }
    plan.aggs.push_back(ap);
  }

  plan.cost.eps_micro = plan.selection_eps_micro + eps_part * parts;
  plan.cost.delta_pico = plan.selection == SelectionMode::Threshold ? p.delta_pico : 0;
  return plan;
}

}  // namespace ldb::privacy
