#include "sql/parser.h"

#include <charconv>
#include <cstdio>
#include <format>
#include <utility>

#include "sql/lexer.h"

namespace ldb::sql {
namespace {

constexpr int kMaxDepth = 1000;

#define LDB_ASSIGN(var, expr)                         \
  auto var##_res = (expr);                            \
  if (!var##_res) return std::unexpected(std::move(var##_res.error())); \
  auto var = std::move(*var##_res)

ExprPtr make(ExprKind k, Pos pos) {
  auto e = std::make_unique<Expr>();
  e->kind = k;
  e->pos = pos;
  return e;
}

class Parser {
 public:
  explicit Parser(std::string_view sql) : sql_(sql), toks_(tokenize(sql)) {}

  bool at_end() const { return cur().kind == Tok::End; }
  bool is_punct(std::string_view p) const { return is_punct_at(0, p); }
  bool accept_punct(std::string_view p) {
    if (!is_punct(p)) return false;
    ++i_;
    return true;
  }

  std::unexpected<Error> fail() const { return fail(cur()); }

  Result<Statement> statement() {
    const Token& t = cur();
    if (t.kind != Tok::Word) return fail();
    const std::string& w = t.text;
    if (w == "select") {
      LDB_ASSIGN(s, select());
      return Statement{std::move(s)};
    }
    if (w == "explain") {
      ++i_;
      if (!accept_word("privacy")) return fail();
      LDB_ASSIGN(s, select());
      return Statement{ExplainPrivacyStmt{std::move(s)}};
    }
    if (w == "set") return set_stmt();
    if (w == "show") return show_stmt();
    if (w == "begin" || w == "start" || w == "commit" || w == "end" || w == "rollback")
      return txn_stmt();
    for (std::string_view kw : {"insert", "update", "delete", "create", "drop", "alter",
                                "truncate", "copy", "grant", "revoke"}) {
      if (w == kw) return write_stmt();
    }
    return fail();
  }

 private:
  const Token& cur() const { return toks_[i_]; }
  const Token& peek(std::size_t k) const { return toks_[std::min(i_ + k, toks_.size() - 1)]; }
  bool is_punct_at(std::size_t k, std::string_view p) const {
    return peek(k).kind == Tok::Punct && peek(k).text == p;
  }
  bool is_word(std::string_view w) const { return cur().kind == Tok::Word && cur().text == w; }
  bool is_word_at(std::size_t k, std::string_view w) const {
    return peek(k).kind == Tok::Word && peek(k).text == w;
  }
  bool accept_word(std::string_view w) {
    if (!is_word(w)) return false;
    ++i_;
    return true;
  }
  std::string_view raw(const Token& t) const { return sql_.substr(t.offset, t.length); }

  std::unexpected<Error> fail(const Token& t) const {
    const auto lc = line_col(sql_, t.offset);
    std::string msg = t.kind == Tok::End
                          ? "syntax error at end of input"
                          : std::format("syntax error at or near \"{}\"", raw(t));
    return err(Code::SyntaxError, std::move(msg), std::format("line {}, column {}", lc.line, lc.column));
  }

  static bool is_ident(const Token& t) {
    return t.kind == Tok::QuotedIdent || (t.kind == Tok::Word && !is_reserved_word(t.text));
  }

  Result<std::string> ident() {
    if (!is_ident(cur())) return fail();
    return toks_[i_++].text;
  }

  // statements

  Result<SelectStmt> select() {
    SelectStmt s;
    if (!accept_word("select")) return fail();
    s.distinct = accept_word("distinct");
    do {
      LDB_ASSIGN(item, select_item());
      s.items.push_back(std::move(item));
    } while (accept_punct(","));
    if (accept_word("from")) {
      LDB_ASSIGN(t, table_ref());
      s.from = std::move(t);
      while (true) {
        if (is_word("inner") && is_word_at(1, "join")) ++i_;
        if (!is_word("join")) break;
        ++i_;
        JoinClause j;
        LDB_ASSIGN(jt, table_ref());
        j.table = std::move(jt);
        if (!accept_word("on")) return fail();
        LDB_ASSIGN(on, expr(0));
        j.on = std::move(on);
        s.joins.push_back(std::move(j));
      }
    }
    if (accept_word("where")) {
      LDB_ASSIGN(e, expr(0));
      s.where = std::move(e);
    }
    if (is_word("group") && is_word_at(1, "by")) {
      i_ += 2;
      do {
        LDB_ASSIGN(e, expr(0));
        s.group_by.push_back(std::move(e));
      } while (accept_punct(","));
    }
    if (accept_word("having")) {
      LDB_ASSIGN(e, expr(0));
      s.having = std::move(e);
    }
    if (is_word("order") && is_word_at(1, "by")) {
      i_ += 2;
      do {
        OrderItem o;
        LDB_ASSIGN(e, expr(0));
        o.expr = std::move(e);
        if (accept_word("desc")) o.desc = true;
        else accept_word("asc");
        s.order_by.push_back(std::move(o));
      } while (accept_punct(","));
    }
    if (accept_word("limit")) {
      if (cur().kind != Tok::Int) return fail();
      s.limit = toks_[i_++].ival;
    }
    return s;
  }

  Result<SelectItem> select_item() {
    SelectItem it;
    if (is_punct("*")) {
      it.expr = make(ExprKind::Star, {cur().offset});
      ++i_;
      return it;
    }
    if (is_ident(cur()) && is_punct_at(1, ".") && is_punct_at(2, "*")) {
      it.expr = make(ExprKind::Star, {cur().offset});
      it.expr->table = cur().text;
      i_ += 3;
      return it;
    }
    LDB_ASSIGN(e, expr(0));
    it.expr = std::move(e);
    LDB_ASSIGN(alias, optional_alias());
    it.alias = std::move(alias);
    return it;
  }

  Result<std::string> optional_alias() {
    if (accept_word("as")) {
      if (cur().kind != Tok::Word && cur().kind != Tok::QuotedIdent) return fail();
      return toks_[i_++].text;
    }
    if (is_ident(cur())) return toks_[i_++].text;
    return std::string{};
  }

  Result<TableRef> table_ref() {
    TableRef t;
    t.pos = {cur().offset};
    LDB_ASSIGN(name, ident());
    t.name = std::move(name);
    LDB_ASSIGN(alias, optional_alias());
    t.alias = std::move(alias);
    return t;
  }

  // name := ident ('.' ident)*   (any Word accepted, reserved or not)
  Result<std::string> dotted_name() {
    std::string name;
    while (true) {
      if (cur().kind != Tok::Word && cur().kind != Tok::QuotedIdent) return fail();
      name += toks_[i_++].text;
      if (!accept_punct(".")) break;
      name += '.';
    }
    return name;
  }

  Result<Statement> set_stmt() {
    ++i_;  // SET
    if ((is_word("session") || is_word("local")) && !is_punct_at(1, "=") &&
        !is_punct_at(1, ".") && !is_word_at(1, "to"))
      ++i_;
    SetStmt s;
    LDB_ASSIGN(name, dotted_name());
    s.name = std::move(name);
    if (!accept_punct("=") && !accept_word("to")) return fail();
    bool first = true;
    do {
      std::string v;
      const Token& t = cur();
      if (t.kind == Tok::Word || t.kind == Tok::QuotedIdent || t.kind == Tok::String) {
        v = t.text;
        ++i_;
      } else if (t.kind == Tok::Int || t.kind == Tok::Float) {
        v = std::string(raw(t));
        ++i_;
      } else if ((is_punct("-") || is_punct("+")) &&
                 (peek(1).kind == Tok::Int || peek(1).kind == Tok::Float)) {
        v = (is_punct("-") ? "-" : "") + std::string(raw(peek(1)));
        i_ += 2;
      } else {
        return fail();
      }
      if (!first) s.value += ", ";
      s.value += v;
      first = false;
    } while (accept_punct(","));
    return Statement{std::move(s)};
  }

  Result<Statement> show_stmt() {
    ++i_;  // SHOW
    LDB_ASSIGN(name, dotted_name());
    return Statement{ShowStmt{std::move(name)}};
  }

  Result<Statement> txn_stmt() {
    const std::string w = toks_[i_++].text;
    TxnKind k = TxnKind::Begin;
    if (w == "start") {
      if (!accept_word("transaction")) return fail();
      return Statement{TxnStmt{TxnKind::Begin}};
    }
    if (w == "commit" || w == "end") k = TxnKind::Commit;
    else if (w == "rollback") k = TxnKind::Rollback;
    if (!accept_word("transaction")) accept_word("work");
    return Statement{TxnStmt{k}};
  }

  Result<Statement> write_stmt() {
    WriteStmt w;
    for (char c : cur().text) w.keyword += static_cast<char>(c - 'a' + 'A');
    while (!at_end() && !is_punct(";")) {
      if (cur().kind == Tok::Invalid) return fail();
      ++i_;
    }
    return Statement{std::move(w)};
  }

  // expressions

  struct DepthGuard {
    int& d;
    int saved;
    explicit DepthGuard(int& x) : d(x), saved(x) { ++d; }
    ~DepthGuard() { d = saved; }
  };

  static int infix_bp(const Token& t, const Token& next) {
    if (t.kind == Tok::Word) {
      const auto& w = t.text;
      if (w == "or") return 1;
      if (w == "and") return 2;
      if (w == "is" || w == "in" || w == "between" || w == "like") return 4;
      if (w == "not" && next.kind == Tok::Word &&
          (next.text == "in" || next.text == "between" || next.text == "like"))
        return 4;
      return -1;
    }
    if (t.kind != Tok::Punct) return -1;
    const auto& p = t.text;
    if (p == "=" || p == "<>" || p == "!=" || p == "<" || p == "<=" || p == ">" || p == ">=")
      return 4;
    if (p == "||") return 5;
    if (p == "+" || p == "-") return 6;
    if (p == "*" || p == "/" || p == "%") return 7;
    if (p == "::") return 9;
    return -1;
  }

  static Op binary_op(const std::string& p) {
    if (p == "or") return Op::Or;
    if (p == "and") return Op::And;
    if (p == "=") return Op::Eq;
    if (p == "<>" || p == "!=") return Op::Ne;
    if (p == "<") return Op::Lt;
    if (p == "<=") return Op::Le;
    if (p == ">") return Op::Gt;
    if (p == ">=") return Op::Ge;
    if (p == "||") return Op::Concat;
    if (p == "+") return Op::Add;
    if (p == "-") return Op::Sub;
    if (p == "*") return Op::Mul;
    if (p == "/") return Op::Div;
    return Op::Mod;  // "%"
  }

  Result<ExprPtr> expr(int min_bp) {
    DepthGuard guard(depth_);
    if (depth_ > kMaxDepth) return fail();
    ExprPtr lhs;
    const Token& t = cur();
    if (t.kind == Tok::Word && t.text == "not") {
      ++i_;
      LDB_ASSIGN(r, expr(3));
      lhs = make(ExprKind::Unary, {t.offset});
      lhs->op = Op::Not;
      lhs->args.push_back(std::move(r));
    } else if (t.kind == Tok::Punct && t.text == "-") {
      ++i_;
      LDB_ASSIGN(r, expr(8));
      lhs = make(ExprKind::Unary, {t.offset});
      lhs->op = Op::Neg;
      lhs->args.push_back(std::move(r));
    } else if (t.kind == Tok::Punct && t.text == "+") {
      ++i_;
      LDB_ASSIGN(r, expr(8));
      lhs = std::move(r);
    } else {
      LDB_ASSIGN(p, primary());
      lhs = std::move(p);
    }

    while (true) {
      const Token& op = cur();
      const int bp = infix_bp(op, peek(1));
      if (bp < 0 || bp < min_bp) break;
      ++depth_;  // left-leaning chains count toward the nesting limit
      if (depth_ > kMaxDepth) return fail();
      const Pos pos = lhs->pos;
      ++i_;
      if (op.kind == Tok::Punct && op.text == "::") {
        LDB_ASSIGN(ty, type());
        auto e = make(ExprKind::Cast, pos);
        e->cast_type = ty;
        e->args.push_back(std::move(lhs));
        lhs = std::move(e);
      } else if (op.kind == Tok::Word && op.text == "is") {
        auto e = make(ExprKind::IsNull, pos);
        e->negated = accept_word("not");
        if (!accept_word("null")) return fail();
        e->args.push_back(std::move(lhs));
        lhs = std::move(e);
      } else if (op.kind == Tok::Word &&
                 (op.text == "not" || op.text == "in" || op.text == "between" ||
                  op.text == "like")) {
        const bool neg = op.text == "not";
        const std::string kw = neg ? toks_[i_++].text : op.text;
        LDB_ASSIGN(e, predicate(kw, neg, std::move(lhs), pos));
        lhs = std::move(e);
      } else {
        LDB_ASSIGN(rhs, expr(bp + 1));
        auto e = make(ExprKind::Binary, pos);
        e->op = binary_op(op.text);
        e->args.push_back(std::move(lhs));
        e->args.push_back(std::move(rhs));
        lhs = std::move(e);
      }
    }
    return lhs;
  }

  Result<ExprPtr> predicate(const std::string& kw, bool neg, ExprPtr lhs, Pos pos) {
    ExprPtr e;
    if (kw == "in") {
      e = make(ExprKind::InList, pos);
      e->args.push_back(std::move(lhs));
      if (!accept_punct("(")) return fail();
      do {
        LDB_ASSIGN(x, expr(0));
        e->args.push_back(std::move(x));
      } while (accept_punct(","));
      if (!accept_punct(")")) return fail();
    } else if (kw == "between") {
      e = make(ExprKind::Between, pos);
      e->args.push_back(std::move(lhs));
      LDB_ASSIGN(lo, expr(5));
      e->args.push_back(std::move(lo));
      if (!accept_word("and")) return fail();
      LDB_ASSIGN(hi, expr(5));
      e->args.push_back(std::move(hi));
    } else {
      e = make(ExprKind::Like, pos);
      e->args.push_back(std::move(lhs));
      LDB_ASSIGN(pat, expr(5));
      e->args.push_back(std::move(pat));
    }
    e->negated = neg;
    return e;
  }

  Result<DataType> type() {
    if (cur().kind != Tok::Word) return fail();
    const Token& t = cur();
    std::string name = t.text;
    std::size_t extra = 1;
    if (name == "double" && is_word_at(1, "precision")) {
      name = "float";
      extra = 2;
    }
    auto ty = parse_type_name(name);
    if (!ty) return fail();
    i_ += extra;
    if (accept_punct("(")) {  // length / precision modifiers are accepted and ignored
      if (cur().kind != Tok::Int) return fail();
      ++i_;
      if (accept_punct(",")) {
        if (cur().kind != Tok::Int) return fail();
        ++i_;
      }
      if (!accept_punct(")")) return fail();
    }
    return *ty;
  }

  Result<ExprPtr> primary() {
    const Token& t = cur();
    const Pos pos{t.offset};
    auto lit = [&](Value v) {
      auto e = make(ExprKind::Literal, pos);
      e->literal = std::move(v);
      ++i_;
      return e;
    };
    switch (t.kind) {
      case Tok::Int: return lit(t.ival);
      case Tok::Float: return lit(t.dval);
      case Tok::String: return lit(t.text);
      case Tok::Punct:
        if (t.text == "(") {
          ++i_;
          LDB_ASSIGN(e, expr(0));
          if (!accept_punct(")")) return fail();
          return e;
        }
        return fail();
      case Tok::QuotedIdent: return column_ref();
      case Tok::Word: break;
      default: return fail();
    }
    const std::string& w = t.text;
    if (w == "true") return lit(true);
    if (w == "false") return lit(false);
    if (w == "null") return lit(std::monostate{});
    if (w == "date" && peek(1).kind == Tok::String) {
      auto d = parse_date(peek(1).text);
      if (!d) return fail(peek(1));
      ++i_;
      return lit(Date{*d});
    }
    if (w == "case") return case_expr();
    if (w == "cast" && is_punct_at(1, "(")) {
      i_ += 2;
      auto e = make(ExprKind::Cast, pos);
      LDB_ASSIGN(x, expr(0));
      e->args.push_back(std::move(x));
      if (!accept_word("as")) return fail();
      LDB_ASSIGN(ty, type());
      e->cast_type = ty;
      if (!accept_punct(")")) return fail();
      return e;
    }
    if (is_punct_at(1, "(") && (!is_reserved_word(w) || w == "left" || w == "right"))
      return function_call();
    return column_ref();
  }

  Result<ExprPtr> column_ref() {
    auto e = make(ExprKind::ColumnRef, {cur().offset});
    LDB_ASSIGN(first, ident());
    if (accept_punct(".")) {
      LDB_ASSIGN(second, ident());
      e->table = std::move(first);
      e->name = std::move(second);
    } else {
      e->name = std::move(first);
    }
    return e;
  }

  Result<ExprPtr> function_call() {
    auto e = make(ExprKind::Function, {cur().offset});
    e->name = cur().text;
    i_ += 2;  // name (
    if (accept_punct(")")) return e;
    if (is_punct("*")) {
      if (e->name != "count") return fail();
      e->args.push_back(make(ExprKind::Star, {cur().offset}));
      ++i_;
    } else {
      e->distinct = accept_word("distinct");
      do {
        LDB_ASSIGN(x, expr(0));
        e->args.push_back(std::move(x));
      } while (accept_punct(","));
    }
    if (!accept_punct(")")) return fail();
    return e;
  }

  Result<ExprPtr> case_expr() {
    auto e = make(ExprKind::Case, {cur().offset});
    ++i_;
    if (!is_word("when")) {
      LDB_ASSIGN(op, expr(0));
      e->case_has_operand = true;
      e->args.push_back(std::move(op));
    }
    if (!is_word("when")) return fail();
    while (accept_word("when")) {
      LDB_ASSIGN(c, expr(0));
      if (!accept_word("then")) return fail();
      LDB_ASSIGN(r, expr(0));
      e->args.push_back(std::move(c));
      e->args.push_back(std::move(r));
    }
    if (accept_word("else")) {
      LDB_ASSIGN(x, expr(0));
      e->case_has_else = true;
      e->args.push_back(std::move(x));
    }
    if (!accept_word("end")) return fail();
    return e;
  }

  std::string_view sql_;
  std::vector<Token> toks_;
  std::size_t i_ = 0;
  int depth_ = 0;
};

// printer

bool plain_ident(std::string_view s) {
  if (s.empty() || is_reserved_word(s)) return false;
  auto ok0 = [](char c) { return (c >= 'a' && c <= 'z') || c == '_'; };
  auto ok = [&](char c) { return ok0(c) || (c >= '0' && c <= '9') || c == '$'; };
  if (!ok0(s[0])) return false;
  for (char c : s) {
    if (!ok(c)) return false;
  }
  return true;
}

void put_ident(std::string& out, std::string_view s) {
  if (plain_ident(s)) {
    out += s;
    return;
  }
  out += '"';
  for (char c : s) {
    if (c == '"') out += '"';
    out += c;
  }
  out += '"';
}

void put_string(std::string& out, std::string_view s) {
  out += '\'';
  for (char c : s) {
    if (c == '\'') out += '\'';
    out += c;
  }
  out += '\'';
}

// Dotted names (SET / SHOW): each segment printed as an identifier.
void put_dotted(std::string& out, std::string_view name) {
  std::size_t start = 0;
  while (true) {
    const auto dot = name.find('.', start);
    put_ident(out, name.substr(start, dot == std::string_view::npos ? dot : dot - start));
    if (dot == std::string_view::npos) break;
    out += '.';
    start = dot + 1;
  }
}

std::string_view op_text(Op op) {
  switch (op) {
    case Op::None: return "?";
    case Op::Neg: return "-";
    case Op::Not: return "NOT";
    case Op::Add: return "+";
    case Op::Sub: return "-";
    case Op::Mul: return "*";
    case Op::Div: return "/";
    case Op::Mod: return "%";
    case Op::Eq: return "=";
    case Op::Ne: return "<>";
    case Op::Lt: return "<";
    case Op::Le: return "<=";
    case Op::Gt: return ">";
    case Op::Ge: return ">=";
    case Op::And: return "AND";
    case Op::Or: return "OR";
    case Op::Concat: return "||";
  }
  return "?";
}

void put_double(std::string& out, double d) {
  char buf[64];
  auto [p, ec] = std::to_chars(buf, buf + sizeof buf, d);
  std::string_view v(buf, static_cast<std::size_t>(p - buf));
  out += v;
  if (v.find_first_of(".eEni") == std::string_view::npos) out += ".0";
}

void print(std::string& out, const Expr& e);

void print_list(std::string& out, const std::vector<ExprPtr>& v, std::size_t from = 0) {
  for (std::size_t i = from; i < v.size(); ++i) {
    if (i > from) out += ", ";
    print(out, *v[i]);
  }
}

void print(std::string& out, const Expr& e) {
  switch (e.kind) {
    case ExprKind::Literal:
      std::visit(
          [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::monostate>) out += "NULL";
            else if constexpr (std::is_same_v<T, bool>) out += v ? "TRUE" : "FALSE";
            else if constexpr (std::is_same_v<T, std::int64_t>) out += std::to_string(v);
            else if constexpr (std::is_same_v<T, double>) put_double(out, v);
            else if constexpr (std::is_same_v<T, std::string>) put_string(out, v);
            else out += "DATE '" + format_date(v.days) + "'";
          },
          e.literal);
      break;
    case ExprKind::ColumnRef:
      if (!e.table.empty()) {
        put_ident(out, e.table);
        out += '.';
      }
      put_ident(out, e.name);
      break;
    case ExprKind::Star:
      if (!e.table.empty()) {
        put_ident(out, e.table);
        out += '.';
      }
      out += '*';
      break;
    case ExprKind::Unary:
      out += '(';
      out += op_text(e.op);
      if (e.op == Op::Not) out += ' ';
      print(out, *e.args[0]);
      out += ')';
      break;
    case ExprKind::Binary:
      out += '(';
      print(out, *e.args[0]);
      out += ' ';
      out += op_text(e.op);
      out += ' ';
      print(out, *e.args[1]);
      out += ')';
      break;
    case ExprKind::IsNull:
      out += '(';
      print(out, *e.args[0]);
      out += e.negated ? " IS NOT NULL)" : " IS NULL)";
      break;
    case ExprKind::InList:
      out += '(';
      print(out, *e.args[0]);
      out += e.negated ? " NOT IN (" : " IN (";
      print_list(out, e.args, 1);
      out += "))";
      break;
    case ExprKind::Between:
      out += '(';
      print(out, *e.args[0]);
      out += e.negated ? " NOT BETWEEN " : " BETWEEN ";
      print(out, *e.args[1]);
      out += " AND ";
      print(out, *e.args[2]);
      out += ')';
      break;
    case ExprKind::Like:
      out += '(';
      print(out, *e.args[0]);
      out += e.negated ? " NOT LIKE " : " LIKE ";
      print(out, *e.args[1]);
      out += ')';
      break;
    case ExprKind::Function:
      out += e.name;  // function names are bare lower-case words
      out += '(';
      if (e.distinct) out += "DISTINCT ";
      print_list(out, e.args);
      out += ')';
      break;
    case ExprKind::Case: {
      out += "CASE";
      std::size_t i = 0;
      if (e.case_has_operand) {
        out += ' ';
        print(out, *e.args[i++]);
      }
      const std::size_t end = e.args.size() - (e.case_has_else ? 1 : 0);
      for (; i + 1 < end; i += 2) {
        out += " WHEN ";
        print(out, *e.args[i]);
        out += " THEN ";
        print(out, *e.args[i + 1]);
      }
      if (e.case_has_else) {
        out += " ELSE ";
        print(out, *e.args.back());
      }
      out += " END";
      break;
    }
    case ExprKind::Cast:
      out += "CAST(";
      print(out, *e.args[0]);
      out += " AS ";
      out += type_name(e.cast_type);
      out += ')';
      break;
  }
}

void print_table(std::string& out, const TableRef& t) {
  put_ident(out, t.name);
  if (!t.alias.empty()) {
    out += " AS ";
    put_ident(out, t.alias);
  }
}

void print(std::string& out, const SelectStmt& s) {
  out += "SELECT ";
  if (s.distinct) out += "DISTINCT ";
  for (std::size_t i = 0; i < s.items.size(); ++i) {
    if (i) out += ", ";
    print(out, *s.items[i].expr);
    if (!s.items[i].alias.empty()) {
      out += " AS ";
      put_ident(out, s.items[i].alias);
    }
  }
  if (s.from) {
    out += " FROM ";
    print_table(out, *s.from);
    for (const auto& j : s.joins) {
      out += " JOIN ";
      print_table(out, j.table);
      out += " ON ";
      print(out, *j.on);
    }
  }
  if (s.where) {
    out += " WHERE ";
    print(out, *s.where);
  }
  if (!s.group_by.empty()) {
    out += " GROUP BY ";
    print_list(out, s.group_by);
  }
  if (s.having) {
    out += " HAVING ";
    print(out, *s.having);
  }
  if (!s.order_by.empty()) {
    out += " ORDER BY ";
    for (std::size_t i = 0; i < s.order_by.size(); ++i) {
      if (i) out += ", ";
      print(out, *s.order_by[i].expr);
      if (s.order_by[i].desc) out += " DESC";
    }
  }
  if (s.limit) out += " LIMIT " + std::to_string(*s.limit);
}

}  // namespace

Result<std::vector<Statement>> parse(std::string_view sql) {
  Parser p(sql);
  std::vector<Statement> out;
  while (true) {
    while (p.accept_punct(";")) {}
    if (p.at_end()) break;
    auto st = p.statement();
    if (!st) return std::unexpected(std::move(st.error()));
    out.push_back(std::move(*st));
    if (!p.at_end() && !p.is_punct(";")) return p.fail();
  }
  return out;
}

Result<Statement> parse_one(std::string_view sql) {
  Parser p(sql);
  while (p.accept_punct(";")) {}  // tolerate leading empty statements
  auto st = p.statement();
  if (!st) return std::unexpected(std::move(st.error()));
  while (p.accept_punct(";")) {}
  if (!p.at_end()) return p.fail();
  return std::move(*st);
}

std::string to_sql(const Expr& expr) {
  std::string out;
  print(out, expr);
  return out;
}

std::string to_sql(const Statement& stmt) {
  std::string out;
  std::visit(
      [&](const auto& s) {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::is_same_v<T, SelectStmt>) {
          print(out, s);
        } else if constexpr (std::is_same_v<T, ExplainPrivacyStmt>) {
          out += "EXPLAIN PRIVACY ";
          print(out, s.select);
        } else if constexpr (std::is_same_v<T, SetStmt>) {
          out += "SET ";
          put_dotted(out, s.name);
          if (s.value == "default") {
            out += " = DEFAULT";
          } else {
            out += " = ";
            put_string(out, s.value);
          }
        } else if constexpr (std::is_same_v<T, ShowStmt>) {
          if (s.name == "all") {
            out += "SHOW ALL";
          } else {
            out += "SHOW ";
            put_dotted(out, s.name);
          }
        } else if constexpr (std::is_same_v<T, TxnStmt>) {
          out += s.kind == TxnKind::Begin ? "BEGIN" : s.kind == TxnKind::Commit ? "COMMIT"
                                                                               : "ROLLBACK";
        } else {
          out += s.keyword;
        }
      },
      stmt);
  return out;
}

}  // namespace ldb::sql
