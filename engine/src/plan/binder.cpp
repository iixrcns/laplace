#include "plan/binder.h"

#include <algorithm>
#include <format>
#include <map>

#include "sql/parser.h"

namespace ldb::plan {
namespace {

using sql::Expr;
using sql::ExprKind;
using sql::Op;

bool is_numeric(DataType t) { return t == DataType::Int64 || t == DataType::Float64; }

BExprPtr make_const(Value v, DataType t, bool null_lit = false) {
  auto e = std::make_shared<BExpr>();
  e->kind = BKind::Const;
  e->type = t;
  e->value = std::move(v);
  e->is_null_literal = null_lit;
  return e;
}

DataType literal_type(const Value& v) {
  switch (v.index()) {
    case 1: return DataType::Bool;
    case 2: return DataType::Int64;
    case 3: return DataType::Float64;
    case 4: return DataType::String;
    case 5: return DataType::Date;
    default: return DataType::String;
  }
}

std::unexpected<Error> type_error(std::string msg) { return err(Code::TypeMismatch, std::move(msg)); }

// Converts a string literal to DATE when compared/combined with a DATE.
BExprPtr coerce_to(const BExprPtr& e, DataType want) {
  if (e->type == want || e->is_null_literal) {
    if (e->is_null_literal && e->type != want) {
      auto c = std::make_shared<BExpr>(*e);
      c->type = want;
      return c;
    }
    return e;
  }
  if (e->kind == BKind::Const && e->type == DataType::String && want == DataType::Date)
    if (auto d = parse_date(std::get<std::string>(e->value))) return make_const(Date{*d}, DataType::Date);
  if (e->type == DataType::Int64 && want == DataType::Float64) {
    if (e->kind == BKind::Const) return make_const(double(std::get<std::int64_t>(e->value)), DataType::Float64);
    auto c = std::make_shared<BExpr>();
    c->kind = BKind::Cast;
    c->type = DataType::Float64;
    c->args = {e};
    return c;
  }
  return nullptr;
}

// Common type for comparison / CASE / COALESCE / IN.
std::optional<DataType> unify(const BExprPtr& a, const BExprPtr& b) {
  if (a->is_null_literal) return b->type;
  if (b->is_null_literal) return a->type;
  if (a->type == b->type) return a->type;
  if (is_numeric(a->type) && is_numeric(b->type)) return DataType::Float64;
  if (a->type == DataType::Date && b->kind == BKind::Const && b->type == DataType::String) return DataType::Date;
  if (b->type == DataType::Date && a->kind == BKind::Const && a->type == DataType::String) return DataType::Date;
  return std::nullopt;
}

Result<std::vector<BExprPtr>> unify_all(std::vector<BExprPtr> xs, std::string_view what) {
  std::optional<DataType> t;
  for (const auto& x : xs) {
    if (x->is_null_literal) continue;
    if (!t) {
      t = x->type;
      continue;
    }
    auto probe = std::make_shared<BExpr>();
    probe->kind = BKind::Slot;
    probe->type = *t;
    auto u = unify(probe, x);
    if (!u) return type_error(std::format("{} types {} and {} cannot be matched", what, type_name(*t), type_name(x->type)));
    t = *u;
  }
  const DataType target = t.value_or(DataType::String);
  for (auto& x : xs) {
    auto c = coerce_to(x, target);
    if (!c) return type_error(std::format("{} types {} and {} cannot be matched", what, type_name(target), type_name(x->type)));
    x = c;
  }
  return xs;
}

std::optional<Fn> function_by_name(std::string_view n) {
  static const std::map<std::string, Fn, std::less<>> fns = {
      {"lower", Fn::Lower}, {"upper", Fn::Upper}, {"length", Fn::Length}, {"char_length", Fn::Length},
      {"abs", Fn::Abs},     {"round", Fn::Round}, {"floor", Fn::Floor},   {"ceil", Fn::Ceil},
      {"ceiling", Fn::Ceil}, {"coalesce", Fn::Coalesce}, {"year", Fn::Year}, {"month", Fn::Month},
      {"day", Fn::Day},     {"concat", Fn::Concat},
  };
  auto it = fns.find(n);
  return it == fns.end() ? std::nullopt : std::optional(it->second);
}

bool is_aggregate_name(std::string_view n) {
  return n == "count" || n == "sum" || n == "avg";
}
bool is_unsupported_aggregate(std::string_view n) {
  return n == "min" || n == "max" || n == "stddev" || n == "stddev_pop" || n == "stddev_samp" ||
         n == "variance" || n == "var_pop" || n == "var_samp" || n == "median" || n == "percentile_cont" ||
         n == "string_agg" || n == "array_agg" || n == "bool_and" || n == "bool_or" || n == "every";
}

class Binder {
 public:
  explicit Binder(std::shared_ptr<const catalog::DatasetInfo> ds) { q_.dataset = std::move(ds); }

  Result<BoundQuery> run(const sql::SelectStmt& s) {
    if (!s.from)
      return err(Code::NotSupported, "SELECT without FROM is only supported for server functions",
                 "query a table of the dataset, e.g. SELECT COUNT(*) FROM <table>");
    LDB_TRY(add_table(*s.from));
    for (const auto& j : s.joins) LDB_TRY(add_table(j.table));
    for (const auto& j : s.joins) {
      auto on = bind_row(*j.on);
      if (!on) return std::unexpected(on.error());
      if ((*on)->type != DataType::Bool) return type_error("JOIN ON condition must be boolean");
      q_.join_on.push_back(conjuncts(*on));
    }
    if (s.where) {
      auto w = bind_row(*s.where);
      if (!w) return std::unexpected(w.error());
      if ((*w)->type != DataType::Bool && !(*w)->is_null_literal) return type_error("WHERE condition must be boolean");
      q_.where = *w;
    }
    q_.distinct = s.distinct;

    bool any_agg = !s.group_by.empty();
    for (const auto& item : s.items) any_agg = any_agg || contains_aggregate(*item.expr);
    if (s.having) any_agg = true;
    q_.has_aggregation = any_agg;

    // GROUP BY: ordinals and select-list aliases resolve to select items.
    for (const auto& g : s.group_by) {
      const Expr* key = g.get();
      if (g->kind == ExprKind::Literal && std::holds_alternative<std::int64_t>(g->literal)) {
        const auto n = std::get<std::int64_t>(g->literal);
        if (n < 1 || n > std::int64_t(s.items.size()))
          return err(Code::GroupingError, std::format("GROUP BY position {} is not in select list", n));
        key = s.items[std::size_t(n - 1)].expr.get();
      } else if (g->kind == ExprKind::ColumnRef && g->table.empty() && !resolves_to_column(*g)) {
        for (const auto& item : s.items)
          if (item.alias == g->name) key = item.expr.get();
      }
      if (contains_aggregate(*key)) return err(Code::GroupingError, "aggregate functions are not allowed in GROUP BY");
      if (key->kind == ExprKind::Star) return err(Code::GroupingError, "GROUP BY * is not supported");
      auto b = bind_row(*key);
      if (!b) return std::unexpected(b.error());
      q_.group_keys.push_back(*b);
      q_.group_key_text.push_back(sql::to_sql(*key));
      q_.group_key_slot.push_back((*b)->kind == BKind::Slot ? std::optional((*b)->slot) : std::nullopt);
    }

    for (const auto& item : s.items) {
      if (item.expr->kind == ExprKind::Star) {
        q_.select_star = true;
        continue;
      }
      if (!any_agg) {
        // No aggregates at all. Bind it as a row query anyway, so the privacy analyzer can say
        // exactly why it's rejected.
        auto b = bind_row(*item.expr);
        if (!b) return std::unexpected(b.error());
        q_.outputs.push_back({output_name(item), *b});
        continue;
      }
      auto b = bind_post(*item.expr);
      if (!b) return std::unexpected(b.error());
      q_.outputs.push_back({output_name(item), *b});
    }
    if (q_.select_star && any_agg) return err(Code::GroupingError, "SELECT * cannot be combined with aggregation");

    if (s.having) {
      auto h = bind_post(*s.having);
      if (!h) return std::unexpected(h.error());
      if ((*h)->type != DataType::Bool) return type_error("HAVING condition must be boolean");
      q_.having = *h;
    }
    for (const auto& o : s.order_by) {
      BExprPtr e;
      if (o.expr->kind == ExprKind::Literal && std::holds_alternative<std::int64_t>(o.expr->literal)) {
        const auto n = std::get<std::int64_t>(o.expr->literal);
        if (n < 1 || n > std::int64_t(q_.outputs.size()))
          return err(Code::InvalidArgument, std::format("ORDER BY position {} is not in select list", n));
        e = q_.outputs[std::size_t(n - 1)].expr;
      } else if (o.expr->kind == ExprKind::ColumnRef && o.expr->table.empty()) {
        for (const auto& out : q_.outputs)
          if (out.name == o.expr->name) e = out.expr;
      }
      if (!e) {
        auto b = any_agg ? bind_post(*o.expr) : bind_row(*o.expr);
        if (!b) return std::unexpected(b.error());
        e = *b;
      }
      q_.order_by.push_back({e, o.desc});
    }
    if (s.limit) {
      if (*s.limit < 0) return err(Code::InvalidArgument, "LIMIT must not be negative");
      q_.limit = s.limit;
    }
    return std::move(q_);
  }

 private:
  Result<> add_table(const sql::TableRef& ref) {
    const catalog::TableInfo* t = q_.dataset->table(ref.name);
    if (!t)
      return err(Code::UndefinedTable, std::format("relation \"{}\" does not exist", ref.name),
                 std::format("tables of dataset \"{}\": {}", q_.dataset->name, table_list()));
    const std::string alias = ref.alias.empty() ? ref.name : ref.alias;
    for (const auto& bt : q_.tables)
      if (bt.alias == alias) return err(Code::InvalidArgument, std::format("table name \"{}\" specified more than once", alias));
    BoundTable bt{ref.name, alias, t, 0};
    q_.tables.push_back(bt);
    const auto ti = std::uint32_t(q_.tables.size() - 1);
    if (const auto* pu = t->privacy_unit()) q_.tables[ti].unit_slot = slot_for(ti, *pu);
    return {};
  }

  std::string table_list() const {
    std::string out;
    for (const auto& t : q_.dataset->tables) out += (out.empty() ? "" : ", ") + t.name;
    return out.empty() ? "(none)" : out;
  }

  std::uint32_t slot_for(std::uint32_t table, const catalog::ColumnInfo& c) {
    for (std::uint32_t i = 0; i < q_.slots.size(); ++i)
      if (q_.slots[i].table == table && q_.slots[i].column == c.name) return i;
    q_.slots.push_back({table, c.name, c.type, &c});
    return std::uint32_t(q_.slots.size() - 1);
  }

  bool resolves_to_column(const Expr& e) const {
    for (const auto& t : q_.tables)
      if ((e.table.empty() || e.table == t.alias) && t.info->column(e.name)) return true;
    return false;
  }

  Result<BExprPtr> column_ref(const Expr& e) {
    std::optional<std::pair<std::uint32_t, const catalog::ColumnInfo*>> found;
    for (std::uint32_t i = 0; i < q_.tables.size(); ++i) {
      const auto& t = q_.tables[i];
      if (!e.table.empty() && e.table != t.alias) continue;
      if (const auto* c = t.info->column(e.name)) {
        if (found) return err(Code::InvalidArgument, std::format("column reference \"{}\" is ambiguous", e.name));
        found = {i, c};
      }
    }
    if (!found) {
      if (!e.table.empty() &&
          std::ranges::none_of(q_.tables, [&](const BoundTable& t) { return t.alias == e.table; }))
        return err(Code::UndefinedTable, std::format("missing FROM-clause entry for table \"{}\"", e.table));
      return err(Code::UndefinedColumn,
                 std::format("column \"{}{}{}\" does not exist", e.table, e.table.empty() ? "" : ".", e.name));
    }
    auto b = std::make_shared<BExpr>();
    b->kind = BKind::Slot;
    b->slot = slot_for(found->first, *found->second);
    b->type = found->second->type;
    return BExprPtr(b);
  }

  static bool contains_aggregate(const Expr& e) {
    if (e.kind == ExprKind::Function && (is_aggregate_name(e.name) || is_unsupported_aggregate(e.name))) return true;
    for (const auto& a : e.args)
      if (a && contains_aggregate(*a)) return true;
    return false;
  }

  static std::string output_name(const sql::SelectItem& item) {
    if (!item.alias.empty()) return item.alias;
    if (item.expr->kind == ExprKind::ColumnRef) return item.expr->name;
    if (item.expr->kind == ExprKind::Function) return item.expr->name;
    return "?column?";
  }

  // expression binding

  enum class Phase { Row, Post };

  Result<BExprPtr> bind_row(const Expr& e) { return bind(e, Phase::Row); }

  Result<BExprPtr> bind_post(const Expr& e) {
    // A post-phase expression equal to a GROUP BY key refers to that key.
    if (e.kind != ExprKind::Literal) {
      const std::string text = sql::to_sql(e);
      for (std::uint32_t i = 0; i < q_.group_key_text.size(); ++i)
        if (q_.group_key_text[i] == text) {
          auto b = std::make_shared<BExpr>();
          b->kind = BKind::Slot;
          b->slot = i;
          b->type = q_.group_keys[i]->type;
          return BExprPtr(b);
        }
    }
    return bind(e, Phase::Post);
  }

  Result<BExprPtr> bind_child(const Expr& e, Phase ph) { return ph == Phase::Row ? bind_row(e) : bind_post(e); }

  Result<BExprPtr> bind_aggregate(const Expr& e) {
    if (is_unsupported_aggregate(e.name))
      return err(Code::PrivacyViolation, std::format("aggregate {}() is not supported", e.name),
                 "LaplaceDB supports COUNT, COUNT(DISTINCT), SUM and AVG");
    for (const auto& a : e.args)
      if (a && contains_aggregate(*a)) return err(Code::GroupingError, "aggregate function calls cannot be nested");
    BoundAgg agg;
    if (e.name == "count" && e.args.size() == 1 && e.args[0]->kind == ExprKind::Star) {
      if (e.distinct) return err(Code::SyntaxError, "COUNT(DISTINCT *) is not valid");
      agg.kind = AggKind::CountStar;
    } else {
      if (e.args.size() != 1) return err(Code::InvalidArgument, std::format("{}() takes exactly one argument", e.name));
      auto arg = bind_row(*e.args[0]);
      if (!arg) return std::unexpected(arg.error());
      agg.arg = *arg;
      if ((*arg)->kind == BKind::Slot) agg.arg_slot = (*arg)->slot;
      if (e.name == "count") {
        agg.kind = e.distinct ? AggKind::CountDistinct : AggKind::Count;
        if (agg.kind == AggKind::CountDistinct && agg.arg_slot)
          for (const auto& t : q_.tables)
            if (t.info->privacy_unit() && t.unit_slot == *agg.arg_slot) agg.distinct_on_unit = true;
        // Tables are joined on the unit, so any table's unit column will do.
        if (agg.kind == AggKind::CountDistinct && agg.arg_slot && q_.slots[*agg.arg_slot].info->is_privacy_unit)
          agg.distinct_on_unit = true;
      } else {
        if (e.distinct) return err(Code::NotSupported, std::format("{}(DISTINCT ...) is not supported", e.name));
        if (!is_numeric((*arg)->type))
          return type_error(std::format("{}() needs a numeric argument, got {}", e.name, type_name((*arg)->type)));
        agg.kind = e.name == "sum" ? AggKind::Sum : AggKind::Avg;
      }
    }
    agg.result_type = agg.kind == AggKind::Avg   ? DataType::Float64
                      : agg.kind == AggKind::Sum ? agg.arg->type
                                                 : DataType::Int64;
    agg.text = sql::to_sql(e);
    std::uint32_t idx = 0;
    for (; idx < q_.aggs.size(); ++idx)
      if (q_.aggs[idx].text == agg.text) break;
    if (idx == q_.aggs.size()) q_.aggs.push_back(std::move(agg));
    auto b = std::make_shared<BExpr>();
    b->kind = BKind::Slot;
    b->slot = std::uint32_t(q_.group_keys.size()) + idx;
    b->type = q_.aggs[idx].result_type;
    return BExprPtr(b);
  }

  Result<BExprPtr> bind(const Expr& e, Phase ph) {
    switch (e.kind) {
      case ExprKind::Literal:
        if (is_null(e.literal)) return make_const(Value{}, DataType::String, true);
        return make_const(e.literal, literal_type(e.literal));

      case ExprKind::ColumnRef:
        if (ph == Phase::Post)
          return err(Code::GroupingError,
                     std::format("column \"{}\" must appear in the GROUP BY clause or be used in an aggregate function", e.name));
        return column_ref(e);

      case ExprKind::Star:
        return err(Code::SyntaxError, "* is only allowed in the select list or COUNT(*)");

      case ExprKind::Function: {
        if (is_aggregate_name(e.name) || is_unsupported_aggregate(e.name)) {
          if (ph == Phase::Row) return err(Code::GroupingError, "aggregate functions are not allowed here");
          return bind_aggregate(e);
        }
        auto fn = function_by_name(e.name);
        if (!fn) return err(Code::UndefinedColumn, std::format("function {}() does not exist", e.name));
        std::vector<BExprPtr> args;
        for (const auto& a : e.args) {
          auto b = bind_child(*a, ph);
          if (!b) return std::unexpected(b.error());
          args.push_back(*b);
        }
        return make_function(*fn, std::move(args), e.name);
      }

      case ExprKind::Unary: {
        auto a = bind_child(*e.args[0], ph);
        if (!a) return std::unexpected(a.error());
        auto b = std::make_shared<BExpr>();
        b->kind = BKind::Unary;
        b->op = e.op;
        b->args = {*a};
        if (e.op == Op::Not) {
          if ((*a)->type != DataType::Bool && !(*a)->is_null_literal) return type_error("NOT needs a boolean");
          b->type = DataType::Bool;
        } else {
          if (!is_numeric((*a)->type)) return type_error("unary minus needs a number");
          b->type = (*a)->type;
        }
        return BExprPtr(b);
      }

      case ExprKind::Binary: {
        auto l = bind_child(*e.args[0], ph);
        if (!l) return std::unexpected(l.error());
        auto r = bind_child(*e.args[1], ph);
        if (!r) return std::unexpected(r.error());
        return make_binary(e.op, *l, *r);
      }

      case ExprKind::IsNull: {
        auto a = bind_child(*e.args[0], ph);
        if (!a) return std::unexpected(a.error());
        auto b = std::make_shared<BExpr>();
        b->kind = BKind::IsNull;
        b->type = DataType::Bool;
        b->negated = e.negated;
        b->args = {*a};
        return BExprPtr(b);
      }

      case ExprKind::InList:
      case ExprKind::Between: {
        std::vector<BExprPtr> args;
        for (const auto& a : e.args) {
          auto b = bind_child(*a, ph);
          if (!b) return std::unexpected(b.error());
          args.push_back(*b);
        }
        auto u = unify_all(std::move(args), e.kind == ExprKind::InList ? "IN" : "BETWEEN");
        if (!u) return std::unexpected(u.error());
        auto b = std::make_shared<BExpr>();
        b->kind = e.kind == ExprKind::InList ? BKind::In : BKind::Between;
        b->type = DataType::Bool;
        b->negated = e.negated;
        b->args = std::move(*u);
        return BExprPtr(b);
      }

      case ExprKind::Like: {
        auto l = bind_child(*e.args[0], ph);
        if (!l) return std::unexpected(l.error());
        auto r = bind_child(*e.args[1], ph);
        if (!r) return std::unexpected(r.error());
        for (const auto& x : {*l, *r})
          if (x->type != DataType::String && !x->is_null_literal) return type_error("LIKE needs text operands");
        auto b = std::make_shared<BExpr>();
        b->kind = BKind::Like;
        b->type = DataType::Bool;
        b->negated = e.negated;
        b->args = {*l, *r};
        return BExprPtr(b);
      }

      case ExprKind::Case: {
        std::size_t i = 0;
        BExprPtr operand;
        if (e.case_has_operand) {
          auto o = bind_child(*e.args[0], ph);
          if (!o) return std::unexpected(o.error());
          operand = *o;
          i = 1;
        }
        const std::size_t pairs_end = e.args.size() - (e.case_has_else ? 1 : 0);
        std::vector<BExprPtr> whens, thens;
        for (; i + 1 < pairs_end; i += 2) {
          auto w = bind_child(*e.args[i], ph);
          if (!w) return std::unexpected(w.error());
          auto t = bind_child(*e.args[i + 1], ph);
          if (!t) return std::unexpected(t.error());
          BExprPtr cond = *w;
          if (operand) {
            auto eq = make_binary(Op::Eq, operand, *w);
            if (!eq) return std::unexpected(eq.error());
            cond = *eq;
          }
          if (cond->type != DataType::Bool && !cond->is_null_literal) return type_error("CASE WHEN needs a boolean");
          whens.push_back(cond);
          thens.push_back(*t);
        }
        if (e.case_has_else) {
          auto el = bind_child(*e.args.back(), ph);
          if (!el) return std::unexpected(el.error());
          thens.push_back(*el);
        }
        auto u = unify_all(std::move(thens), "CASE");
        if (!u) return std::unexpected(u.error());
        auto b = std::make_shared<BExpr>();
        b->kind = BKind::Case;
        b->case_has_else = e.case_has_else;
        b->type = u->empty() ? DataType::String : u->front()->type;
        for (std::size_t k = 0; k < whens.size(); ++k) {
          b->args.push_back(whens[k]);
          b->args.push_back((*u)[k]);
        }
        if (e.case_has_else) b->args.push_back(u->back());
        return BExprPtr(b);
      }

      case ExprKind::Cast: {
        auto a = bind_child(*e.args[0], ph);
        if (!a) return std::unexpected(a.error());
        auto b = std::make_shared<BExpr>();
        b->kind = BKind::Cast;
        b->type = e.cast_type;
        b->args = {*a};
        return BExprPtr(b);
      }
    }
    return err(Code::Internal, "unhandled expression kind");
  }

  Result<BExprPtr> make_binary(Op op, BExprPtr l, BExprPtr r) {
    auto b = std::make_shared<BExpr>();
    b->kind = BKind::Binary;
    b->op = op;
    switch (op) {
      case Op::And:
      case Op::Or:
        for (const auto& x : {l, r})
          if (x->type != DataType::Bool && !x->is_null_literal) return type_error("AND/OR need boolean operands");
        b->type = DataType::Bool;
        break;
      case Op::Eq: case Op::Ne: case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: {
        auto t = unify(l, r);
        if (!t)
          return type_error(std::format("operator does not exist: {} {} {}", type_name(l->type),
                                        op == Op::Eq ? "=" : "<>", type_name(r->type)));
        l = coerce_to(l, *t);
        r = coerce_to(r, *t);
        b->type = DataType::Bool;
        break;
      }
      case Op::Concat:
        b->type = DataType::String;
        break;
      case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: {
        const DataType lt = l->is_null_literal ? r->type : l->type;
        const DataType rt = r->is_null_literal ? l->type : r->type;
        if (lt == DataType::Date && rt == DataType::Int64 && (op == Op::Add || op == Op::Sub)) {
          b->type = DataType::Date;
        } else if (lt == DataType::Date && rt == DataType::Date && op == Op::Sub) {
          b->type = DataType::Int64;
        } else if (is_numeric(lt) && is_numeric(rt)) {
          b->type = (lt == DataType::Float64 || rt == DataType::Float64) ? DataType::Float64 : DataType::Int64;
          if (b->type == DataType::Float64) {
            l = coerce_to(l, DataType::Float64);
            r = coerce_to(r, DataType::Float64);
          }
        } else {
          return type_error(std::format("arithmetic is not defined for {} and {}", type_name(lt), type_name(rt)));
        }
        break;
      }
      default:
        return err(Code::Internal, "unexpected binary operator");
    }
    b->args = {l, r};
    return BExprPtr(b);
  }

  Result<BExprPtr> make_function(Fn fn, std::vector<BExprPtr> args, std::string_view name) {
    auto arity = [&](std::size_t lo, std::size_t hi) -> Result<> {
      if (args.size() < lo || args.size() > hi)
        return err(Code::InvalidArgument, std::format("wrong number of arguments for {}()", name));
      return {};
    };
    auto b = std::make_shared<BExpr>();
    b->kind = BKind::Func;
    b->fn = fn;
    switch (fn) {
      case Fn::Lower: case Fn::Upper:
        LDB_TRY(arity(1, 1));
        if (args[0]->type != DataType::String && !args[0]->is_null_literal) return type_error(std::format("{}() needs text", name));
        b->type = DataType::String;
        break;
      case Fn::Length:
        LDB_TRY(arity(1, 1));
        if (args[0]->type != DataType::String && !args[0]->is_null_literal) return type_error("length() needs text");
        b->type = DataType::Int64;
        break;
      case Fn::Abs: case Fn::Floor: case Fn::Ceil:
        LDB_TRY(arity(1, 1));
        if (!is_numeric(args[0]->type)) return type_error(std::format("{}() needs a number", name));
        b->type = args[0]->type;
        break;
      case Fn::Round:
        LDB_TRY(arity(1, 2));
        if (!is_numeric(args[0]->type)) return type_error("round() needs a number");
        if (args.size() == 2 && args[1]->type != DataType::Int64) return type_error("round() digits must be an integer");
        b->type = args.size() == 2 ? DataType::Float64 : args[0]->type;
        if (b->type == DataType::Float64) args[0] = coerce_to(args[0], DataType::Float64);
        break;
      case Fn::Coalesce: {
        LDB_TRY(arity(1, 64));
        auto u = unify_all(std::move(args), "COALESCE");
        if (!u) return std::unexpected(u.error());
        args = std::move(*u);
        b->type = args.front()->type;
        break;
      }
      case Fn::Year: case Fn::Month: case Fn::Day:
        LDB_TRY(arity(1, 1));
        args[0] = coerce_to(args[0], DataType::Date);
        if (!args[0]) return type_error(std::format("{}() needs a date", name));
        b->type = DataType::Int64;
        break;
      case Fn::Concat:
        LDB_TRY(arity(1, 64));
        b->type = DataType::String;
        break;
    }
    b->args = std::move(args);
    return BExprPtr(b);
  }

  BoundQuery q_;
};

}  // namespace

std::vector<BExprPtr> conjuncts(const BExprPtr& e) {
  std::vector<BExprPtr> out;
  if (!e) return out;
  if (e->kind == BKind::Binary && e->op == Op::And) {
    for (const auto& a : e->args) {
      auto sub = conjuncts(a);
      out.insert(out.end(), sub.begin(), sub.end());
    }
  } else {
    out.push_back(e);
  }
  return out;
}

Result<BoundQuery> bind(const sql::SelectStmt& stmt, std::shared_ptr<const catalog::DatasetInfo> dataset) {
  return Binder(std::move(dataset)).run(stmt);
}

}  // namespace ldb::plan
