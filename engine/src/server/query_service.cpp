#include "server/query_service.h"

#include <sodium.h>
#include <fcntl.h>
#include <unistd.h>
#include <nlohmann/json.hpp>
#include <fstream>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <thread>

#include "common/fs.h"
#include "exec/eval.h"
#include "exec/shard_exec.h"
#include "plan/binder.h"
#include "privacy/finalize.h"
#include "sql/parser.h"

namespace ldb::server {

namespace {

std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string lower(std::string_view s) {
  std::string out(s);
  for (auto& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

// Parses a decimal like "0.25" into micro (scale 1e6) or pico (1e12) units exactly.
Result<std::uint64_t> parse_fixed(std::string_view s, int digits, std::string_view name) {
  auto bad = [&] { return err(Code::InvalidArgument, std::format("invalid value for {}: \"{}\"", name, s)); };
  std::size_t dot = s.find('.');
  std::string_view ip = s.substr(0, dot), fp = dot == std::string_view::npos ? "" : s.substr(dot + 1);
  if (s.find_first_of("eE") != std::string_view::npos) {
    // Scientific notation (1e-7): fall back to double, rounded to the unit.
    double d = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), d);
    if (ec != std::errc{} || p != s.data() + s.size() || !(d >= 0) || d > 1e6) return bad();
    return std::uint64_t(std::llround(d * std::pow(10.0, digits)));
  }
  if (ip.empty() && fp.empty()) return bad();
  if (fp.size() > std::size_t(digits)) return bad();
  std::uint64_t v = 0;
  for (char c : ip) {
    if (c < '0' || c > '9') return bad();
    if (__builtin_mul_overflow(v, 10, &v) || __builtin_add_overflow(v, std::uint64_t(c - '0'), &v)) return bad();
  }
  for (int i = 0; i < digits; ++i) {
    const char c = std::size_t(i) < fp.size() ? fp[std::size_t(i)] : '0';
    if (c < '0' || c > '9') return bad();
    if (__builtin_mul_overflow(v, 10, &v) || __builtin_add_overflow(v, std::uint64_t(c - '0'), &v)) return bad();
  }
  return v;
}

Result<std::uint32_t> parse_u32(std::string_view s, std::string_view name) {
  std::uint32_t v = 0;
  auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || p != s.data() + s.size()) return err(Code::InvalidArgument, std::format("invalid value for {}", name));
  return v;
}

StatementResult command(std::string tag) {
  StatementResult r;
  r.command_tag = std::move(tag);
  return r;
}

std::string fmt_eps(std::uint64_t micro) { return std::format("{:.6f}", double(micro) / 1e6); }

const std::set<std::string> kLaplaceSettings = {"laplace.epsilon", "laplace.delta", "laplace.max_groups",
                                                "laplace.max_rows", "laplace.approval", "laplace.selection_share"};

}  // namespace

std::string sha256_hex(std::string_view data) {
  unsigned char h[crypto_hash_sha256_BYTES];
  crypto_hash_sha256(h, reinterpret_cast<const unsigned char*>(data.data()), data.size());
  std::string out;
  for (unsigned char c : h) out += std::format("{:02x}", c);
  return out;
}

std::string random_uuid() {
  unsigned char b[16];
  randombytes_buf(b, sizeof b);
  b[6] = (b[6] & 0x0F) | 0x40;
  b[8] = (b[8] & 0x3F) | 0x80;
  std::string s;
  for (int i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) s += '-';
    s += std::format("{:02x}", b[i]);
  }
  return s;
}

// EventLog

namespace {

nlohmann::json event_to_json(const EngineEvent& e) {
  return {{"seq", e.seq},         {"ts", e.ts_ms},          {"type", e.type},
          {"qid", e.query_id},    {"uid", e.user_id},       {"ds", e.dataset},
          {"sql", e.sql},         {"hash", e.sql_hash},     {"eps", e.eps_micro},
          {"delta", e.delta_pico}, {"code", e.error_code},  {"msg", e.message},
          {"aid", e.approval_id}, {"dur", e.duration_ms},   {"job", e.import_job_id},
          {"rows", e.rows}};
}

EngineEvent event_from_json(const nlohmann::json& j) {
  EngineEvent e;
  e.seq = j.at("seq");
  e.ts_ms = j.at("ts");
  e.type = j.at("type");
  e.query_id = j.at("qid");
  e.user_id = j.at("uid");
  e.dataset = j.at("ds");
  e.sql = j.at("sql");
  e.sql_hash = j.at("hash");
  e.eps_micro = j.at("eps");
  e.delta_pico = j.at("delta");
  e.error_code = j.at("code");
  e.message = j.at("msg");
  e.approval_id = j.at("aid");
  e.duration_ms = j.at("dur");
  e.import_job_id = j.at("job");
  e.rows = j.at("rows");
  return e;
}

}  // namespace

EventLog::~EventLog() {
  if (fd_ >= 0) ::close(fd_);
}

Result<> EventLog::open_file(const std::filesystem::path& path) {
  std::lock_guard lock(mu_);
  std::deque<EngineEvent> restored;
  std::size_t lines = 0;
  bool torn = false;
  if (std::ifstream in(path); in) {
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty()) continue;
      auto j = nlohmann::json::parse(line, nullptr, /*allow_exceptions=*/false);
      if (j.is_discarded()) {  // torn tail from a crash; nothing valid follows it
        torn = true;
        break;
      }
      try {
        restored.push_back(event_from_json(j));
      } catch (const nlohmann::json::exception&) {
        torn = true;
        break;
      }
      ++lines;
      while (restored.size() > capacity_) restored.pop_front();
    }
  }
  for (auto& e : restored) next_seq_ = std::max(next_seq_, e.seq + 1);
  // Rewrite the file if its tail is torn, because the next append would continue a broken
  // line. Same when it has grown well past what we keep.
  if (torn || lines > 2 * capacity_) {
    std::string text;
    for (const auto& e : restored) text += event_to_json(e).dump() + "\n";
    LDB_TRY(write_file_atomic(path, text));
  }
  fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (fd_ < 0) return err(Code::IoError, "cannot open event log " + path.string());
  events_ = std::move(restored);
  return {};
}

std::uint64_t EventLog::append(EngineEvent e) {
  std::uint64_t seq;
  {
    std::lock_guard lock(mu_);
    seq = e.seq = next_seq_++;
    if (e.ts_ms == 0) e.ts_ms = now_ms();
    if (fd_ >= 0) {
      // To disk first, readers second. An event someone has seen can't vanish in a crash.
      const std::string line = event_to_json(e).dump() + "\n";
      std::string_view rest = line;
      while (!rest.empty()) {
        const ssize_t n = ::write(fd_, rest.data(), rest.size());
        if (n < 0) {
          if (errno == EINTR) continue;
          break;  // disk error: keep the event in memory; the stream still delivers it
        }
        rest.remove_prefix(static_cast<std::size_t>(n));
      }
      ::fdatasync(fd_);
    }
    events_.push_back(std::move(e));
    while (events_.size() > capacity_) events_.pop_front();
  }
  cv_.notify_all();
  return seq;
}

std::vector<EngineEvent> EventLog::read_after(std::uint64_t after, std::chrono::milliseconds wait) {
  std::unique_lock lock(mu_);
  cv_.wait_for(lock, wait, [&] { return !events_.empty() && events_.back().seq > after; });
  std::vector<EngineEvent> out;
  for (const auto& e : events_)
    if (e.seq > after) out.push_back(e);
  return out;
}

// QueryService

QueryService::QueryService(catalog::Catalog& catalog, privacy::BudgetLedger& ledger, QueryServiceOptions opts)
    : catalog_(catalog), ledger_(ledger), opts_(opts) {
  if (sodium_init() < 0) std::abort();
  if (opts_.threads == 0) opts_.threads = std::max(1u, std::thread::hardware_concurrency());
  if (!opts_.runner) {
    local_runner_ = std::make_unique<dist::LocalShardRunner>(catalog_, opts_.threads);
    opts_.runner = local_runner_.get();
  }
}

void QueryService::set_auth(AuthSnapshot snapshot) {
  std::lock_guard lock(mu_);
  if (auth_ && snapshot.version != 0 && snapshot.version < auth_->version) return;  // stale
  auth_ = std::move(snapshot);
}

bool QueryService::has_auth() const {
  std::lock_guard lock(mu_);
  return auth_.has_value();
}

void QueryService::add_approval(Approval a) {
  std::lock_guard lock(mu_);
  approvals_[a.id] = std::move(a);
}

void QueryService::emit(EngineEvent e) { events_.append(std::move(e)); }

Result<Session> QueryService::authenticate(std::string_view user, std::string_view database, std::string_view password) {
  std::lock_guard lock(mu_);
  if (!auth_) return err(Code::AuthFailed, "the engine has not received access rules yet", "try again in a moment");
  auto it = auth_->tokens.find(sha256_hex(password));
  const auto now_s = now_ms() / 1000;
  if (it == auth_->tokens.end() || it->second.expires_at <= now_s)
    return err(Code::AuthFailed, std::format("password authentication failed for user \"{}\"", user),
               "use an API token generated in the LaplaceDB console as the password");
  auto ds = catalog_.dataset_by_name(database);
  auto g = auth_->grants.find(it->second.user_id);
  if (!ds || g == auth_->grants.end() || !g->second.contains(ds->id))
    return err(Code::AccessDenied, std::format("no access to database \"{}\"", database),
               "ask the data owner to grant you access to this dataset");
  Session s;
  s.user_id = it->second.user_id;
  s.user_name = it->second.user_name.empty() ? std::string(user) : it->second.user_name;
  s.dataset_id = ds->id;
  s.dataset_name = ds->name;
  return s;
}

Result<Session> QueryService::session_for(std::string_view user_id, std::uint64_t dataset) {
  auto ds = catalog_.dataset(dataset);
  if (!ds) return err(Code::InvalidArgument, std::format("dataset {} not found", dataset));
  Session s;
  s.user_id = user_id;
  s.user_name = user_id;
  s.dataset_id = ds->id;
  s.dataset_name = ds->name;
  LDB_TRY(check_access(s));
  return s;
}

Result<> QueryService::check_access(const Session& s) const {
  std::lock_guard lock(mu_);
  if (!auth_) return err(Code::AccessDenied, "the engine has not received access rules yet");
  auto g = auth_->grants.find(s.user_id);
  if (g == auth_->grants.end() || !g->second.contains(s.dataset_id))
    return err(Code::AccessDenied, "access to this dataset has been revoked");
  return {};
}

std::vector<Result<StatementResult>> QueryService::execute(Session& session, std::string_view sql, std::stop_token stop) {
  std::vector<Result<StatementResult>> out;
  auto stmts = sql::parse(sql);
  if (!stmts) {
    emit({.type = "QUERY_REJECTED", .user_id = session.user_id, .dataset = session.dataset_id, .sql = std::string(sql),
          .error_code = std::string(sqlstate(stmts.error().code)), .message = stmts.error().message});
    out.push_back(std::unexpected(stmts.error()));
    return out;
  }
  for (const auto& st : *stmts) {
    auto r = run(session, st, stop);
    const bool failed = !r.has_value();
    out.push_back(std::move(r));
    if (failed) break;
  }
  return out;
}

Result<std::vector<ResultColumn>> QueryService::describe(Session& session, std::string_view sql) {
  auto st = sql::parse_one(sql);
  if (!st) return std::unexpected(st.error());
  if (auto* sel = std::get_if<sql::SelectStmt>(&*st)) {
    if (!sel->from) {
      std::vector<ResultColumn> cols;
      for (const auto& item : sel->items)
        cols.push_back({item.alias.empty() ? (item.expr->kind == sql::ExprKind::Function ? item.expr->name : "?column?")
                                           : item.alias,
                        DataType::String});
      return cols;
    }
    auto ds = catalog_.dataset(session.dataset_id);
    if (!ds) return err(Code::InvalidArgument, "dataset no longer exists");
    auto q = plan::bind(*sel, ds);
    if (!q) return std::unexpected(q.error());
    std::vector<ResultColumn> cols;
    for (const auto& o : q->outputs) cols.push_back({o.name, o.expr->type});
    return cols;
  }
  if (std::holds_alternative<sql::ExplainPrivacyStmt>(*st))
    return std::vector<ResultColumn>{{"mechanism", DataType::String}, {"aggregate", DataType::String},
                                     {"sensitivity", DataType::Int64}, {"epsilon", DataType::Float64},
                                     {"delta", DataType::Float64},     {"noise_scale", DataType::Float64},
                                     {"ci95", DataType::Float64}};
  if (auto* show = std::get_if<sql::ShowStmt>(&*st))
    return std::vector<ResultColumn>{{show->name, DataType::String}};
  return std::vector<ResultColumn>{};
}

Result<StatementResult> QueryService::run(Session& s, const sql::Statement& stmt, std::stop_token stop) {
  if (auto* sel = std::get_if<sql::SelectStmt>(&stmt)) {
    if (!sel->from) return run_constant_select(s, *sel);
    return run_select(s, *sel, sql::to_sql(stmt), stop);
  }
  if (auto* ex = std::get_if<sql::ExplainPrivacyStmt>(&stmt)) {
    // EXPLAIN PRIVACY <q> has to show the same hash and cost as <q> itself.
    std::string canonical = sql::to_sql(stmt);
    if (canonical.starts_with("EXPLAIN PRIVACY ")) canonical.erase(0, 16);
    return run_explain(s, ex->select, canonical);
  }
  if (auto* set = std::get_if<sql::SetStmt>(&stmt)) {
    const std::string name = lower(set->name);
    if (name.starts_with("laplace.") && !kLaplaceSettings.contains(name))
      return err(Code::InvalidArgument, std::format("unrecognized configuration parameter \"{}\"", name),
                 "known: laplace.epsilon, laplace.delta, laplace.max_groups, laplace.max_rows, laplace.approval, "
                 "laplace.selection_share");
    if (lower(set->value) == "default") s.settings.erase(name);
    else s.settings[name] = set->value;
    // Check right away, so a bad value fails on SET and not on some later query.
    if (auto ds = catalog_.dataset(s.dataset_id); ds && name.starts_with("laplace.")) {
      auto p = params_for(s, *ds);
      if (!p) {
        s.settings.erase(name);
        return std::unexpected(p.error());
      }
    }
    return command("SET");
  }
  if (auto* show = std::get_if<sql::ShowStmt>(&stmt)) {
    const std::string name = lower(show->name);
    StatementResult r;
    r.command_tag = "SHOW";
    r.columns = {{name, DataType::String}};
    std::string v;
    if (auto it = s.settings.find(name); it != s.settings.end()) v = it->second;
    else if (name == "server_version") v = "16.0 (LaplaceDB)";
    else if (name == "transaction_isolation" || name == "default_transaction_isolation") v = "read committed";
    else if (name == "standard_conforming_strings") v = "on";
    else if (name == "client_encoding" || name == "server_encoding") v = "UTF8";
    else if (name == "datestyle") v = "ISO, MDY";
    else if (name == "timezone") v = "UTC";
    else if (auto ds = catalog_.dataset(s.dataset_id); ds && name == "laplace.epsilon") v = fmt_eps(ds->policy.default_epsilon_micro);
    else if (auto ds2 = catalog_.dataset(s.dataset_id); ds2 && name == "laplace.remaining_epsilon") {
      if (auto st = ledger_.state(ds2->id)) v = fmt_eps(st->remaining().eps_micro);
    } else return err(Code::InvalidArgument, std::format("unrecognized configuration parameter \"{}\"", name));
    r.rows.push_back({Value{v}});
    return r;
  }
  if (auto* txn = std::get_if<sql::TxnStmt>(&stmt)) {
    switch (txn->kind) {
      case sql::TxnKind::Begin: return command("BEGIN");
      case sql::TxnKind::Commit: return command("COMMIT");
      case sql::TxnKind::Rollback: return command("ROLLBACK");
    }
  }
  if (auto* w = std::get_if<sql::WriteStmt>(&stmt))
    return err(Code::ReadOnly, std::format("cannot execute {} in a read-only database", w->keyword),
               "LaplaceDB datasets are loaded by the data owner and are read-only");
  return err(Code::NotSupported, "statement not supported");
}

Result<StatementResult> QueryService::run_constant_select(Session& s, const sql::SelectStmt& stmt) {
  // Clients send these on their own: SELECT 1, version(), current_database(), current_user.
  StatementResult r;
  std::vector<Value> row;
  for (const auto& item : stmt.items) {
    const auto& e = *item.expr;
    std::string name = item.alias;
    Value v;
    DataType t = DataType::String;
    if (e.kind == sql::ExprKind::Literal) {
      v = e.literal;
      t = v.index() == 1 ? DataType::Bool : v.index() == 2 ? DataType::Int64 : v.index() == 3 ? DataType::Float64 : DataType::String;
      if (name.empty()) name = "?column?";
    } else if (e.kind == sql::ExprKind::Function && e.args.empty()) {
      if (e.name == "version") v = std::string("PostgreSQL 16.0 (LaplaceDB 0.1, differential privacy engine)");
      else if (e.name == "current_database") v = s.dataset_name;
      else if (e.name == "current_user" || e.name == "session_user" || e.name == "user") v = s.user_name;
      else if (e.name == "current_schema") v = std::string("public");
      else return err(Code::NotSupported, std::format("function {}() is not supported without FROM", e.name));
      if (name.empty()) name = e.name;
    } else if (e.kind == sql::ExprKind::ColumnRef && (e.name == "current_user" || e.name == "session_user")) {
      v = s.user_name;
      if (name.empty()) name = e.name;
    } else {
      return err(Code::NotSupported, "SELECT without FROM supports only constants and server functions");
    }
    r.columns.push_back({name, t});
    row.push_back(std::move(v));
  }
  r.rows.push_back(std::move(row));
  r.command_tag = "SELECT 1";
  return r;
}

Result<privacy::QueryParams> QueryService::params_for(const Session& s, const catalog::DatasetInfo& ds) const {
  const auto& pol = ds.policy;
  privacy::QueryParams p{pol.default_epsilon_micro, pol.default_delta_pico, pol.max_groups, pol.max_rows, 50};
  auto get = [&](const char* k) -> const std::string* {
    auto it = s.settings.find(k);
    return it == s.settings.end() ? nullptr : &it->second;
  };
  if (auto* v = get("laplace.epsilon")) {
    auto e = parse_fixed(*v, 6, "laplace.epsilon");
    if (!e) return std::unexpected(e.error());
    p.eps_micro = *e;
  }
  if (auto* v = get("laplace.delta")) {
    auto d = parse_fixed(*v, 12, "laplace.delta");
    if (!d) return std::unexpected(d.error());
    p.delta_pico = *d;
  }
  if (auto* v = get("laplace.max_groups")) {
    auto k = parse_u32(*v, "laplace.max_groups");
    if (!k) return std::unexpected(k.error());
    p.max_groups = *k;
  }
  if (auto* v = get("laplace.max_rows")) {
    auto m = parse_u32(*v, "laplace.max_rows");
    if (!m) return std::unexpected(m.error());
    p.max_rows = *m;
  }
  if (auto* v = get("laplace.selection_share")) {
    auto sh = parse_fixed(*v, 2, "laplace.selection_share");  // 0.5 → 50
    if (!sh) return std::unexpected(sh.error());
    p.selection_share_pct = std::uint32_t(*sh);
  }
  if (p.eps_micro == 0) return err(Code::InvalidArgument, "laplace.epsilon must be positive");
  if (p.eps_micro > pol.max_epsilon_micro)
    return err(Code::EpsilonTooLarge,
               std::format("laplace.epsilon={} exceeds the per-query maximum {}", fmt_eps(p.eps_micro),
                           fmt_eps(pol.max_epsilon_micro)));
  if (p.max_groups == 0 || p.max_rows == 0) return err(Code::InvalidArgument, "max_groups and max_rows must be >= 1");
  if (p.selection_share_pct == 0 || p.selection_share_pct >= 100)
    return err(Code::InvalidArgument, "laplace.selection_share must be between 0.01 and 0.99");
  return p;
}

std::string approval_hash(std::string_view canonical_sql, const privacy::QueryParams& p) {
  return sha256_hex(std::format("{}|eps={}|delta={}|k={}|m={}|sel={}", canonical_sql, p.eps_micro, p.delta_pico,
                                p.max_groups, p.max_rows, p.selection_share_pct));
}

Result<privacy::PrivacyPlan> QueryService::plan_query(const Session& s, const sql::SelectStmt& stmt,
                                                      std::string_view canonical_sql, std::string* sql_hash) {
  auto ds = catalog_.dataset(s.dataset_id);
  if (!ds) return err(Code::InvalidArgument, "dataset no longer exists");
  auto q = plan::bind(stmt, ds);
  if (!q) return std::unexpected(q.error());
  auto p = params_for(s, *ds);
  if (!p) return std::unexpected(p.error());
  auto plan = privacy::analyze(*q, *p);
  if (!plan) return std::unexpected(plan.error());
  if (sql_hash) *sql_hash = approval_hash(canonical_sql, *p);
  return plan;
}

Result<StatementResult> QueryService::run_explain(Session& s, const sql::SelectStmt& stmt, std::string_view canonical) {
  LDB_TRY(check_access(s));
  auto plan = plan_query(s, stmt, canonical, nullptr);
  if (!plan) return std::unexpected(plan.error());
  auto ds = catalog_.dataset(s.dataset_id);
  StatementResult r;
  r.command_tag = "EXPLAIN";
  r.columns = {{"mechanism", DataType::String}, {"aggregate", DataType::String}, {"sensitivity", DataType::Int64},
               {"epsilon", DataType::Float64},  {"delta", DataType::Float64},     {"noise_scale", DataType::Float64},
               {"ci95", DataType::Float64}};
  for (const auto& m : plan->mechanisms) {
    const bool sel = m.aggregate == "partition selection";
    r.rows.push_back({Value{sel ? std::string("laplace threshold") : std::string("discrete laplace")},
                      Value{sel ? m.aggregate : m.aggregate + " [" + m.part + "]"}, Value{std::int64_t(m.sensitivity)},
                      Value{double(m.eps_micro) / 1e6}, Value{sel ? double(plan->cost.delta_pico) / 1e12 : 0.0},
                      Value{m.scale.to_double()}, Value{m.ci95}});
  }
  r.rows.push_back({Value{std::string("total")}, Value{}, Value{}, Value{double(plan->cost.eps_micro) / 1e6},
                    Value{double(plan->cost.delta_pico) / 1e12}, Value{}, Value{}});
  if (auto st = ledger_.state(s.dataset_id))
    r.notices.push_back(std::format("remaining budget: ε={}, δ={:.3e}", fmt_eps(st->remaining().eps_micro),
                                    double(st->remaining().delta_pico) / 1e12));
  if (plan->cost.eps_micro > ds->policy.auto_approve_epsilon_micro)
    r.notices.push_back(std::format("this query needs DPO approval (ε above the auto-approval threshold {})",
                                    fmt_eps(ds->policy.auto_approve_epsilon_micro)));
  if (plan->selection == privacy::SelectionMode::Threshold)
    r.notices.push_back(std::format("groups with fewer than about {} distinct units will be suppressed", plan->tau));
  return r;
}

Result<StatementResult> QueryService::run_select(Session& s, const sql::SelectStmt& stmt, std::string_view canonical,
                                                 std::stop_token stop) {
  const std::int64_t t0 = now_ms();
  EngineEvent ev{.query_id = random_uuid(), .user_id = s.user_id, .dataset = s.dataset_id, .sql = std::string(canonical)};

  auto fail = [&](const Error& e, std::string type) -> Result<StatementResult> {
    ev.type = std::move(type);
    ev.error_code = std::string(sqlstate(e.code));
    ev.message = e.message;
    ev.duration_ms = now_ms() - t0;
    emit(ev);
    return std::unexpected(e);
  };

  if (auto a = check_access(s); !a) return fail(a.error(), "QUERY_REJECTED");
  auto ds = catalog_.dataset(s.dataset_id);
  if (!ds) return fail(Error{Code::InvalidArgument, "dataset no longer exists", {}}, "QUERY_REJECTED");
  auto q = plan::bind(stmt, ds);
  if (!q) return fail(q.error(), "QUERY_REJECTED");
  for (const auto& t : q->tables)
    if (t.info->import_status != catalog::TableInfo::ImportStatus::Done)
      return fail(Error{Code::InvalidArgument, std::format("table \"{}\" is not ready (import not finished)", t.name),
                        "wait for the import to finish"},
                  "QUERY_REJECTED");
  auto p = params_for(s, *ds);
  if (!p) return fail(p.error(), "QUERY_REJECTED");
  auto plan = privacy::analyze(*q, *p);
  if (!plan) return fail(plan.error(), "QUERY_REJECTED");
  ev.eps_micro = plan->cost.eps_micro;
  ev.delta_pico = plan->cost.delta_pico;
  ev.sql_hash = approval_hash(canonical, *p);

  // approval (SPEC §7.6 step 3)
  std::optional<std::string> approval_used;
  if (plan->cost.eps_micro > ds->policy.auto_approve_epsilon_micro) {
    auto it = s.settings.find("laplace.approval");
    if (it == s.settings.end() || it->second.empty()) {
      const std::string id = random_uuid();
      EngineEvent req = ev;
      req.type = "APPROVAL_REQUESTED";
      req.approval_id = id;
      emit(req);
      ev.approval_id = id;
      return fail(Error{Code::ApprovalRequired,
                        std::format("query cost ε={} exceeds the auto-approval threshold ε={}; approval request {} created",
                                    fmt_eps(plan->cost.eps_micro), fmt_eps(ds->policy.auto_approve_epsilon_micro), id),
                        std::format("approval_id={} sql_hash={}; after the DPO approves, run SET laplace.approval = '{}' "
                                    "and repeat the query",
                                    id, ev.sql_hash, id),
                        {{"approval_id", id}, {"sql_hash", ev.sql_hash}}},
                  "QUERY_REJECTED");
    }
    std::lock_guard lock(mu_);
    auto ap = approvals_.find(it->second);
    if (ap == approvals_.end() || used_approvals_.contains(it->second) || ap->second.dataset != s.dataset_id ||
        ap->second.user_id != s.user_id || ap->second.sql_hash != ev.sql_hash || ap->second.expires_at * 1000 <= now_ms())
      return fail(Error{Code::ApprovalInvalid, "the approval is unknown, used, expired, or for a different query",
                        "approvals are single-use and bound to the exact query text and privacy settings"},
                  "QUERY_REJECTED");
    used_approvals_.insert(it->second);  // claimed now; released again if the query fails before commit
    approval_used = it->second;
  }
  auto unclaim = [&] {
    if (!approval_used) return;
    std::lock_guard lock(mu_);
    used_approvals_.erase(*approval_used);
  };

  // reserve
  auto res = ledger_.reserve(s.dataset_id, plan->cost);
  if (!res) {
    unclaim();
    return fail(res.error(), "QUERY_REJECTED");
  }

  // row phase: local shards or workers (bounded, un-noised partials)
  auto merged = opts_.runner->run(*q, *plan, ev.query_id, std::string(canonical), stop);
  if (!merged) {
    ledger_.release(*res);
    unclaim();
    return fail(merged.error(), merged.error().code == Code::QueryCanceled ? "QUERY_REJECTED" : "QUERY_FAILED");
  }

  // noise (coordinator, exactly once)
  privacy::SecureRng rng;
  auto fin = privacy::finalize(*q, *plan, std::move(*merged), rng);
  if (!fin) {
    ledger_.release(*res);
    unclaim();
    return fail(fin.error(), "QUERY_FAILED");
  }

  // durable commit BEFORE the result leaves the engine
  privacy::QueryId qid{};
  randombytes_buf(qid.data(), qid.size());
  if (auto c = ledger_.commit(*res, qid); !c) {
    ledger_.release(*res);
    unclaim();
    return fail(c.error(), "QUERY_FAILED");
  }
  if (approval_used) {
    EngineEvent used = ev;
    used.type = "APPROVAL_USED";
    used.approval_id = *approval_used;
    emit(used);
  }

  StatementResult r;
  r.query_id = ev.query_id;
  r.eps_spent_micro = plan->cost.eps_micro;
  r.delta_spent_pico = plan->cost.delta_pico;
  if (auto st = ledger_.state(s.dataset_id)) r.eps_remaining_micro = st->remaining().eps_micro;
  for (const auto& m : plan->mechanisms) {
    MechanismInfo mi{m.agg_index < 0 ? "laplace threshold" : "discrete laplace", m.aggregate + " [" + m.part + "]",
                     m.sensitivity, m.eps_micro, m.agg_index < 0 ? plan->cost.delta_pico : 0, m.scale.to_double(),
                     m.ci95, -1};
    // AVG mixes two mechanisms, so there is no simple ± for it. Only plain COUNT/SUM get a column.
    if (m.agg_index >= 0 && q->aggs[std::size_t(m.agg_index)].kind != plan::AggKind::Avg)
      for (std::size_t i = 0; i < q->outputs.size(); ++i) {
        const auto& e = *q->outputs[i].expr;
        if (e.kind == plan::BKind::Slot && e.slot == q->group_keys.size() + std::size_t(m.agg_index)) mi.output_column = int(i);
      }
    r.mechanisms.push_back(std::move(mi));
  }
  for (std::size_t i = 0; i < fin->names.size(); ++i) r.columns.push_back({fin->names[i], fin->types[i]});
  r.rows = std::move(fin->rows);
  r.command_tag = std::format("SELECT {}", r.rows.size());
  for (const auto& m : plan->mechanisms)
    if (m.aggregate != "partition selection")
      r.notices.push_back(std::format("{} [{}]: ±{:.6g} (95%), ε={}", m.aggregate, m.part, m.ci95, fmt_eps(m.eps_micro)));
  if (auto st = ledger_.state(s.dataset_id))
    r.notices.push_back(std::format("spent ε={}, remaining ε={}", fmt_eps(plan->cost.eps_micro),
                                    fmt_eps(st->remaining().eps_micro)));
  ev.type = "QUERY_EXECUTED";
  ev.approval_id = approval_used.value_or("");
  ev.duration_ms = now_ms() - t0;
  emit(ev);
  return r;
}

}  // namespace ldb::server
