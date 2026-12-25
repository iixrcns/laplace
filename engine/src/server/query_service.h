#pragma once

#include <filesystem>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "catalog/catalog.h"
#include "dist/fragment.h"
#include "privacy/analyzer.h"
#include "privacy/budget_ledger.h"
#include "server/query_handler.h"
#include "sql/ast.h"

namespace ldb::server {

// Access snapshot pushed by the control plane (SPEC §10 PushAuth). Full replacement.
struct AuthSnapshot {
  struct Token {
    std::string user_id;
    std::string user_name;
    std::int64_t expires_at = 0;  // unix seconds
  };
  std::map<std::string, Token> tokens;                 // sha256(token) hex → token
  std::map<std::string, std::set<std::uint64_t>> grants;  // user_id → datasets
  std::uint64_t version = 0;
};

// One-time approval granted by the DPO (SPEC §7.6 step 3, §10 GrantApproval).
struct Approval {
  std::string id;
  std::uint64_t dataset = 0;
  std::string user_id;
  std::string sql_hash;
  std::int64_t expires_at = 0;
};

// Audit-relevant engine event, streamed to the control plane (SPEC §10 StreamEvents).
struct EngineEvent {
  std::uint64_t seq = 0;
  std::int64_t ts_ms = 0;
  std::string type;  // QUERY_EXECUTED, QUERY_REJECTED, QUERY_FAILED, APPROVAL_REQUESTED, APPROVAL_USED, IMPORT_PROGRESS
  std::string query_id;
  std::string user_id;
  std::uint64_t dataset = 0;
  std::string sql;
  std::string sql_hash;
  std::uint64_t eps_micro = 0;
  std::uint64_t delta_pico = 0;
  std::string error_code;  // SQLSTATE
  std::string message;
  std::string approval_id;
  std::int64_t duration_ms = 0;
  std::string import_job_id;  // IMPORT_PROGRESS only
  std::uint64_t rows = 0;     // IMPORT_PROGRESS only
};

// Bounded event log; a reader picks up again from the last seq it saw.
// open_file() makes it durable: each event goes to a JSON-lines file and gets fdatasync'ed
// before anyone can see it, and after a restart the numbering goes on from the file.
// Without the file seq starts from 1 again. The control plane resumes from its saved cursor,
// so it would skip the new events and never notice.
class EventLog {
 public:
  explicit EventLog(std::size_t capacity = 100'000) : capacity_(capacity) {}
  ~EventLog();
  // Restores the last `capacity` events and the next seq from `path`, then appends to it.
  // A torn last line (crash mid-write) is dropped.
  Result<> open_file(const std::filesystem::path& path);
  std::uint64_t append(EngineEvent e);
  // Seq the next event will get.
  std::uint64_t next_seq() {
    std::lock_guard lock(mu_);
    return next_seq_;
  }
  // Events with seq > after, waiting up to `wait` for at least one.
  std::vector<EngineEvent> read_after(std::uint64_t after, std::chrono::milliseconds wait);

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<EngineEvent> events_;
  std::uint64_t next_seq_ = 1;
  std::size_t capacity_;
  int fd_ = -1;
};

struct QueryServiceOptions {
  unsigned threads = 0;  // 0 = hardware_concurrency
  // Where the row phase runs. nullptr means this node's own shards, in distributed mode it's a
  // dist::RemoteShardRunner over the workers. Not owned.
  dist::ShardRunner* runner = nullptr;
};

// A query's whole life (SPEC §7.6): parse → bind → privacy analysis → approval → budget
// reservation → shard execution → noise → durable commit → result.
class QueryService final : public QueryHandler {
 public:
  QueryService(catalog::Catalog& catalog, privacy::BudgetLedger& ledger, QueryServiceOptions opts = {});

  // QueryHandler
  Result<Session> authenticate(std::string_view user, std::string_view database, std::string_view password) override;
  std::vector<Result<StatementResult>> execute(Session& session, std::string_view sql, std::stop_token stop) override;
  Result<std::vector<ResultColumn>> describe(Session& session, std::string_view sql) override;

  // Session for a console query (user authenticated by the control plane).
  Result<Session> session_for(std::string_view user_id, std::uint64_t dataset);

  void set_auth(AuthSnapshot snapshot);
  bool has_auth() const;
  void add_approval(Approval a);
  EventLog& events() { return events_; }

  // Computes cost without spending budget or reading data (EXPLAIN PRIVACY).
  Result<privacy::PrivacyPlan> plan_query(const Session& s, const sql::SelectStmt& stmt, std::string_view canonical_sql,
                                          std::string* sql_hash);

 private:
  Result<StatementResult> run(Session& s, const sql::Statement& stmt, std::stop_token stop);
  Result<StatementResult> run_select(Session& s, const sql::SelectStmt& stmt, std::string_view canonical,
                                     std::stop_token stop);
  Result<StatementResult> run_explain(Session& s, const sql::SelectStmt& stmt, std::string_view canonical);
  Result<StatementResult> run_constant_select(Session& s, const sql::SelectStmt& stmt);
  Result<privacy::QueryParams> params_for(const Session& s, const catalog::DatasetInfo& ds) const;
  Result<> check_access(const Session& s) const;
  void emit(EngineEvent e);

  catalog::Catalog& catalog_;
  privacy::BudgetLedger& ledger_;
  QueryServiceOptions opts_;
  std::unique_ptr<dist::ShardRunner> local_runner_;
  EventLog events_;

  mutable std::mutex mu_;
  std::optional<AuthSnapshot> auth_;
  std::map<std::string, Approval> approvals_;      // id → approval
  std::set<std::string> used_approvals_;
};

// Approval binding (SPEC §14): SHA-256 of canonical SQL + privacy parameters.
std::string approval_hash(std::string_view canonical_sql, const privacy::QueryParams& p);
// SHA-256 hex of bytes (libsodium).
std::string sha256_hex(std::string_view data);
// Random UUIDv4 string.
std::string random_uuid();

}  // namespace ldb::server
