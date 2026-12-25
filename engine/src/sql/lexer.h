#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ldb::sql {

enum class Tok : std::uint8_t {
  End,          // end of input (always the last token)
  Word,         // unquoted identifier or keyword; `text` is lower-cased
  QuotedIdent,  // "Ident"; `text` is the unescaped contents (case preserved)
  String,       // 'literal'; `text` is the unescaped contents
  Int,          // integer literal that fits int64; value in `ival`
  Float,        // decimal / exponent literal, or integer overflowing int64; value in `dval`
  Punct,        // operator or punctuation; `text` is its spelling ("<=", "::", "(", ...)
  Invalid,      // unexpected character, unterminated string/comment/identifier, bad number
};

struct Token {
  Tok kind = Tok::End;
  std::string text;
  std::int64_t ival = 0;
  double dval = 0;
  std::uint32_t offset = 0;  // byte offset of the first byte in the source
  std::uint32_t length = 0;  // byte length of the raw source text
};

// Splits `sql` into tokens and never fails. Bad input becomes one Tok::Invalid followed by
// Tok::End, and the parser turns that into a normal syntax error.
std::vector<Token> tokenize(std::string_view sql);

struct LineCol {
  std::uint32_t line = 1;    // 1-based
  std::uint32_t column = 1;  // 1-based, in bytes
};
LineCol line_col(std::string_view sql, std::uint32_t offset);

// Words that cannot be used as bare identifiers / implicit aliases (input is lower-case).
bool is_reserved_word(std::string_view lower);

}  // namespace ldb::sql
