#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ldb {

// Error codes; see docs/SPEC.md §3.1 for the SQLSTATE mapping.
enum class Code {
  PrivacyViolation,   // LDB01
  BudgetExhausted,    // LDB02
  ApprovalRequired,   // LDB03
  EpsilonTooLarge,    // LDB04
  ApprovalInvalid,    // LDB05
  SyntaxError,        // 42601
  UndefinedTable,     // 42P01
  UndefinedColumn,    // 42703
  TypeMismatch,       // 42804
  GroupingError,      // 42803
  AuthFailed,         // 28P01
  AccessDenied,       // 42501
  QueryCanceled,      // 57014
  ReadOnly,           // 25006
  NotSupported,       // 0A000
  IoError,            // 58030
  Corruption,         // XX001
  InvalidArgument,    // 22023
  Internal,           // XX000
};

constexpr std::string_view sqlstate(Code c) {
  switch (c) {
    case Code::PrivacyViolation: return "LDB01";
    case Code::BudgetExhausted: return "LDB02";
    case Code::ApprovalRequired: return "LDB03";
    case Code::EpsilonTooLarge: return "LDB04";
    case Code::ApprovalInvalid: return "LDB05";
    case Code::SyntaxError: return "42601";
    case Code::UndefinedTable: return "42P01";
    case Code::UndefinedColumn: return "42703";
    case Code::TypeMismatch: return "42804";
    case Code::GroupingError: return "42803";
    case Code::AuthFailed: return "28P01";
    case Code::AccessDenied: return "42501";
    case Code::QueryCanceled: return "57014";
    case Code::ReadOnly: return "25006";
    case Code::NotSupported: return "0A000";
    case Code::IoError: return "58030";
    case Code::Corruption: return "XX001";
    case Code::InvalidArgument: return "22023";
    case Code::Internal: return "XX000";
  }
  return "XX000";
}

struct Error {
  Code code = Code::Internal;
  std::string message;
  std::string hint;
  // Machine-readable details, e.g. {"approval_id", ...}, {"sql_hash", ...} for LDB03.
  std::vector<std::pair<std::string, std::string>> fields;

  std::string field(std::string_view key) const {
    for (const auto& [k, v] : fields)
      if (k == key) return v;
    return {};
  }
};

template <typename T = void>
using Result = std::expected<T, Error>;

inline std::unexpected<Error> err(Code c, std::string msg, std::string hint = {}) {
  return std::unexpected(Error{c, std::move(msg), std::move(hint)});
}

// Propagate an error from an expression returning Result<...>.
#define LDB_TRY(expr)                                   \
  do {                                                  \
    if (auto _ldb_r = (expr); !_ldb_r)                  \
      return std::unexpected(std::move(_ldb_r.error())); \
  } while (0)

}  // namespace ldb
