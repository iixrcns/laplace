#include "sql/lexer.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>

namespace ldb::sql {
namespace {

bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_word_start(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
         static_cast<unsigned char>(c) >= 0x80;
}
bool is_word_char(char c) { return is_word_start(c) || is_digit(c) || c == '$'; }
bool is_space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}
char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

constexpr auto kReserved = std::to_array<std::string_view>({
    "all",   "as",     "asc",   "between", "by",     "case",   "cast",  "cross", "desc",
    "distinct", "else", "end",  "except",  "false",  "from",   "full",  "group", "having",
    "in",    "inner",  "intersect", "is",  "join",   "left",   "like",  "limit", "not",
    "null",  "offset", "on",    "or",      "order",  "outer",  "right", "select", "then",
    "true",  "union",  "when",  "where",   "and"});

}  // namespace

bool is_reserved_word(std::string_view w) {
  return std::ranges::find(kReserved, w) != kReserved.end();
}

LineCol line_col(std::string_view sql, std::uint32_t offset) {
  LineCol lc;
  std::uint32_t last_nl = 0;
  bool seen = false;
  offset = std::min<std::uint32_t>(offset, static_cast<std::uint32_t>(sql.size()));
  for (std::uint32_t i = 0; i < offset; ++i) {
    if (sql[i] == '\n') {
      ++lc.line;
      last_nl = i + 1;
      seen = true;
    }
  }
  lc.column = offset - (seen ? last_nl : 0) + 1;
  return lc;
}

std::vector<Token> tokenize(std::string_view s) {
  std::vector<Token> out;
  const std::size_t n = s.size();
  std::size_t i = 0;

  auto push = [&](Tok k, std::string text, std::size_t start, std::size_t end) -> Token& {
    Token t;
    t.kind = k;
    t.text = std::move(text);
    t.offset = static_cast<std::uint32_t>(start);
    t.length = static_cast<std::uint32_t>(end - start);
    out.push_back(std::move(t));
    return out.back();
  };
  auto finish_invalid = [&](std::size_t start, std::size_t end) {
    push(Tok::Invalid, {}, start, end);
    push(Tok::End, {}, n, n);
    return std::move(out);
  };

  while (true) {
    // Whitespace and comments.
    while (i < n) {
      if (is_space(s[i])) {
        ++i;
      } else if (s[i] == '-' && i + 1 < n && s[i + 1] == '-') {
        while (i < n && s[i] != '\n') ++i;
      } else if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
        const auto close = s.find("*/", i + 2);
        if (close == std::string_view::npos) return finish_invalid(i, n);
        i = close + 2;
      } else {
        break;
      }
    }
    if (i >= n) break;

    const std::size_t start = i;
    const char c = s[i];

    if (is_word_start(c)) {
      while (i < n && is_word_char(s[i])) ++i;
      std::string w(s.substr(start, i - start));
      std::ranges::transform(w, w.begin(), lower);
      push(Tok::Word, std::move(w), start, i);
    } else if (c == '"') {
      std::string v;
      ++i;
      bool closed = false;
      while (i < n) {
        if (s[i] == '"') {
          if (i + 1 < n && s[i + 1] == '"') {
            v += '"';
            i += 2;
            continue;
          }
          ++i;
          closed = true;
          break;
        }
        v += s[i++];
      }
      if (!closed || v.empty()) return finish_invalid(start, i);
      push(Tok::QuotedIdent, std::move(v), start, i);
    } else if (c == '\'') {
      std::string v;
      ++i;
      bool closed = false;
      while (i < n) {
        if (s[i] == '\'') {
          if (i + 1 < n && s[i + 1] == '\'') {
            v += '\'';
            i += 2;
            continue;
          }
          ++i;
          closed = true;
          break;
        }
        v += s[i++];
      }
      if (!closed) return finish_invalid(start, i);
      push(Tok::String, std::move(v), start, i);
    } else if (is_digit(c) || (c == '.' && i + 1 < n && is_digit(s[i + 1]))) {
      bool is_float = false;
      while (i < n && is_digit(s[i])) ++i;
      if (i < n && s[i] == '.') {
        is_float = true;
        ++i;
        while (i < n && is_digit(s[i])) ++i;
      }
      if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        std::size_t j = i + 1;
        if (j < n && (s[j] == '+' || s[j] == '-')) ++j;
        if (j < n && is_digit(s[j])) {
          while (j < n && is_digit(s[j])) ++j;
          i = j;
          is_float = true;
        }
      }
      const char* b = s.data() + start;
      const char* e = s.data() + i;
      if (!is_float) {
        std::int64_t v = 0;
        auto [p, ec] = std::from_chars(b, e, v);
        if (ec == std::errc{}) {
          push(Tok::Int, {}, start, i).ival = v;
          continue;
        }
      }
      double d = 0;
      auto [p, ec] = std::from_chars(b, e, d);
      if (ec != std::errc{} || p != e || !std::isfinite(d)) return finish_invalid(start, i);
      push(Tok::Float, {}, start, i).dval = d;
    } else {
      auto two = s.substr(i, 2);
      if (two == "<>" || two == "!=" || two == "<=" || two == ">=" || two == "||" ||
          two == "::") {
        i += 2;
        push(Tok::Punct, std::string(two), start, i);
      } else if (std::string_view("=<>+-*/%(),.;").find(c) != std::string_view::npos) {
        ++i;
        push(Tok::Punct, std::string(1, c), start, i);
      } else {
        return finish_invalid(start, start + 1);
      }
    }
  }
  push(Tok::End, {}, n, n);
  return out;
}

}  // namespace ldb::sql
