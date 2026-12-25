#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "common/result.h"
#include "sql/ast.h"

namespace ldb::sql {

// Parses statements separated by ';'. Empty ones are skipped.
// On a syntax error you get the psql-style "syntax error at or near" message plus a
// "line L, column C" hint, both counted from 1.
Result<std::vector<Statement>> parse(std::string_view sql);

// Parses exactly one statement (trailing ';' allowed).
Result<Statement> parse_one(std::string_view sql);

// Prints a statement in one fixed form: upper-case keywords, single spaces, parentheses
// around every sub-expression, lower-case identifiers, normalised literals.
// Approval hashes depend on it. Two queries that differ only in whitespace, case or
// comments have to print the same, otherwise an approved query would stop matching.
std::string to_sql(const Statement& stmt);
std::string to_sql(const Expr& expr);

}  // namespace ldb::sql
