#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "catalog/catalog.h"
#include "common/types.h"
#include "sql/ast.h"

namespace ldb::plan {

// Expression with names and types already resolved. exec/eval runs it a column at a time.
// Watch out for `slot`, it means different things in the two phases. In the row phase it
// points at table columns (BoundQuery::slots), after aggregation at
// [group keys..., aggregate results...].
enum class BKind { Const, Slot, Unary, Binary, IsNull, In, Between, Like, Case, Cast, Func };

enum class Fn {
  Lower, Upper, Length, Abs, Round, Floor, Ceil, Coalesce, Year, Month, Day, Concat,
};

struct BExpr;
using BExprPtr = std::shared_ptr<const BExpr>;

struct BExpr {
  BKind kind = BKind::Const;
  DataType type = DataType::Int64;  // result type (NULL literal: String by convention)
  bool is_null_literal = false;
  Value value;                       // Const
  std::uint32_t slot = 0;            // Slot
  sql::Op op = sql::Op::None;        // Unary / Binary
  Fn fn = Fn::Lower;                 // Func
  bool negated = false;              // IsNull / In / Between / Like
  bool case_has_else = false;        // Case: args = [when, then]*, [else]
  std::vector<BExprPtr> args;
};

// One column of one table referenced by the query.
struct SlotInfo {
  std::uint32_t table = 0;  // index into BoundQuery::tables
  std::string column;
  DataType type = DataType::Int64;
  const catalog::ColumnInfo* info = nullptr;  // points into BoundQuery::dataset
};

struct BoundTable {
  std::string name;
  std::string alias;
  const catalog::TableInfo* info = nullptr;
  std::uint32_t unit_slot = 0;  // slot of the privacy-unit column
};

enum class AggKind { CountStar, Count, CountDistinct, Sum, Avg };

struct BoundAgg {
  AggKind kind = AggKind::CountStar;
  BExprPtr arg;                    // null for CountStar
  std::string text;                // canonical SQL, for EXPLAIN and dedup
  // Set by the binder for SUM/AVG/COUNT(DISTINCT) over a bare column:
  std::optional<std::uint32_t> arg_slot;
  bool distinct_on_unit = false;   // COUNT(DISTINCT <privacy unit>)
  DataType result_type = DataType::Int64;
};

struct OutputColumn {
  std::string name;
  BExprPtr expr;  // post-aggregation phase expression
};

struct OrderKey {
  BExprPtr expr;  // post-aggregation phase expression
  bool desc = false;
};

// A SELECT bound against one dataset snapshot.
struct BoundQuery {
  std::shared_ptr<const catalog::DatasetInfo> dataset;  // keeps `info` pointers alive
  std::vector<BoundTable> tables;                       // tables[0] = FROM, then joins
  std::vector<SlotInfo> slots;                          // row-phase inputs
  // join_on[i]: conjuncts of the ON clause joining tables[i+1] (row phase).
  std::vector<std::vector<BExprPtr>> join_on;
  BExprPtr where;                                       // row phase; may be null
  std::vector<BExprPtr> group_keys;                     // row phase
  std::vector<std::string> group_key_text;              // canonical SQL of each key
  // For each group key: slot if the key is a bare column (else nullopt).
  std::vector<std::optional<std::uint32_t>> group_key_slot;
  std::vector<BoundAgg> aggs;                           // deduplicated
  std::vector<OutputColumn> outputs;                    // post phase
  BExprPtr having;                                      // post phase; may be null
  std::vector<OrderKey> order_by;                       // post phase
  std::optional<std::int64_t> limit;
  bool has_aggregation = false;  // any aggregate or GROUP BY
  bool select_star = false;      // `*` in select list (always rejected by privacy rules)
  bool distinct = false;         // SELECT DISTINCT
};

}  // namespace ldb::plan
