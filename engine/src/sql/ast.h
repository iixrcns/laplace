#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "common/types.h"

namespace ldb::sql {

// Byte offset in the original SQL text, for error messages.
struct Pos {
  std::uint32_t offset = 0;
};

enum class ExprKind {
  Literal,    // literal
  ColumnRef,  // table (may be empty) + column
  Star,       // `*` or `t.*` in a select list; also COUNT(*) argument
  Unary,      // op ∈ {Neg, Not}; args[0]
  Binary,     // op ∈ arithmetic / comparison / And / Or; args[0], args[1]
  IsNull,     // args[0] IS [NOT] NULL  (negated = IS NOT NULL)
  InList,     // args[0] [NOT] IN (args[1..])
  Between,    // args[0] [NOT] BETWEEN args[1] AND args[2]
  Like,       // args[0] [NOT] LIKE args[1]
  Function,   // name(args...) ; COUNT(*) → args = {Star}; distinct for COUNT(DISTINCT x)
  Case,       // CASE [operand] WHEN.. THEN.. [ELSE] END; see Expr::case_* fields
  Cast,       // CAST(args[0] AS cast_type) or args[0]::cast_type
};

enum class Op {
  None,
  Neg, Not,
  Add, Sub, Mul, Div, Mod,
  Eq, Ne, Lt, Le, Gt, Ge,
  And, Or,
  Concat,  // ||
};

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

struct Expr {
  ExprKind kind = ExprKind::Literal;
  Pos pos;
  Op op = Op::None;
  Value literal;              // Literal (NULL = monostate)
  std::string table;          // ColumnRef / Star qualifier (lower-cased unless quoted)
  std::string name;           // ColumnRef column, Function name (lower-cased)
  std::vector<ExprPtr> args;  // children, meaning depends on kind
  bool negated = false;       // IsNull / InList / Between / Like
  bool distinct = false;      // Function: COUNT(DISTINCT x)
  DataType cast_type = DataType::Int64;  // Cast
  // Case: has_operand → args[0] is the operand; then WHEN/THEN pairs; then ELSE if has_else.
  bool case_has_operand = false;
  bool case_has_else = false;
};

struct SelectItem {
  ExprPtr expr;        // ExprKind::Star for `*` / `t.*`
  std::string alias;   // empty if none
};

struct TableRef {
  std::string name;
  std::string alias;   // empty if none
  Pos pos;
};

struct JoinClause {
  TableRef table;
  ExprPtr on;
};

struct OrderItem {
  ExprPtr expr;  // may also be an integer literal (ordinal) or an alias ColumnRef
  bool desc = false;
};

struct SelectStmt {
  bool distinct = false;
  std::vector<SelectItem> items;
  std::optional<TableRef> from;      // absent for `SELECT version()` etc.
  std::vector<JoinClause> joins;
  ExprPtr where;                     // null if absent
  std::vector<ExprPtr> group_by;
  ExprPtr having;
  std::vector<OrderItem> order_by;
  std::optional<std::int64_t> limit;
};

struct ExplainPrivacyStmt {
  SelectStmt select;
};

struct SetStmt {
  std::string name;   // lower-cased, may be dotted: laplace.epsilon
  std::string value;  // literal as text (quotes stripped); DEFAULT → "default"
};

struct ShowStmt {
  std::string name;   // lower-cased; "all" for SHOW ALL
};

enum class TxnKind { Begin, Commit, Rollback };
struct TxnStmt {
  TxnKind kind;
};

// Anything that modifies data or schema; parsed only far enough to reject it.
struct WriteStmt {
  std::string keyword;  // INSERT, UPDATE, DELETE, CREATE, DROP, ALTER, TRUNCATE, COPY, GRANT
};

using Statement = std::variant<SelectStmt, ExplainPrivacyStmt, SetStmt, ShowStmt, TxnStmt, WriteStmt>;

}  // namespace ldb::sql
