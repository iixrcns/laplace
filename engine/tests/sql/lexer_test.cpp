#include "sql/lexer.h"

#include <gtest/gtest.h>

namespace ldb::sql {
namespace {

std::vector<Token> lex(std::string_view s) { return tokenize(s); }

TEST(Lexer, EmptyInputIsJustEnd) {
  auto t = lex("");
  ASSERT_EQ(t.size(), 1u);
  EXPECT_EQ(t[0].kind, Tok::End);
  t = lex("  \n\t -- only a comment");
  ASSERT_EQ(t.size(), 1u);
  EXPECT_EQ(t[0].kind, Tok::End);
}

TEST(Lexer, KeywordsAndIdentifiersAreLowerCased) {
  auto t = lex("SeLeCt Foo_Bar1 x$");
  ASSERT_EQ(t.size(), 4u);
  EXPECT_EQ(t[0].kind, Tok::Word);
  EXPECT_EQ(t[0].text, "select");
  EXPECT_EQ(t[1].text, "foo_bar1");
  EXPECT_EQ(t[2].text, "x$");
}

TEST(Lexer, QuotedIdentifierKeepsCaseAndEscapes) {
  auto t = lex(R"("MyCol" "a""b" "select")");
  ASSERT_EQ(t.size(), 4u);
  EXPECT_EQ(t[0].kind, Tok::QuotedIdent);
  EXPECT_EQ(t[0].text, "MyCol");
  EXPECT_EQ(t[1].text, "a\"b");
  EXPECT_EQ(t[2].kind, Tok::QuotedIdent);
  EXPECT_EQ(t[2].text, "select");
}

TEST(Lexer, StringsWithEscapes) {
  auto t = lex("'it''s' '' 'a\nb'");
  ASSERT_EQ(t.size(), 4u);
  EXPECT_EQ(t[0].kind, Tok::String);
  EXPECT_EQ(t[0].text, "it's");
  EXPECT_EQ(t[1].text, "");
  EXPECT_EQ(t[2].text, "a\nb");
}

TEST(Lexer, Integers) {
  auto t = lex("0 42 9223372036854775807");
  EXPECT_EQ(t[0].kind, Tok::Int);
  EXPECT_EQ(t[0].ival, 0);
  EXPECT_EQ(t[1].ival, 42);
  EXPECT_EQ(t[2].kind, Tok::Int);
  EXPECT_EQ(t[2].ival, INT64_MAX);
}

TEST(Lexer, IntegerOverflowBecomesDouble) {
  auto t = lex("9223372036854775808 123456789012345678901234567890");
  EXPECT_EQ(t[0].kind, Tok::Float);
  EXPECT_DOUBLE_EQ(t[0].dval, 9223372036854775808.0);
  EXPECT_EQ(t[1].kind, Tok::Float);
  EXPECT_DOUBLE_EQ(t[1].dval, 1.2345678901234568e29);
}

TEST(Lexer, DecimalsAndExponents) {
  auto t = lex("1.5 .25 3. 1e3 2E-2 1.5e+2");
  const double want[] = {1.5, 0.25, 3.0, 1000.0, 0.02, 150.0};
  for (int i = 0; i < 6; ++i) {
    EXPECT_EQ(t[i].kind, Tok::Float) << i;
    EXPECT_DOUBLE_EQ(t[i].dval, want[i]) << i;
  }
}

TEST(Lexer, ExponentWithoutDigitsIsNotConsumed) {
  auto t = lex("1e");
  ASSERT_EQ(t.size(), 3u);
  EXPECT_EQ(t[0].kind, Tok::Int);
  EXPECT_EQ(t[1].kind, Tok::Word);
  EXPECT_EQ(t[1].text, "e");
}

TEST(Lexer, HugeExponentIsInvalid) {
  auto t = lex("1e999");
  EXPECT_EQ(t[0].kind, Tok::Invalid);
}

TEST(Lexer, Operators) {
  auto t = lex("= <> != < <= > >= + - * / % || :: ( ) , . ;");
  const char* want[] = {"=", "<>", "!=", "<", "<=", ">", ">=", "+", "-", "*",
                        "/", "%",  "||", "::", "(", ")", ",",  ".", ";"};
  ASSERT_EQ(t.size(), 20u);
  for (int i = 0; i < 19; ++i) {
    EXPECT_EQ(t[i].kind, Tok::Punct) << i;
    EXPECT_EQ(t[i].text, want[i]) << i;
  }
}

TEST(Lexer, OperatorsWithoutSpaces) {
  auto t = lex("a<=b||c::int");
  ASSERT_EQ(t.size(), 8u);
  EXPECT_EQ(t[1].text, "<=");
  EXPECT_EQ(t[3].text, "||");
  EXPECT_EQ(t[5].text, "::");
}

TEST(Lexer, Comments) {
  auto t = lex("a -- x y z\n b /* multi\nline */ c /**/ d");
  ASSERT_EQ(t.size(), 5u);
  EXPECT_EQ(t[0].text, "a");
  EXPECT_EQ(t[1].text, "b");
  EXPECT_EQ(t[2].text, "c");
  EXPECT_EQ(t[3].text, "d");
}

TEST(Lexer, MinusMinusInsideStringIsNotComment) {
  auto t = lex("'a -- b'");
  EXPECT_EQ(t[0].kind, Tok::String);
  EXPECT_EQ(t[0].text, "a -- b");
}

TEST(Lexer, OffsetsAndLengths) {
  auto t = lex("ab  'xy' 12");
  EXPECT_EQ(t[0].offset, 0u);
  EXPECT_EQ(t[0].length, 2u);
  EXPECT_EQ(t[1].offset, 4u);
  EXPECT_EQ(t[1].length, 4u);
  EXPECT_EQ(t[2].offset, 9u);
  EXPECT_EQ(t[3].kind, Tok::End);
  EXPECT_EQ(t[3].offset, 11u);
}

TEST(Lexer, InvalidTokens) {
  for (const char* bad : {"@", "'abc", "\"abc", "/* x", "\"\"", "!", "|", "#"}) {
    auto t = lex(std::string("select ") + bad);
    ASSERT_GE(t.size(), 3u) << bad;
    EXPECT_EQ(t[1].kind, Tok::Invalid) << bad;
    EXPECT_EQ(t.back().kind, Tok::End) << bad;
    EXPECT_EQ(t[1].offset, 7u) << bad;
  }
}

TEST(Lexer, UnterminatedStringSpansRestOfInput) {
  auto t = lex("x 'abc def");
  EXPECT_EQ(t[1].kind, Tok::Invalid);
  EXPECT_EQ(t[1].length, 8u);
}

TEST(Lexer, NonAsciiIdentifierBytes) {
  auto t = lex("caf\xC3\xA9");
  ASSERT_EQ(t.size(), 2u);
  EXPECT_EQ(t[0].kind, Tok::Word);
  EXPECT_EQ(t[0].text, "caf\xC3\xA9");
}

TEST(Lexer, LineCol) {
  const std::string_view s = "ab\ncd\n\nef";
  auto a = line_col(s, 0);
  EXPECT_EQ(a.line, 1u);
  EXPECT_EQ(a.column, 1u);
  auto b = line_col(s, 4);
  EXPECT_EQ(b.line, 2u);
  EXPECT_EQ(b.column, 2u);
  auto c = line_col(s, 7);
  EXPECT_EQ(c.line, 4u);
  EXPECT_EQ(c.column, 1u);
  auto d = line_col(s, 100);  // clamped to end
  EXPECT_EQ(d.line, 4u);
  EXPECT_EQ(d.column, 3u);
}

TEST(Lexer, ReservedWords) {
  EXPECT_TRUE(is_reserved_word("select"));
  EXPECT_TRUE(is_reserved_word("and"));
  EXPECT_FALSE(is_reserved_word("count"));
  EXPECT_FALSE(is_reserved_word("date"));
}

}  // namespace
}  // namespace ldb::sql
