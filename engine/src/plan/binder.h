#pragma once

#include <memory>

#include "catalog/catalog.h"
#include "common/result.h"
#include "plan/bound.h"
#include "sql/ast.h"

namespace ldb::plan {

// Resolves names and types of a SELECT against a dataset snapshot (SPEC §5.2).
// Only SQL rules here: grouping, types, unknown names. Privacy is privacy/analyzer's job.
Result<BoundQuery> bind(const sql::SelectStmt& stmt, std::shared_ptr<const catalog::DatasetInfo> dataset);

// Splits an expression into its top-level AND conjuncts.
std::vector<BExprPtr> conjuncts(const BExprPtr& e);

}  // namespace ldb::plan
