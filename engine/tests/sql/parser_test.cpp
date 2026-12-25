#include "sql/parser.h"

#include <gtest/gtest.h>

#include <cmath>

namespace ldb::sql {
namespace {

// Canonical text of a single statement; fails the test on a parse error.
std::string canon(std::string_view sql) {
  auto r = parse_one(sql);
  EXPECT_TRUE(r.has_value()) << sql << " -> " << (r ? "" : r.error().message);
  return r ? to_sql(*r) : "<error>";
}

SelectStmt sel(std::string_view sql) {
  auto r = parse_one(sql);
  EXPECT_TRUE(r.has_value()) << sql;
  if (!r || !std::holds_alternative<SelectStmt>(*r)) return {};
  return std::move(std::get<SelectStmt>(*r));
}

// First select item expression.
ExprPtr first_expr(std::string_view sql) {
  auto s = sel(sql);
  return s.items.empty() ? nullptr : std::move(s.items[0].expr);
}

std::string ex(std::string_view e) {
  auto p = first_expr(std::string("SELECT ") + std::string(e));
  return p ? to_sql(*p) : "<error>";
}

Error fails(std::string_view sql) {
  auto r = parse_one(sql);
  EXPECT_FALSE(r.has_value()) << sql;
  if (r) return {};
  EXPECT_EQ(r.error().code, Code::SyntaxError) << sql;
  return r.error();
}

// literals

TEST(ParserLiterals, Basic) {
  auto e = first_expr("select 42");
  ASSERT_EQ(e->kind, ExprKind::Literal);
  EXPECT_EQ(std::get<std::int64_t>(e->literal), 42);
  e = first_expr("select 1.5");
  EXPECT_DOUBLE_EQ(std::get<double>(e->literal), 1.5);
  e = first_expr("select 'it''s'");
  EXPECT_EQ(std::get<std::string>(e->literal), "it's");
  e = first_expr("select TRUE");
  EXPECT_EQ(std::get<bool>(e->literal), true);
  e = first_expr("select false");
  EXPECT_EQ(std::get<bool>(e->literal), false);
  e = first_expr("select NuLl");
  EXPECT_TRUE(is_null(e->literal));
}

TEST(ParserLiterals, IntegerOverflowIsDouble) {
  auto e = first_expr("select 9223372036854775808");
  ASSERT_TRUE(std::holds_alternative<double>(e->literal));
  EXPECT_DOUBLE_EQ(std::get<double>(e->literal), 9223372036854775808.0);
  EXPECT_EQ(ex("9223372036854775807"), "9223372036854775807");
}

TEST(ParserLiterals, Date) {
  auto e = first_expr("select DATE '2024-02-29'");
  ASSERT_TRUE(std::holds_alternative<Date>(e->literal));
  EXPECT_EQ(format_date(std::get<Date>(e->literal).days), "2024-02-29");
  EXPECT_EQ(ex("date '1970-01-01'"), "DATE '1970-01-01'");
}

TEST(ParserLiterals, InvalidDateIsSyntaxError) {
  auto e = fails("select date '2023-02-29'");
  EXPECT_EQ(e.message, "syntax error at or near \"'2023-02-29'\"");
  EXPECT_EQ(e.hint, "line 1, column 13");
  fails("select date 'garbage'");
}

TEST(ParserLiterals, DateAsColumnName) {
  auto e = first_expr("select date");
  ASSERT_EQ(e->kind, ExprKind::ColumnRef);
  EXPECT_EQ(e->name, "date");
  EXPECT_EQ(ex("t.date"), "t.date");
}

TEST(ParserLiterals, DoublePrinting) {
  EXPECT_EQ(ex("1.5"), "1.5");
  EXPECT_EQ(ex("100.0"), "100.0");
  EXPECT_EQ(ex("1e3"), "1000.0");
  EXPECT_EQ(ex("0.1"), "0.1");
  EXPECT_EQ(ex("1e300"), "1e+300");
  // Doubles stay doubles after printing and re-parsing.
  auto e = first_expr("select " + ex("1e300"));
  EXPECT_DOUBLE_EQ(std::get<double>(e->literal), 1e300);
  e = first_expr("select " + ex("2.0"));
  EXPECT_TRUE(std::holds_alternative<double>(e->literal));
}

TEST(ParserLiterals, StringPrinting) {
  EXPECT_EQ(ex("'it''s'"), "'it''s'");
  EXPECT_EQ(ex("''"), "''");
}

// identifiers

TEST(ParserIdent, LowerCasedUnlessQuoted) {
  auto e = first_expr("select FooBar");
  EXPECT_EQ(e->name, "foobar");
  e = first_expr("select \"FooBar\"");
  EXPECT_EQ(e->name, "FooBar");
  EXPECT_EQ(ex("\"FooBar\""), "\"FooBar\"");
  EXPECT_EQ(ex("\"a\"\"b\""), "\"a\"\"b\"");
  EXPECT_EQ(ex("\"has space\""), "\"has space\"");
  EXPECT_EQ(ex("\"foo\""), "foo");
}

TEST(ParserIdent, QuotedReservedWordStaysQuoted) {
  EXPECT_EQ(ex("\"select\""), "\"select\"");
  EXPECT_EQ(canon("select \"from\" from \"order\""), "SELECT \"from\" FROM \"order\"");
}

TEST(ParserIdent, QualifiedColumn) {
  auto e = first_expr("select T.Col from t");
  EXPECT_EQ(e->kind, ExprKind::ColumnRef);
  EXPECT_EQ(e->table, "t");
  EXPECT_EQ(e->name, "col");
  EXPECT_EQ(e->pos.offset, 7u);
}

TEST(ParserIdent, ReservedWordAsColumnIsError) {
  fails("select from from t");
  fails("select where");
}

// expressions: precedence

TEST(ParserPrecedence, ArithmeticAndMul) {
  EXPECT_EQ(ex("1 + 2 * 3"), "(1 + (2 * 3))");
  EXPECT_EQ(ex("(1 + 2) * 3"), "((1 + 2) * 3)");
  EXPECT_EQ(ex("1 - 2 - 3"), "((1 - 2) - 3)");
  EXPECT_EQ(ex("8 / 4 / 2"), "((8 / 4) / 2)");
  EXPECT_EQ(ex("7 % 3 * 2"), "((7 % 3) * 2)");
}

TEST(ParserPrecedence, ConcatBelowAdditive) {
  EXPECT_EQ(ex("a || b + c"), "(a || (b + c))");
  EXPECT_EQ(ex("a + b || c"), "((a + b) || c)");
  EXPECT_EQ(ex("a || b = c"), "((a || b) = c)");
}

TEST(ParserPrecedence, UnaryMinus) {
  EXPECT_EQ(ex("-a * b"), "((-a) * b)");
  EXPECT_EQ(ex("- a + b"), "((-a) + b)");
  EXPECT_EQ(ex("-a::int"), "(-CAST(a AS INT64))");
  EXPECT_EQ(ex("1 --2\n+ 3"), "(1 + 3)");  // `--` starts a comment
  EXPECT_EQ(ex("- -1"), "(-(-1))");
  EXPECT_EQ(ex("1 - -1"), "(1 - (-1))");
  EXPECT_EQ(ex("+5"), "5");
}

TEST(ParserPrecedence, CastBindsTightest) {
  EXPECT_EQ(ex("a + b::float"), "(a + CAST(b AS FLOAT64))");
  EXPECT_EQ(ex("a::int::text"), "CAST(CAST(a AS INT64) AS STRING)");
  EXPECT_EQ(ex("(a + b)::float"), "CAST((a + b) AS FLOAT64)");
  EXPECT_EQ(ex("'1'::bigint"), "CAST('1' AS INT64)");
}

TEST(ParserPrecedence, ComparisonVsArithmetic) {
  EXPECT_EQ(ex("a + 1 < b * 2"), "((a + 1) < (b * 2))");
  EXPECT_EQ(ex("a != b"), "(a <> b)");
  EXPECT_EQ(ex("a <> b"), "(a <> b)");
}

TEST(ParserPrecedence, NotAndOr) {
  EXPECT_EQ(ex("a OR b AND NOT c = 1 + 2 * 3"), "(a OR (b AND (NOT (c = (1 + (2 * 3))))))");
  EXPECT_EQ(ex("a AND b OR c"), "((a AND b) OR c)");
  EXPECT_EQ(ex("a OR b OR c"), "((a OR b) OR c)");
  EXPECT_EQ(ex("NOT a AND b"), "((NOT a) AND b)");
  EXPECT_EQ(ex("NOT NOT a"), "(NOT (NOT a))");
  EXPECT_EQ(ex("NOT a OR b"), "((NOT a) OR b)");
  EXPECT_EQ(ex("a = 1 AND b = 2"), "((a = 1) AND (b = 2))");
}

TEST(ParserPrecedence, NotWithPredicates) {
  EXPECT_EQ(ex("NOT a IS NULL"), "(NOT (a IS NULL))");
  EXPECT_EQ(ex("NOT a IN (1)"), "(NOT (a IN (1)))");
  EXPECT_EQ(ex("a NOT IN (1)"), "(a NOT IN (1))");
}

TEST(ParserPrecedence, PredicatesInsideAnd) {
  EXPECT_EQ(ex("a BETWEEN 1 AND 2 AND b"), "((a BETWEEN 1 AND 2) AND b)");
  EXPECT_EQ(ex("a BETWEEN 1 + 1 AND 2 * 2"), "(a BETWEEN (1 + 1) AND (2 * 2))");
  EXPECT_EQ(ex("a LIKE 'x' || 'y' AND b"), "((a LIKE ('x' || 'y')) AND b)");
}

// predicates

TEST(ParserPredicates, IsNull) {
  auto e = first_expr("select a is null");
  EXPECT_EQ(e->kind, ExprKind::IsNull);
  EXPECT_FALSE(e->negated);
  e = first_expr("select a IS NOT NULL");
  EXPECT_TRUE(e->negated);
  EXPECT_EQ(to_sql(*e), "(a IS NOT NULL)");
  fails("select a is 5");
  fails("select a is not");
}

TEST(ParserPredicates, InList) {
  auto e = first_expr("select a in (1, 2, 3)");
  EXPECT_EQ(e->kind, ExprKind::InList);
  EXPECT_EQ(e->args.size(), 4u);
  EXPECT_FALSE(e->negated);
  EXPECT_EQ(ex("a not in (1, 'x')"), "(a NOT IN (1, 'x'))");
  fails("select a in ()");
  fails("select a in 1");
  fails("select a in (select 1)");
}

TEST(ParserPredicates, Between) {
  auto e = first_expr("select a between 1 and 2");
  EXPECT_EQ(e->kind, ExprKind::Between);
  EXPECT_EQ(e->args.size(), 3u);
  EXPECT_EQ(ex("a NOT BETWEEN 1 AND 2"), "(a NOT BETWEEN 1 AND 2)");
  fails("select a between 1");
  fails("select a between 1 or 2");
}

TEST(ParserPredicates, Like) {
  auto e = first_expr("select a like 'x%'");
  EXPECT_EQ(e->kind, ExprKind::Like);
  EXPECT_EQ(ex("a not like 'x%'"), "(a NOT LIKE 'x%')");
}

TEST(ParserPredicates, DanglingNotIsError) {
  fails("select a not 1");
  fails("select a not");
}

// functions, CASE, CAST

TEST(ParserFunctions, CountStar) {
  auto e = first_expr("select COUNT(*) from t");
  ASSERT_EQ(e->kind, ExprKind::Function);
  EXPECT_EQ(e->name, "count");
  ASSERT_EQ(e->args.size(), 1u);
  EXPECT_EQ(e->args[0]->kind, ExprKind::Star);
  EXPECT_FALSE(e->distinct);
  EXPECT_EQ(to_sql(*e), "count(*)");
  fails("select sum(*) from t");
}

TEST(ParserFunctions, CountDistinct) {
  auto e = first_expr("select count(distinct x) from t");
  EXPECT_TRUE(e->distinct);
  EXPECT_EQ(e->args.size(), 1u);
  EXPECT_EQ(to_sql(*e), "count(DISTINCT x)");
}

TEST(ParserFunctions, NamesLowerCasedAndNesting) {
  auto e = first_expr("select SUM(Amount * 2), AVG(x) from t");
  EXPECT_EQ(e->name, "sum");
  EXPECT_EQ(ex("Coalesce(a, 0)"), "coalesce(a, 0)");
  EXPECT_EQ(ex("round(avg(x), 2)"), "round(avg(x), 2)");
  EXPECT_EQ(ex("version()"), "version()");
  EXPECT_EQ(ex("left(s, 2)"), "left(s, 2)");
}

TEST(ParserFunctions, UnclosedCall) {
  fails("select count(x");
  fails("select f(1,)");
}

TEST(ParserCase, SearchedForm) {
  auto e = first_expr("select case when a > 1 then 'x' when a < 0 then 'y' else 'z' end");
  EXPECT_EQ(e->kind, ExprKind::Case);
  EXPECT_FALSE(e->case_has_operand);
  EXPECT_TRUE(e->case_has_else);
  EXPECT_EQ(e->args.size(), 5u);
  EXPECT_EQ(to_sql(*e), "CASE WHEN (a > 1) THEN 'x' WHEN (a < 0) THEN 'y' ELSE 'z' END");
}

TEST(ParserCase, SimpleForm) {
  auto e = first_expr("select CASE a WHEN 1 THEN 'one' WHEN 2 THEN 'two' END");
  EXPECT_TRUE(e->case_has_operand);
  EXPECT_FALSE(e->case_has_else);
  EXPECT_EQ(e->args.size(), 5u);
  EXPECT_EQ(to_sql(*e), "CASE a WHEN 1 THEN 'one' WHEN 2 THEN 'two' END");
}

TEST(ParserCase, SimpleWithElseAndNesting) {
  EXPECT_EQ(ex("case a when 1 then case when b then 1 else 2 end else 3 end"),
            "CASE a WHEN 1 THEN CASE WHEN b THEN 1 ELSE 2 END ELSE 3 END");
}

TEST(ParserCase, Errors) {
  fails("select case end");
  fails("select case when a then 1");
  fails("select case when a 1 end");
  fails("select case a else 1 end");
}

TEST(ParserCast, BothForms) {
  auto e = first_expr("select cast(x as double precision)");
  EXPECT_EQ(e->kind, ExprKind::Cast);
  EXPECT_EQ(e->cast_type, DataType::Float64);
  EXPECT_EQ(ex("CAST(x AS text)"), "CAST(x AS STRING)");
  EXPECT_EQ(ex("x::date"), "CAST(x AS DATE)");
  EXPECT_EQ(ex("x::varchar(10)"), "CAST(x AS STRING)");
  EXPECT_EQ(ex("x::numeric(10, 2)"), "CAST(x AS FLOAT64)");
  EXPECT_EQ(ex("cast(x as boolean)"), "CAST(x AS BOOL)");
  EXPECT_EQ(ex("cast(x as integer)"), ex("x::int"));
}

TEST(ParserCast, UnknownTypeIsError) {
  auto e = fails("select x::blob");
  EXPECT_EQ(e.message, "syntax error at or near \"blob\"");
  fails("select cast(x as blob)");
  fails("select cast(x)");
  fails("select x::");
}

// SELECT

TEST(ParserSelect, FromOptional) {
  auto s = sel("select 1, 'a'");
  EXPECT_FALSE(s.from.has_value());
  EXPECT_EQ(s.items.size(), 2u);
  EXPECT_EQ(canon("SELECT version()"), "SELECT version()");
}

TEST(ParserSelect, Full) {
  auto s = sel(
      "SELECT DISTINCT a, sum(b) AS total FROM t x INNER JOIN u ON x.id = u.id "
      "JOIN v AS w ON w.k = u.k WHERE a > 1 GROUP BY a, 2 HAVING sum(b) > 10 "
      "ORDER BY total DESC, a ASC, 1 LIMIT 5");
  EXPECT_TRUE(s.distinct);
  ASSERT_EQ(s.items.size(), 2u);
  EXPECT_EQ(s.items[1].alias, "total");
  ASSERT_TRUE(s.from.has_value());
  EXPECT_EQ(s.from->name, "t");
  EXPECT_EQ(s.from->alias, "x");
  ASSERT_EQ(s.joins.size(), 2u);
  EXPECT_EQ(s.joins[0].table.name, "u");
  EXPECT_EQ(s.joins[0].table.alias, "");
  EXPECT_EQ(s.joins[1].table.alias, "w");
  EXPECT_TRUE(s.where);
  EXPECT_EQ(s.group_by.size(), 2u);
  EXPECT_TRUE(s.having);
  ASSERT_EQ(s.order_by.size(), 3u);
  EXPECT_TRUE(s.order_by[0].desc);
  EXPECT_FALSE(s.order_by[1].desc);
  EXPECT_EQ(s.order_by[2].expr->kind, ExprKind::Literal);
  EXPECT_EQ(s.limit, 5);
  EXPECT_EQ(to_sql(Statement{std::move(s)}),
            "SELECT DISTINCT a, sum(b) AS total FROM t AS x JOIN u ON (x.id = u.id) "
            "JOIN v AS w ON (w.k = u.k) WHERE (a > 1) GROUP BY a, 2 HAVING (sum(b) > 10) "
            "ORDER BY total DESC, a, 1 LIMIT 5");
}

TEST(ParserSelect, Aliases) {
  auto s = sel("select a x, b as y, c \"Z\" from t");
  EXPECT_EQ(s.items[0].alias, "x");
  EXPECT_EQ(s.items[1].alias, "y");
  EXPECT_EQ(s.items[2].alias, "Z");
  EXPECT_EQ(canon("select a x from t y"), "SELECT a AS x FROM t AS y");
  EXPECT_EQ(canon("select a as x from t as y"), "SELECT a AS x FROM t AS y");
}

TEST(ParserSelect, Star) {
  auto s = sel("select *, t.*, count(*) from t");
  ASSERT_EQ(s.items.size(), 3u);
  EXPECT_EQ(s.items[0].expr->kind, ExprKind::Star);
  EXPECT_EQ(s.items[0].expr->table, "");
  EXPECT_EQ(s.items[1].expr->kind, ExprKind::Star);
  EXPECT_EQ(s.items[1].expr->table, "t");
  EXPECT_EQ(canon("select T.* from t"), "SELECT t.* FROM t");
}

TEST(ParserSelect, StarMultiplicationNotConfused) {
  EXPECT_EQ(canon("select a*b, 2*3 from t"), "SELECT (a * b), (2 * 3) FROM t");
}

TEST(ParserSelect, InnerJoinKeywordOptional) {
  EXPECT_EQ(canon("select 1 from a inner join b on a.x = b.x"),
            canon("select 1 from a join b on a.x = b.x"));
}

TEST(ParserSelect, LimitMustBeInteger) {
  fails("select 1 from t limit 'a'");
  fails("select 1 from t limit 1.5");
  fails("select 1 from t limit -1");
  fails("select 1 from t limit");
  EXPECT_EQ(sel("select 1 limit 0").limit, 0);
}

TEST(ParserSelect, ClauseOrderEnforced) {
  fails("select 1 from t where a group by b where c");
  fails("select 1 from t order by a where b");
  fails("select 1 from t limit 1 order by a");
}

TEST(ParserSelect, UnsupportedConstructsRejected) {
  fails("select 1 from a left join b on a.x = b.x");
  fails("select 1 from a, b");
  fails("select 1 from t offset 5");
  fails("select 1 union select 2");
  fails("select");
  fails("select from t");
  fails("select 1 from");
  fails("select 1 from t join u");
  fails("select 1 from t group a");
}

TEST(ParserSelect, QuotedAliasAndTable) {
  EXPECT_EQ(canon("select a from \"My Table\" \"T 1\""), "SELECT a FROM \"My Table\" AS \"T 1\"");
}

// other statements

TEST(ParserOther, ExplainPrivacy) {
  auto r = parse_one("explain privacy select count(*) from t");
  ASSERT_TRUE(r);
  ASSERT_TRUE(std::holds_alternative<ExplainPrivacyStmt>(*r));
  EXPECT_EQ(to_sql(*r), "EXPLAIN PRIVACY SELECT count(*) FROM t");
  fails("explain select 1");
  fails("explain privacy");
  fails("explain privacy set x = 1");
}

TEST(ParserOther, Set) {
  auto r = parse_one("SET laplace.epsilon = 0.5");
  ASSERT_TRUE(r);
  auto& s = std::get<SetStmt>(*r);
  EXPECT_EQ(s.name, "laplace.epsilon");
  EXPECT_EQ(s.value, "0.5");
  EXPECT_EQ(canon("set Laplace.Approval to Auto"), "SET laplace.approval = 'auto'");
  EXPECT_EQ(canon("set x = 'a''b'"), "SET x = 'a''b'");
  EXPECT_EQ(canon("set x = 12"), "SET x = '12'");
  EXPECT_EQ(canon("set x = -3"), "SET x = '-3'");
  EXPECT_EQ(canon("set x = default"), "SET x = DEFAULT");
  EXPECT_EQ(std::get<SetStmt>(*parse_one("set x to default")).value, "default");
  EXPECT_EQ(canon("set x = ISO, MDY"), "SET x = 'iso, mdy'");
}

TEST(ParserOther, SetSessionLocal) {
  EXPECT_EQ(canon("SET SESSION laplace.epsilon = 1"), "SET laplace.epsilon = '1'");
  EXPECT_EQ(canon("set local a.b TO 'x'"), "SET a.b = 'x'");
  // `session` as a plain variable name is still accepted.
  EXPECT_EQ(canon("set session = 1"), "SET session = '1'");
}

TEST(ParserOther, SetErrors) {
  fails("set");
  fails("set x");
  fails("set x =");
  fails("set x 5");
  fails("set x = (1)");
  fails("set x = 1 2");
}

TEST(ParserOther, Show) {
  auto r = parse_one("show laplace.epsilon");
  ASSERT_TRUE(r);
  EXPECT_EQ(std::get<ShowStmt>(*r).name, "laplace.epsilon");
  EXPECT_EQ(std::get<ShowStmt>(*parse_one("SHOW ALL")).name, "all");
  EXPECT_EQ(canon("show all"), "SHOW ALL");
  EXPECT_EQ(canon("SHOW Server_Version"), "SHOW server_version");
  fails("show");
}

TEST(ParserOther, Transactions) {
  auto kind = [](std::string_view s) {
    auto r = parse_one(s);
    EXPECT_TRUE(r) << s;
    return std::get<TxnStmt>(*r).kind;
  };
  EXPECT_EQ(kind("BEGIN"), TxnKind::Begin);
  EXPECT_EQ(kind("begin transaction"), TxnKind::Begin);
  EXPECT_EQ(kind("begin work"), TxnKind::Begin);
  EXPECT_EQ(kind("START TRANSACTION"), TxnKind::Begin);
  EXPECT_EQ(kind("COMMIT"), TxnKind::Commit);
  EXPECT_EQ(kind("end"), TxnKind::Commit);
  EXPECT_EQ(kind("end transaction"), TxnKind::Commit);
  EXPECT_EQ(kind("ROLLBACK"), TxnKind::Rollback);
  EXPECT_EQ(kind("rollback work"), TxnKind::Rollback);
  EXPECT_EQ(canon("start transaction"), "BEGIN");
  EXPECT_EQ(canon("end"), "COMMIT");
  fails("start");
  fails("commit now");
}

TEST(ParserOther, WriteStatements) {
  for (const char* kw : {"INSERT", "UPDATE", "DELETE", "CREATE", "DROP", "ALTER", "TRUNCATE",
                         "COPY", "GRANT", "REVOKE"}) {
    std::string lower;
    for (const char* p = kw; *p; ++p) lower += static_cast<char>(*p + 32);
    auto r = parse_one(lower + " into t values (1, 'a;b')");
    ASSERT_TRUE(r) << kw;
    EXPECT_EQ(std::get<WriteStmt>(*r).keyword, kw);
    EXPECT_EQ(to_sql(*r), kw);
  }
}

TEST(ParserOther, WriteStopsAtSemicolon) {
  auto r = parse("insert into t values (1); select 1; drop table t");
  ASSERT_TRUE(r);
  ASSERT_EQ(r->size(), 3u);
  EXPECT_TRUE(std::holds_alternative<WriteStmt>((*r)[0]));
  EXPECT_TRUE(std::holds_alternative<SelectStmt>((*r)[1]));
  EXPECT_TRUE(std::holds_alternative<WriteStmt>((*r)[2]));
}

TEST(ParserOther, WriteWithLexError) {
  auto e = fails("insert into t values ('abc");
  EXPECT_EQ(e.message, "syntax error at or near \"'abc\"");
}

// multiple statements

TEST(ParserMulti, Statements) {
  auto r = parse("select 1; ;; select 2;\n begin ; commit");
  ASSERT_TRUE(r);
  EXPECT_EQ(r->size(), 4u);
}

TEST(ParserMulti, EmptyInput) {
  auto r = parse("");
  ASSERT_TRUE(r);
  EXPECT_TRUE(r->empty());
  r = parse("  ; -- nothing\n ;");
  ASSERT_TRUE(r);
  EXPECT_TRUE(r->empty());
}

TEST(ParserMulti, ParseOne) {
  EXPECT_TRUE(parse_one("select 1;"));
  EXPECT_TRUE(parse_one("select 1;;"));
  auto e = fails("select 1; select 2");
  EXPECT_EQ(e.message, "syntax error at or near \"select\"");
  EXPECT_EQ(e.hint, "line 1, column 11");
  e = fails("");
  EXPECT_EQ(e.message, "syntax error at end of input");
  fails(";");
  fails("-- just a comment");
}

TEST(ParserMulti, ErrorInSecondStatement) {
  auto r = parse("select 1; select from");
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error().message, "syntax error at or near \"from\"");
  EXPECT_EQ(r.error().hint, "line 1, column 18");
}

// error messages

TEST(ParserErrors, MessageAndHint) {
  auto e = fails("SELEC 1");
  EXPECT_EQ(e.message, "syntax error at or near \"SELEC\"");  // original spelling
  EXPECT_EQ(e.hint, "line 1, column 1");
  e = fails("select 1 from t where");
  EXPECT_EQ(e.message, "syntax error at end of input");
  EXPECT_EQ(e.hint, "line 1, column 22");
  e = fails("select 1 +");
  EXPECT_EQ(e.message, "syntax error at end of input");
  e = fails("select (1");
  EXPECT_EQ(e.message, "syntax error at end of input");
  e = fails("select 1 from t where a = = 2");
  EXPECT_EQ(e.message, "syntax error at or near \"=\"");
  EXPECT_EQ(e.hint, "line 1, column 27");
}

TEST(ParserErrors, MultiLineHint) {
  auto e = fails("select a,\n  b\nfrom t\nwhere a ==  1");
  EXPECT_EQ(e.message, "syntax error at or near \"=\"");
  EXPECT_EQ(e.hint, "line 4, column 10");
  e = fails("select 1\n\n   frm t");
  EXPECT_EQ(e.message, "syntax error at or near \"t\"");  // `frm` parses as an alias
  EXPECT_EQ(e.hint, "line 3, column 8");
}

TEST(ParserErrors, ColumnCountsBytes) {
  auto e = fails("select '\xC3\xA9\xC3\xA9' x y");  // two 2-byte characters
  EXPECT_EQ(e.message, "syntax error at or near \"y\"");
  EXPECT_EQ(e.hint, "line 1, column 17");
}

TEST(ParserErrors, LexicalErrors) {
  auto e = fails("select 1 @ 2");
  EXPECT_EQ(e.message, "syntax error at or near \"@\"");
  EXPECT_EQ(e.hint, "line 1, column 10");
  e = fails("select 'abc");
  EXPECT_EQ(e.message, "syntax error at or near \"'abc\"");
  e = fails("select 1 /* open");
  EXPECT_EQ(e.message, "syntax error at or near \"/* open\"");
  fails("select \"\"");
  fails("select 1e999");
}

TEST(ParserErrors, ErrorsAfterComments) {
  auto e = fails("select 1 -- c\n from /* c */ t where");
  EXPECT_EQ(e.message, "syntax error at end of input");
  EXPECT_EQ(e.hint, "line 2, column 22");
}

TEST(ParserErrors, TrailingGarbage) {
  auto e = fails("select 1 2");
  EXPECT_EQ(e.message, "syntax error at or near \"2\"");
  fails("select 1 from t )");
  fails("select 1 from t where a = 1 b");
  fails("select (1))");
  fails("select 1,");
  fails("select ,1");
  fails("()");
  fails("42");
}

TEST(ParserErrors, DeepNestingIsRejectedNotCrashed) {
  std::string s = "select ";
  s.append(5000, '(');
  s += "1";
  s.append(5000, ')');
  auto e = fails(s);
  EXPECT_EQ(e.code, Code::SyntaxError);
  std::string chain = "select 1";
  for (int i = 0; i < 5000; ++i) chain += " + 1";
  fails(chain);
  std::string nots = "select ";
  for (int i = 0; i < 5000; ++i) nots += "not ";
  fails(nots + "a");
  // Reasonable depth still works.
  std::string ok = "select ";
  ok.append(100, '(');
  ok += "1";
  ok.append(100, ')');
  EXPECT_EQ(canon(ok), "SELECT 1");
}

// canonical form

TEST(ParserCanonical, WhitespaceCaseCommentsParens) {
  const std::string want =
      "SELECT a, count(*) AS n FROM t WHERE ((a > 1) AND (b = 'x')) GROUP BY a ORDER BY n DESC "
      "LIMIT 3";
  EXPECT_EQ(canon("select a,count(*) as n from t where a>1 and b='x' group by a order by n desc "
                  "limit 3"),
            want);
  EXPECT_EQ(canon("  SELECT\n\ta ,\n COUNT( * )  N\nFROM T -- table\nWHERE (a > (1)) AND "
                  "((b) = 'x') /* c */ GROUP\nBY a ORDER BY n DESC LIMIT 3 ;"),
            want);
  EXPECT_EQ(canon("SeLeCt A, CoUnT(*) aS N fRoM t WhErE ((((a>1)))) aNd (b='x') GrOuP bY a "
                  "OrDeR By n DeSc LiMiT 3"),
            want);
}

TEST(ParserCanonical, RedundantParenthesesVanish) {
  EXPECT_EQ(ex("((a))"), "a");
  EXPECT_EQ(ex("(a + b) + c"), ex("a + b + c"));
  EXPECT_EQ(ex("a + (b * c)"), ex("a + b * c"));
  EXPECT_NE(ex("a - (b - c)"), ex("a - b - c"));  // meaningful parentheses survive
  EXPECT_NE(ex("(a OR b) AND c"), ex("a OR b AND c"));
}

TEST(ParserCanonical, AscIsDefault) {
  EXPECT_EQ(canon("select a from t order by a asc"), canon("select a from t order by a"));
}

TEST(ParserCanonical, DifferentQueriesDiffer) {
  EXPECT_NE(canon("select a from t"), canon("select b from t"));
  EXPECT_NE(canon("select a from t where x = 1"), canon("select a from t where x = 2"));
  EXPECT_NE(canon("select \"A\" from t"), canon("select a from t"));
  EXPECT_NE(canon("select 1"), canon("select 1.0"));
  EXPECT_NE(canon("select '1'"), canon("select 1"));
}

TEST(ParserCanonical, ToSqlOfExpr) {
  auto e = first_expr("select a + 1");
  EXPECT_EQ(to_sql(*e), "(a + 1)");
}

// round trip

TEST(ParserRoundTrip, Fixpoint) {
  const char* queries[] = {
      "select 1",
      "select 1 + 2 * 3 - 4 / 5 % 6",
      "select 'it''s', \"Quoted Col\", \"a\"\"b\"",
      "select a, b from t",
      "select * from t",
      "select t.*, u.x from t join u on t.id = u.id",
      "select distinct a from t",
      "select count(*), count(distinct a), sum(b), avg(c) from t",
      "select a as x, b y from t as tt",
      "select a from t where a > 1 and b < 2 or c = 3",
      "select a from t where not (a = 1 or b = 2) and c is null",
      "select a from t where a is not null and b in (1, 2, 3) and c not in ('x')",
      "select a from t where a between 1 and 10 and b not between 2 and 3",
      "select a from t where s like 'a%' or s not like '%b'",
      "select a || 'x' || b from t",
      "select -a, - -a, -(a + b), a - -1 from t",
      "select a::int, cast(b as text), c::date, d::float::bool from t",
      "select case when a > 1 then 'big' when a < 0 then 'neg' else 'small' end from t",
      "select case a when 1 then 'one' when 2 then 'two' end from t",
      "select case when a then case b when 1 then 2 end end from t",
      "select date '2024-01-31', date '1969-12-31' from t",
      "select 1.5, 0.1, 1e300, 1e-7, 100.0, 9223372036854775808 from t",
      "select 9223372036854775807",
      "select a from t group by a having count(*) > 5",
      "select a, b from t group by a, b order by a desc, b asc, 1",
      "select a from t limit 10",
      "select a from t where x = 1 group by a having sum(y) > 1 order by a limit 5",
      "select a from x join y on x.i = y.i inner join z on z.j = y.j where x.k > 0",
      "select \"select\", \"from\" from \"order\" as \"group\"",
      "select version()",
      "select coalesce(a, 0) + round(avg(b), 2) from t",
      "select left(s, 2), right(s, 1) from t",
      "select a from t where (a + b) * c > d / (e - f)",
      "select a from t where a = 'x' and (b = 'y' or c = 'z')",
      "select ((a)) from t",
      "explain privacy select count(*) from t where a > 1",
      "set laplace.epsilon = 0.5",
      "set session laplace.approval to auto",
      "set x = default",
      "set x = 'it''s'",
      "show all",
      "show laplace.epsilon",
      "begin", "start transaction", "commit", "end", "rollback",
      "insert into t values (1)",
      "drop table t",
      "select a from t where a is null is not null",
      "select a < b = c from t",
      "select not not a, not a is null from t",
      "select \"caf\xC3\xA9\" from t",
      "select 1 where true and false",
  };
  int n = 0;
  for (const char* q : queries) {
    auto first = parse_one(q);
    ASSERT_TRUE(first) << q << " -> " << first.error().message;
    const std::string c1 = to_sql(*first);
    auto second = parse_one(c1);
    ASSERT_TRUE(second) << c1 << " -> " << second.error().message;
    EXPECT_EQ(to_sql(*second), c1) << "original: " << q;
    ++n;
  }
  EXPECT_GE(n, 40);
}

TEST(ParserRoundTrip, CanonicalTextOfComplexQuery) {
  EXPECT_EQ(canon("select a+b*2 x from t where not a=1 and b is not null"),
            "SELECT (a + (b * 2)) AS x FROM t WHERE ((NOT (a = 1)) AND (b IS NOT NULL))");
}

TEST(ParserRoundTrip, AstSurvivesRoundTrip) {
  auto s1 = sel("select a, sum(b) from t where c in (1,2) group by a order by 2 desc limit 4");
  auto s2 = sel(to_sql(Statement{sel("select a, sum(b) from t where c in (1,2) group by a "
                                     "order by 2 desc limit 4")}));
  EXPECT_EQ(to_sql(Statement{std::move(s1)}), to_sql(Statement{std::move(s2)}));
}

}  // namespace
}  // namespace ldb::sql
