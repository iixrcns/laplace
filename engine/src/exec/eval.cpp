#include "exec/eval.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>

namespace ldb::exec {

using plan::BExpr;
using plan::BKind;
using plan::Fn;
using sql::Op;
using storage::Column;

namespace {

Column all_null(DataType t, std::size_t n) {
  Column c(t);
  c.reserve(n);
  for (std::size_t i = 0; i < n; ++i) c.append_null();
  return c;
}

Column const_column(const BExpr& e, std::size_t n) {
  if (e.is_null_literal || is_null(e.value)) return all_null(e.type, n);
  Column c(e.type);
  switch (e.type) {
    case DataType::Float64:
      c.dbls.assign(n, std::holds_alternative<double>(e.value) ? std::get<double>(e.value)
                                                               : double(std::get<std::int64_t>(e.value)));
      break;
    case DataType::String: c.strs.assign(n, std::get<std::string>(e.value)); break;
    case DataType::Bool: c.ints.assign(n, std::get<bool>(e.value) ? 1 : 0); break;
    case DataType::Date: c.ints.assign(n, std::get<Date>(e.value).days); break;
    case DataType::Int64: c.ints.assign(n, std::get<std::int64_t>(e.value)); break;
  }
  return c;
}

// Result validity = AND of input validities.
std::vector<std::uint8_t> merge_valid(const Column& a, const Column& b, std::size_t n) {
  if (!a.has_nulls() && !b.has_nulls()) return {};
  std::vector<std::uint8_t> v(n, 1);
  for (std::size_t i = 0; i < n; ++i) v[i] = !a.is_null(i) && !b.is_null(i);
  return v;
}

void set_null(Column& c, std::size_t i) {
  if (c.valid.empty()) c.valid.assign(c.size(), 1);
  c.valid[i] = 0;
}

bool is_cmp(Op op) { return op == Op::Eq || op == Op::Ne || op == Op::Lt || op == Op::Le || op == Op::Gt || op == Op::Ge; }

template <typename T>
bool cmp(Op op, const T& a, const T& b) {
  switch (op) {
    case Op::Eq: return a == b;
    case Op::Ne: return a != b;
    case Op::Lt: return a < b;
    case Op::Le: return a <= b;
    case Op::Gt: return a > b;
    case Op::Ge: return a >= b;
    default: return false;
  }
}

Column compare(Op op, const Column& l, const Column& r, std::size_t n) {
  Column out(DataType::Bool);
  out.ints.resize(n);
  out.valid = merge_valid(l, r, n);
  switch (l.type) {
    case DataType::Float64:
      for (std::size_t i = 0; i < n; ++i) out.ints[i] = cmp(op, l.dbls[i], r.dbls[i]);
      break;
    case DataType::String:
      for (std::size_t i = 0; i < n; ++i) out.ints[i] = cmp(op, l.strs[i], r.strs[i]);
      break;
    default:
      for (std::size_t i = 0; i < n; ++i) out.ints[i] = cmp(op, l.ints[i], r.ints[i]);
  }
  if (!out.valid.empty())
    for (std::size_t i = 0; i < n; ++i)
      if (!out.valid[i]) out.ints[i] = 0;
  return out;
}

Column arith(Op op, const Column& l, const Column& r, DataType rt, std::size_t n) {
  Column out(rt);
  out.valid = merge_valid(l, r, n);
  if (rt == DataType::Float64) {
    out.dbls.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
      const double a = l.dbls[i], b = r.dbls[i];
      double v = 0;
      switch (op) {
        case Op::Add: v = a + b; break;
        case Op::Sub: v = a - b; break;
        case Op::Mul: v = a * b; break;
        case Op::Div: v = b == 0 ? NAN : a / b; break;
        case Op::Mod: v = b == 0 ? NAN : std::fmod(a, b); break;
        default: break;
      }
      if (!std::isfinite(v)) {
        set_null(out, i);
        v = 0;
      }
      out.dbls[i] = v;
    }
    return out;
  }
  out.ints.resize(n);
  for (std::size_t i = 0; i < n; ++i) {
    const std::int64_t a = l.ints[i], b = r.ints[i];
    std::int64_t v = 0;
    bool bad = false;
    switch (op) {
      case Op::Add: bad = __builtin_add_overflow(a, b, &v); break;
      case Op::Sub: bad = __builtin_sub_overflow(a, b, &v); break;
      case Op::Mul: bad = __builtin_mul_overflow(a, b, &v); break;
      case Op::Div:
        bad = b == 0 || (a == INT64_MIN && b == -1);
        if (!bad) v = a / b;
        break;
      case Op::Mod:
        bad = b == 0 || (a == INT64_MIN && b == -1);
        if (!bad) v = a % b;
        break;
      default: bad = true;
    }
    if (rt == DataType::Date && !bad && (v < INT32_MIN || v > INT32_MAX)) bad = true;
    if (bad) {
      set_null(out, i);
      v = 0;
    }
    out.ints[i] = v;
  }
  return out;
}

Column logical(Op op, const Column& l, const Column& r, std::size_t n) {
  // SQL three-valued logic.
  Column out(DataType::Bool);
  out.ints.resize(n);
  for (std::size_t i = 0; i < n; ++i) {
    const bool ln = l.is_null(i), rn = r.is_null(i);
    const bool lv = l.ints[i] != 0, rv = r.ints[i] != 0;
    if (op == Op::And) {
      if ((!ln && !lv) || (!rn && !rv)) out.ints[i] = 0;
      else if (ln || rn) set_null(out, i);
      else out.ints[i] = 1;
    } else {
      if ((!ln && lv) || (!rn && rv)) out.ints[i] = 1;
      else if (ln || rn) set_null(out, i);
      else out.ints[i] = 0;
    }
  }
  return out;
}

bool like_match(std::string_view s, std::string_view p) {
  std::size_t si = 0, pi = 0, star = std::string_view::npos, mark = 0;
  while (si < s.size()) {
    if (pi < p.size() && (p[pi] == '_' || p[pi] == s[si])) {
      ++si;
      ++pi;
    } else if (pi < p.size() && p[pi] == '%') {
      star = pi++;
      mark = si;
    } else if (star != std::string_view::npos) {
      pi = star + 1;
      si = ++mark;
    } else {
      return false;
    }
  }
  while (pi < p.size() && p[pi] == '%') ++pi;
  return pi == p.size();
}

Value cast_value(const Value& v, DataType to) {
  if (is_null(v)) return v;
  switch (to) {
    case DataType::String: return value_to_text(v);
    case DataType::Int64:
      if (auto* i = std::get_if<std::int64_t>(&v)) return *i;
      if (auto* d = std::get_if<double>(&v)) {
        const double r = std::nearbyint(*d);
        if (!std::isfinite(r) || r < -9.2e18 || r > 9.2e18) return {};
        return std::int64_t(r);
      }
      if (auto* b = std::get_if<bool>(&v)) return std::int64_t(*b);
      if (auto* s = std::get_if<std::string>(&v)) {
        std::int64_t x = 0;
        auto [p, ec] = std::from_chars(s->data(), s->data() + s->size(), x);
        if (ec == std::errc{} && p == s->data() + s->size()) return x;
      }
      return {};
    case DataType::Float64:
      if (auto* i = std::get_if<std::int64_t>(&v)) return double(*i);
      if (auto* d = std::get_if<double>(&v)) return *d;
      if (auto* s = std::get_if<std::string>(&v)) {
        double x = 0;
        auto [p, ec] = std::from_chars(s->data(), s->data() + s->size(), x);
        if (ec == std::errc{} && p == s->data() + s->size() && std::isfinite(x)) return x;
      }
      return {};
    case DataType::Bool:
      if (auto* b = std::get_if<bool>(&v)) return *b;
      if (auto* i = std::get_if<std::int64_t>(&v)) return *i != 0;
      if (auto* s = std::get_if<std::string>(&v)) {
        if (*s == "true" || *s == "t") return true;
        if (*s == "false" || *s == "f") return false;
      }
      return {};
    case DataType::Date:
      if (auto* d = std::get_if<Date>(&v)) return *d;
      if (auto* s = std::get_if<std::string>(&v))
        if (auto x = parse_date(*s)) return Date{*x};
      return {};
  }
  return {};
}

std::chrono::year_month_day ymd(std::int32_t days) {
  return std::chrono::year_month_day{std::chrono::sys_days{std::chrono::days{days}}};
}

Value apply_fn(Fn fn, const std::vector<Value>& a) {
  auto num = [](const Value& v) -> std::optional<double> {
    if (auto* i = std::get_if<std::int64_t>(&v)) return double(*i);
    if (auto* d = std::get_if<double>(&v)) return *d;
    return std::nullopt;
  };
  if (fn == Fn::Coalesce) {
    for (const auto& v : a)
      if (!is_null(v)) return v;
    return {};
  }
  if (fn == Fn::Concat) {
    std::string out;
    for (const auto& v : a)
      if (!is_null(v)) out += value_to_text(v);
    return out;
  }
  for (const auto& v : a)
    if (is_null(v)) return {};
  switch (fn) {
    case Fn::Lower: case Fn::Upper: {
      std::string s = std::get<std::string>(a[0]);
      for (auto& c : s) c = char(fn == Fn::Lower ? std::tolower((unsigned char)c) : std::toupper((unsigned char)c));
      return s;
    }
    case Fn::Length: return std::int64_t(std::get<std::string>(a[0]).size());
    case Fn::Abs:
      if (auto* i = std::get_if<std::int64_t>(&a[0])) return *i == INT64_MIN ? Value{} : Value{*i < 0 ? -*i : *i};
      return std::fabs(std::get<double>(a[0]));
    case Fn::Floor: case Fn::Ceil:
      if (auto* i = std::get_if<std::int64_t>(&a[0])) return *i;
      return fn == Fn::Floor ? std::floor(std::get<double>(a[0])) : std::ceil(std::get<double>(a[0]));
    case Fn::Round: {
      if (a.size() == 1) {
        if (auto* i = std::get_if<std::int64_t>(&a[0])) return *i;
        return std::round(std::get<double>(a[0]));
      }
      const double x = *num(a[0]);
      const auto digits = std::clamp<std::int64_t>(std::get<std::int64_t>(a[1]), -15, 15);
      const double f = std::pow(10.0, double(digits));
      return std::round(x * f) / f;
    }
    case Fn::Year: return std::int64_t(int(ymd(std::get<Date>(a[0]).days).year()));
    case Fn::Month: return std::int64_t(unsigned(ymd(std::get<Date>(a[0]).days).month()));
    case Fn::Day: return std::int64_t(unsigned(ymd(std::get<Date>(a[0]).days).day()));
    default: return {};
  }
}

// Generic row-at-a-time path for the less common expression kinds.
Result<Column> eval_rowwise(const BExpr& e, const Batch& b) {
  std::vector<Column> args;
  for (const auto& a : e.args) {
    auto c = eval(*a, b);
    if (!c) return std::unexpected(c.error());
    args.push_back(std::move(*c));
  }
  Column out(e.type);
  out.reserve(b.rows);
  std::vector<Value> vals(args.size());
  for (std::size_t i = 0; i < b.rows; ++i) {
    Value r;
    switch (e.kind) {
      case BKind::Cast: r = cast_value(args[0].get(i), e.type); break;
      case BKind::Func:
        for (std::size_t k = 0; k < args.size(); ++k) vals[k] = args[k].get(i);
        r = apply_fn(e.fn, vals);
        if (auto* d = std::get_if<double>(&r); d && !std::isfinite(*d)) r = {};
        break;
      case BKind::Like: {
        const Value s = args[0].get(i), p = args[1].get(i);
        if (!is_null(s) && !is_null(p))
          r = like_match(std::get<std::string>(s), std::get<std::string>(p)) != e.negated;
        break;
      }
      case BKind::In: {
        const Value x = args[0].get(i);
        if (is_null(x)) break;
        bool found = false, saw_null = false;
        for (std::size_t k = 1; k < args.size() && !found; ++k) {
          const Value y = args[k].get(i);
          if (is_null(y)) saw_null = true;
          else found = compare_values(x, y) == 0;
        }
        if (found) r = !e.negated;
        else if (!saw_null) r = e.negated;
        break;
      }
      case BKind::Between: {
        const Value x = args[0].get(i), lo = args[1].get(i), hi = args[2].get(i);
        if (is_null(x) || is_null(lo) || is_null(hi)) break;
        const bool in = compare_values(x, lo) >= 0 && compare_values(x, hi) <= 0;
        r = in != e.negated;
        break;
      }
      case BKind::Case: {
        const std::size_t pairs = (args.size() - (e.case_has_else ? 1 : 0)) / 2;
        bool matched = false;
        for (std::size_t k = 0; k < pairs && !matched; ++k)
          if (!args[2 * k].is_null(i) && args[2 * k].ints[i]) {
            r = args[2 * k + 1].get(i);
            matched = true;
          }
        if (!matched && e.case_has_else) r = args.back().get(i);
        break;
      }
      default: return err(Code::Internal, "eval: unexpected kind in row-wise path");
    }
    // Normalise ints in a FLOAT64 result (e.g. CASE mixing types after coercion).
    if (e.type == DataType::Float64)
      if (auto* iv = std::get_if<std::int64_t>(&r)) r = double(*iv);
    if (!out.append(r)) out.append_null();
  }
  return out;
}

}  // namespace

Result<Column> eval(const BExpr& e, const Batch& b) {
  const std::size_t n = b.rows;
  switch (e.kind) {
    case BKind::Const: return const_column(e, n);
    case BKind::Slot:
      if (e.slot >= b.slots.size() || !b.slots[e.slot]) return err(Code::Internal, "eval: slot out of range");
      return *b.slots[e.slot];
    case BKind::Unary: {
      auto a = eval(*e.args[0], b);
      if (!a) return a;
      if (e.op == Op::Not) {
        for (auto& v : a->ints) v = !v;
        return a;
      }
      if (a->type == DataType::Float64) {
        for (auto& v : a->dbls) v = -v;
      } else {
        for (std::size_t i = 0; i < n; ++i) {
          if (a->ints[i] == INT64_MIN) set_null(*a, i);
          else a->ints[i] = -a->ints[i];
        }
      }
      return a;
    }
    case BKind::IsNull: {
      auto a = eval(*e.args[0], b);
      if (!a) return a;
      Column out(DataType::Bool);
      out.ints.resize(n);
      for (std::size_t i = 0; i < n; ++i) out.ints[i] = a->is_null(i) != e.negated;
      return out;
    }
    case BKind::Binary: {
      auto l = eval(*e.args[0], b);
      if (!l) return l;
      auto r = eval(*e.args[1], b);
      if (!r) return r;
      if (e.args[0]->is_null_literal || e.args[1]->is_null_literal) {
        if (e.op == Op::And || e.op == Op::Or) {
          // NULL literal of type String: reinterpret as an all-NULL BOOL column.
          if (e.args[0]->is_null_literal) *l = all_null(DataType::Bool, n);
          if (e.args[1]->is_null_literal) *r = all_null(DataType::Bool, n);
          return logical(e.op, *l, *r, n);
        }
        if (e.op != Op::Concat) return all_null(e.type, n);
      }
      if (e.op == Op::And || e.op == Op::Or) return logical(e.op, *l, *r, n);
      if (is_cmp(e.op)) return compare(e.op, *l, *r, n);
      if (e.op == Op::Concat) {
        Column out(DataType::String);
        out.strs.resize(n);
        out.valid = merge_valid(*l, *r, n);
        for (std::size_t i = 0; i < n; ++i)
          if (!out.is_null(i)) out.strs[i] = value_to_text(l->get(i)) + value_to_text(r->get(i));
        return out;
      }
      return arith(e.op, *l, *r, e.type, n);
    }
    default:
      return eval_rowwise(e, b);
  }
}

std::vector<std::uint32_t> true_rows(const Column& c) {
  std::vector<std::uint32_t> out;
  out.reserve(c.ints.size());
  for (std::size_t i = 0; i < c.ints.size(); ++i)
    if (c.ints[i] && !c.is_null(i)) out.push_back(std::uint32_t(i));
  return out;
}

Column gather(const Column& c, const std::vector<std::uint32_t>& idx) {
  Column out(c.type);
  switch (c.type) {
    case DataType::Float64:
      out.dbls.reserve(idx.size());
      for (auto i : idx) out.dbls.push_back(c.dbls[i]);
      break;
    case DataType::String:
      out.strs.reserve(idx.size());
      for (auto i : idx) out.strs.push_back(c.strs[i]);
      break;
    default:
      out.ints.reserve(idx.size());
      for (auto i : idx) out.ints.push_back(c.ints[i]);
  }
  if (c.has_nulls()) {
    out.valid.reserve(idx.size());
    for (auto i : idx) out.valid.push_back(c.valid[i]);
  }
  return out;
}

int compare_values(const Value& a, const Value& b) {
  if (is_null(a) || is_null(b)) return int(!is_null(a)) - int(!is_null(b));
  if (a.index() != b.index()) {
    // Mixed int/double after coercion gaps: compare numerically.
    auto num = [](const Value& v) {
      if (auto* i = std::get_if<std::int64_t>(&v)) return double(*i);
      if (auto* d = std::get_if<double>(&v)) return *d;
      return 0.0;
    };
    const double x = num(a), y = num(b);
    return x < y ? -1 : x > y ? 1 : 0;
  }
  return std::visit(
      [&](const auto& x) -> int {
        using T = std::decay_t<decltype(x)>;
        const T& y = std::get<T>(b);
        if constexpr (std::is_same_v<T, std::monostate>) return 0;
        else return x < y ? -1 : y < x ? 1 : 0;
      },
      a);
}

std::string value_to_text(const Value& v) {
  return std::visit(
      [](const auto& x) -> std::string {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, std::monostate>) return "";
        else if constexpr (std::is_same_v<T, bool>) return x ? "t" : "f";
        else if constexpr (std::is_same_v<T, std::int64_t>) return std::to_string(x);
        else if constexpr (std::is_same_v<T, double>) {
          char buf[64];
          auto [p, ec] = std::to_chars(buf, buf + sizeof buf, x);
          return std::string(buf, p);
        } else if constexpr (std::is_same_v<T, Date>) return format_date(x.days);
        else return x;
      },
      v);
}

}  // namespace ldb::exec
