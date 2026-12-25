#pragma once

#include <cstdint>
#include <vector>

#include "common/result.h"
#include "plan/bound.h"
#include "storage/column.h"

namespace ldb::exec {

// Column-at-a-time input: slot i of a bound expression reads slots[i].
struct Batch {
  std::vector<const storage::Column*> slots;
  std::size_t rows = 0;
};

// Evaluates `e` over every row of `b`, producing a column of e.type.
//
// Evaluation must not fail because of what is in a private row (SPEC §7.2): the error itself
// would tell the analyst that such a row exists. So division by zero, integer overflow and
// failed casts give NULL. A returned error means the plan is broken, not the data.
Result<storage::Column> eval(const plan::BExpr& e, const Batch& b);

// Indices of rows where a BOOL column is true (NULL and false are dropped).
std::vector<std::uint32_t> true_rows(const storage::Column& c);

// Column with the rows at `idx`, in that order.
storage::Column gather(const storage::Column& c, const std::vector<std::uint32_t>& idx);

// Total order on values of one type, NULLs first. Used by ORDER BY and grouping.
int compare_values(const Value& a, const Value& b);

// Text form used for output and CAST(... AS STRING).
std::string value_to_text(const Value& v);

}  // namespace ldb::exec
