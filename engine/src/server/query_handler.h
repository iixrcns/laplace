#pragma once

#include <cstdint>
#include <map>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "common/result.h"
#include "common/types.h"

namespace ldb::server {

// State of one client session (one PostgreSQL connection or one console request).
struct Session {
  std::string user_id;          // control-plane user uuid
  std::string user_name;        // as given at startup (for logs)
  std::uint64_t dataset_id = 0;
  std::string dataset_name;     // = PostgreSQL "database"
  // SET variables, lower-case names (e.g. "laplace.epsilon", "client_encoding").
  std::map<std::string, std::string> settings;
};

struct ResultColumn {
  std::string name;
  DataType type = DataType::String;
};

// Noise mechanism applied to a released value (for ± CI display).
struct MechanismInfo {
  std::string mechanism;   // "discrete laplace" | "laplace threshold"
  std::string aggregate;   // canonical aggregate SQL + [part]
  std::uint64_t sensitivity = 0;
  std::uint64_t eps_micro = 0;
  std::uint64_t delta_pico = 0;
  double noise_scale = 0;
  double ci95 = 0;
  int output_column = -1;  // result column showing this aggregate directly, or -1
};

// Result of one statement. Rows are materialised in full before anything is
// sent (SPEC §7.6: the budget is committed before the result leaves the engine).
struct StatementResult {
  std::vector<ResultColumn> columns;     // empty for commands without rows (SET, BEGIN…)
  std::vector<std::vector<Value>> rows;  // row-major
  std::string command_tag;               // "SELECT 3", "SET", "BEGIN", "SHOW", "EXPLAIN"
  std::vector<std::string> notices;      // sent as NoticeResponse before the rows
  // Privacy accounting of a SELECT (empty for other statements).
  std::string query_id;
  std::vector<MechanismInfo> mechanisms;
  std::uint64_t eps_spent_micro = 0;
  std::uint64_t delta_spent_pico = 0;
  std::uint64_t eps_remaining_micro = 0;
};

// Implemented by the engine (QueryService); used by the PostgreSQL server and tests.
class QueryHandler {
 public:
  virtual ~QueryHandler() = default;

  // Validates an API token for a database (dataset) name. `user` is informational.
  virtual Result<Session> authenticate(std::string_view user, std::string_view database,
                                       std::string_view password) = 0;

  // Executes every statement in `sql` in order; stops after the first error, which
  // is the last element. An empty query string yields an empty vector.
  // Blocking and CPU-heavy: never call it on an I/O thread.
  virtual std::vector<Result<StatementResult>> execute(Session& session, std::string_view sql,
                                                       std::stop_token stop) = 0;

  // Row description of a single statement WITHOUT executing it or spending budget
  // (extended protocol Describe). Commands without rows return an empty vector.
  virtual Result<std::vector<ResultColumn>> describe(Session& session, std::string_view sql) = 0;
};

}  // namespace ldb::server
