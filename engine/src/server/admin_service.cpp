#include "server/admin_service.h"

#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>
#include <optional>

#include "common/cancel_watcher.h"
#include "sql/parser.h"
#include "storage/csv_import.h"

#ifdef LDB_HAVE_CURL
#include <curl/curl.h>
#endif

namespace ldb::server {

namespace fs = std::filesystem;

namespace {

std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

grpc::StatusCode status_code(Code c) {
  switch (c) {
    case Code::InvalidArgument:
    case Code::SyntaxError: return grpc::StatusCode::INVALID_ARGUMENT;
    case Code::AccessDenied: return grpc::StatusCode::PERMISSION_DENIED;
    case Code::UndefinedTable:
    case Code::UndefinedColumn: return grpc::StatusCode::NOT_FOUND;
    case Code::NotSupported: return grpc::StatusCode::UNIMPLEMENTED;
    default: return grpc::StatusCode::INTERNAL;
  }
}

grpc::Status to_status(const Error& e) { return {status_code(e.code), e.message}; }

std::optional<DataType> from_pb(v1::ColumnType t) {
  switch (t) {
    case v1::BOOL: return DataType::Bool;
    case v1::INT64: return DataType::Int64;
    case v1::FLOAT64: return DataType::Float64;
    case v1::STRING: return DataType::String;
    case v1::DATE: return DataType::Date;
    default: return std::nullopt;
  }
}

v1::ColumnType to_pb(DataType t) {
  switch (t) {
    case DataType::Bool: return v1::BOOL;
    case DataType::Int64: return v1::INT64;
    case DataType::Float64: return v1::FLOAT64;
    case DataType::String: return v1::STRING;
    case DataType::Date: return v1::DATE;
  }
  return v1::COLUMN_TYPE_UNSPECIFIED;
}

void to_pb(const Value& v, v1::Value* out) {
  if (is_null(v)) out->set_is_null(true);
  else if (auto* b = std::get_if<bool>(&v)) out->set_bool_value(*b);
  else if (auto* i = std::get_if<std::int64_t>(&v)) out->set_int_value(*i);
  else if (auto* d = std::get_if<double>(&v)) out->set_double_value(*d);
  else if (auto* s = std::get_if<std::string>(&v)) out->set_string_value(*s);
  else if (auto* dt = std::get_if<Date>(&v)) out->set_string_value(format_date(dt->days));
}

Result<Value> from_pb(const v1::Value& v, DataType type) {
  switch (v.kind_case()) {
    case v1::Value::kIsNull: return Value{};
    case v1::Value::kBoolValue:
      if (type == DataType::Bool) return Value{v.bool_value()};
      break;
    case v1::Value::kIntValue:
      if (type == DataType::Int64) return Value{std::int64_t(v.int_value())};
      if (type == DataType::Float64) return Value{double(v.int_value())};
      break;
    case v1::Value::kDoubleValue:
      if (type == DataType::Float64) return Value{v.double_value()};
      break;
    case v1::Value::kStringValue:
      if (type == DataType::String) return Value{v.string_value()};
      if (type == DataType::Date) {
        if (auto d = parse_date(v.string_value())) return Value{Date{*d}};
        return err(Code::InvalidArgument, std::format("invalid date \"{}\"", v.string_value()));
      }
      break;
    default: break;
  }
  return err(Code::InvalidArgument, std::format("public domain value does not match column type {}", type_name(type)));
}

void fill_error(const Error& e, v1::Error* out) {
  out->set_sqlstate(std::string(sqlstate(e.code)));
  out->set_message(e.message);
  out->set_hint(e.hint);
  out->set_approval_id(e.field("approval_id"));
  out->set_sql_hash(e.field("sql_hash"));
}

void fill_mechanism(const MechanismInfo& m, v1::Mechanism* out) {
  out->set_mechanism(m.mechanism);
  out->set_aggregate(m.aggregate);
  out->set_sensitivity(m.sensitivity);
  out->set_epsilon_micro(m.eps_micro);
  out->set_delta_pico(m.delta_pico);
  out->set_noise_scale(m.noise_scale);
  out->set_ci95(m.ci95);
  out->set_output_column(m.output_column);
}

void fill_event(const EngineEvent& e, v1::EngineEvent* out) {
  out->set_seq(e.seq);
  out->set_ts_unix_ms(e.ts_ms);
  out->set_type(e.type);
  out->set_query_id(e.query_id);
  out->set_user_id(e.user_id);
  out->set_dataset_id(e.dataset);
  out->set_sql(e.sql);
  out->set_sql_hash(e.sql_hash);
  out->set_epsilon_micro(e.eps_micro);
  out->set_delta_pico(e.delta_pico);
  out->set_sqlstate(e.error_code);
  out->set_message(e.message);
  out->set_approval_id(e.approval_id);
  out->set_duration_ms(e.duration_ms);
  out->set_import_job_id(e.import_job_id);
  out->set_rows(e.rows);
}

bool inside(const fs::path& root, const fs::path& p) {
  auto r = root.begin();
  auto q = p.begin();
  for (; r != root.end(); ++r, ++q)
    if (q == p.end() || *r != *q) return false;
  return true;
}

bool ct_equal(const std::string& a, const std::string& b) {
  unsigned char diff = a.size() != b.size();
  for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  return diff == 0;
}

bool valid_ident(const std::string& s) {
  if (s.empty() || s.size() > 63) return false;
  for (char c : s)
    if (!(c == '_' || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
  return !(s[0] >= '0' && s[0] <= '9');
}

void apply_settings(Session& s, const v1::QueryRequest& req) {
  for (const auto& [k, v] : req.settings()) {
    std::string key = k;
    for (auto& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    s.settings[key] = v;
  }
}

}  // namespace

AdminService::AdminService(catalog::Catalog& catalog, privacy::BudgetLedger& ledger, QueryService& queries,
                           AdminOptions opts)
    : catalog_(catalog), ledger_(ledger), queries_(queries), opts_(std::move(opts)) {
  if (!opts_.import_root.empty()) {
    std::error_code ec;
    auto c = fs::weakly_canonical(opts_.import_root, ec);
    if (!ec) opts_.import_root = c;
  }
}

AdminService::~AdminService() {
  std::list<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>> w;
  {
    std::lock_guard lock(mu_);
    w.swap(workers_);
  }
  for (auto& [t, done] : w)
    if (t.joinable()) t.join();
}

grpc::Status AdminService::check_key(Ctx* ctx) const {
  if (opts_.insecure) return Status::OK;
  const auto& md = ctx->client_metadata();
  auto it = md.find("x-engine-key");
  if (it == md.end() || !ct_equal(std::string(it->second.data(), it->second.size()), opts_.engine_key))
    return {grpc::StatusCode::UNAUTHENTICATED, "missing or invalid x-engine-key"};
  return Status::OK;
}

#define CHECK_KEY(ctx)                       \
  do {                                       \
    if (auto _s = check_key(ctx); !_s.ok()) return _s; \
  } while (0)

// datasets

grpc::Status AdminService::CreateDataset(Ctx* ctx, const v1::CreateDatasetRequest* req, v1::CreateDatasetResponse* resp) {
  CHECK_KEY(ctx);
  if (!valid_ident(req->name()))
    return {grpc::StatusCode::INVALID_ARGUMENT, "dataset name must be a lower-case identifier"};
  catalog::CreateDatasetSpec spec;
  spec.name = req->name();
  spec.privacy_unit = req->privacy_unit();
  spec.total = {req->epsilon_total_micro(), req->delta_total_pico()};
  spec.shard_count = req->shard_count() ? req->shard_count() : 1;
  spec.float_granularity = req->float_granularity() > 0 ? req->float_granularity() : 0.01;
  auto id = catalog_.create_dataset(spec);
  if (!id) return to_status(id.error());
  if (auto r = ledger_.set_total(*id, spec.total); !r) return to_status(r.error());
  if (opts_.on_catalog_changed) opts_.on_catalog_changed();
  resp->set_dataset_id(*id);
  return Status::OK;
}

// sources

Result<fs::path> AdminService::resolve_file_uri(const std::string& uri) const {
  if (!uri.starts_with("file://")) return err(Code::InvalidArgument, "unsupported source scheme");
  fs::path p = uri.substr(7);
  if (!p.is_absolute()) return err(Code::InvalidArgument, "file:// path must be absolute");
  if (opts_.import_root.empty()) return err(Code::AccessDenied, "file imports are disabled (no --import-root)");
  std::error_code ec;
  auto c = fs::weakly_canonical(p, ec);
  if (ec) return err(Code::InvalidArgument, "invalid path");
  if (!inside(opts_.import_root, c))
    return err(Code::AccessDenied, "path is outside the allowed import root");
  if (!fs::is_regular_file(c, ec)) return err(Code::InvalidArgument, "file not found");
  return c;
}

#ifdef LDB_HAVE_CURL
namespace {
struct DlCtx {
  std::FILE* f;
  std::uint64_t written = 0, cap = 0;
  bool capped = false;
};
std::size_t dl_write(char* p, std::size_t sz, std::size_t n, void* user) {
  auto* c = static_cast<DlCtx*>(user);
  std::size_t len = sz * n;
  if (c->cap && c->written + len > c->cap) {
    len = static_cast<std::size_t>(c->cap - c->written);
    c->capped = true;
    if (len) std::fwrite(p, 1, len, c->f);
    c->written += len;
    return 0;  // abort transfer
  }
  if (std::fwrite(p, 1, len, c->f) != len) return 0;
  c->written += len;
  return sz * n;
}
}  // namespace
#endif

Result<fs::path> AdminService::fetch_https(const std::string& uri, std::uint64_t max_bytes) {
#ifdef LDB_HAVE_CURL
  if (!uri.starts_with("https://")) return err(Code::InvalidArgument, "unsupported source scheme");
  std::error_code ec;
  const fs::path dir = opts_.data_dir / "tmp";
  fs::create_directories(dir, ec);
  const fs::path out = dir / ("dl-" + random_uuid() + ".csv");
  std::FILE* f = std::fopen(out.c_str(), "wb");
  if (!f) return err(Code::IoError, "cannot create temp file");
  DlCtx ctx{f, 0, max_bytes, false};
  CURL* h = curl_easy_init();
  if (!h) {
    std::fclose(f);
    return err(Code::Internal, "curl init failed");
  }
  curl_easy_setopt(h, CURLOPT_URL, uri.c_str());
  curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "https");
  curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(h, CURLOPT_FAILONERROR, 1L);
  curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, dl_write);
  curl_easy_setopt(h, CURLOPT_WRITEDATA, &ctx);
  CURLcode rc = curl_easy_perform(h);
  curl_easy_cleanup(h);
  std::fclose(f);
  if (rc != CURLE_OK && !(ctx.capped && rc == CURLE_WRITE_ERROR)) {
    fs::remove(out, ec);
    return err(Code::IoError, std::format("download failed: {}", curl_easy_strerror(rc)));
  }
  if (ctx.capped) {  // keep whole lines only
    std::string text;
    {
      std::ifstream in(out, std::ios::binary);
      text.assign(std::istreambuf_iterator<char>(in), {});
    }
    auto nl = text.rfind('\n');
    text.resize(nl == std::string::npos ? 0 : nl + 1);
    std::ofstream(out, std::ios::binary | std::ios::trunc) << text;
  }
  return out;
#else
  (void)uri;
  (void)max_bytes;
  return err(Code::NotSupported, "https sources are not supported (built without libcurl)");
#endif
}

grpc::Status AdminService::InferSchema(Ctx* ctx, const v1::InferSchemaRequest* req, v1::InferSchemaResponse* resp) {
  CHECK_KEY(ctx);
  fs::path path;
  bool temp = false;
  if (req->source_uri().starts_with("https://")) {
    auto p = fetch_https(req->source_uri(), 8u << 20);
    if (!p) return to_status(p.error());
    path = *p;
    temp = true;
  } else {
    auto p = resolve_file_uri(req->source_uri());
    if (!p) {
      return {p.error().code == Code::AccessDenied ? grpc::StatusCode::PERMISSION_DENIED
                                                   : grpc::StatusCode::INVALID_ARGUMENT,
              p.error().message};
    }
    path = *p;
  }
  auto schema = storage::infer_csv_schema(path, req->sample_rows() ? req->sample_rows() : 1000);
  if (temp) {
    std::error_code ec;
    fs::remove(path, ec);
  }
  if (!schema) return {grpc::StatusCode::INVALID_ARGUMENT, schema.error().message};
  for (const auto& c : *schema) {
    auto* col = resp->add_columns();
    col->set_name(c.name);
    col->set_type(to_pb(c.type));
  }
  return Status::OK;
}

// import

void AdminService::emit_progress(const std::string& job_id, std::uint64_t ds, std::uint64_t rows,
                                 const std::string& msg) {
  EngineEvent e;
  e.type = "IMPORT_PROGRESS";
  e.dataset = ds;
  e.import_job_id = job_id;
  e.rows = rows;
  e.message = msg;
  queries_.events().append(std::move(e));
}

grpc::Status AdminService::StartImport(Ctx* ctx, const v1::StartImportRequest* req, v1::ImportJob* resp) {
  CHECK_KEY(ctx);
  auto ds = catalog_.dataset(req->dataset_id());
  if (!ds) return {grpc::StatusCode::NOT_FOUND, "dataset not found"};
  if (!valid_ident(req->table())) return {grpc::StatusCode::INVALID_ARGUMENT, "table name must be a lower-case identifier"};
  if (req->columns().empty()) return {grpc::StatusCode::INVALID_ARGUMENT, "no columns"};

  catalog::TableInfo table;
  table.name = req->table();
  std::vector<storage::ColumnDef> schema;
  std::string unit;
  for (const auto& c : req->columns()) {
    auto t = from_pb(c.type());
    if (!t) return {grpc::StatusCode::INVALID_ARGUMENT, std::format("column {}: type required", c.name())};
    catalog::ColumnInfo ci;
    ci.name = c.name();
    ci.type = *t;
    ci.is_privacy_unit = c.is_privacy_unit();
    if (c.has_lower_bound()) ci.lower = c.lower_bound();
    if (c.has_upper_bound()) ci.upper = c.upper_bound();
    if (c.public_domain_size() > 0) {
      std::vector<Value> dom;
      for (const auto& v : c.public_domain()) {
        auto cv = from_pb(v, *t);
        if (!cv) return {grpc::StatusCode::INVALID_ARGUMENT, std::format("column {}: {}", c.name(), cv.error().message)};
        dom.push_back(std::move(*cv));
      }
      ci.public_domain = std::move(dom);
    }
    if (ci.is_privacy_unit) {
      if (!unit.empty()) return {grpc::StatusCode::INVALID_ARGUMENT, "more than one privacy unit column"};
      unit = ci.name;
    }
    schema.push_back({ci.name, ci.type});
    table.columns.push_back(std::move(ci));
  }

  // Source (file:// is validated now; https is downloaded by the worker).
  fs::path csv;
  const bool https = req->source_uri().starts_with("https://");
  if (https) {
#ifndef LDB_HAVE_CURL
    return {grpc::StatusCode::UNIMPLEMENTED, "https sources are not supported (built without libcurl)"};
#endif
  } else {
    auto p = resolve_file_uri(req->source_uri());
    if (!p)
      return {p.error().code == Code::AccessDenied ? grpc::StatusCode::PERMISSION_DENIED
                                                   : grpc::StatusCode::INVALID_ARGUMENT,
              p.error().message};
    csv = *p;
  }

  const auto key = std::make_pair(ds->id, table.name);
  const std::string job_id = random_uuid();
  {
    std::lock_guard lock(mu_);
    if (running_tables_.contains(key))
      return {grpc::StatusCode::FAILED_PRECONDITION, "an import of this table is already running"};
    running_tables_.insert(key);
  }
  auto release = [&] {
    std::lock_guard lock(mu_);
    running_tables_.erase(key);
  };
  if (auto r = catalog_.put_table(ds->id, table); !r) {
    release();
    return {grpc::StatusCode::INVALID_ARGUMENT, r.error().message};
  }
  if (auto r = catalog_.set_import_status(ds->id, table.name, catalog::TableInfo::ImportStatus::Running, 0); !r) {
    release();
    return to_status(r.error());
  }

  v1::ImportJob job;
  job.set_job_id(job_id);
  job.set_dataset_id(ds->id);
  job.set_table(table.name);
  job.set_state(v1::ImportJob::RUNNING);
  {
    std::lock_guard lock(mu_);
    jobs_[job_id].pb = job;
    // Reap finished workers.
    for (auto it = workers_.begin(); it != workers_.end();) {
      if (it->second->load()) {
        it->first.join();
        it = workers_.erase(it);
      } else {
        ++it;
      }
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    workers_.emplace_back(std::thread([this, job_id, csv, https, uri = req->source_uri(), id = ds->id,
                                       tname = table.name, schema, unit, shards = ds->shard_count, done] {
                            run_import(job_id, csv, https, uri, id, tname, schema, unit, shards);
                            done->store(true);
                          }),
                          done);
  }
  *resp = job;
  return Status::OK;
}

void AdminService::run_import(std::string job_id, fs::path csv, bool temp, std::string uri, std::uint64_t ds,
                              std::string table, std::vector<storage::ColumnDef> schema, std::string unit,
                              std::uint32_t shards) {
  auto finish = [&](bool ok, std::uint64_t rows, std::uint64_t rejected, std::vector<std::string> errors) {
    if (ok && opts_.on_table_imported) {
      if (auto r = opts_.on_table_imported(ds, table); !r) {
        ok = false;
        errors.insert(errors.begin(), "distributing shards to workers failed: " + r.error().message);
      }
    }
    (void)catalog_.set_import_status(ds, table,
                                     ok ? catalog::TableInfo::ImportStatus::Done : catalog::TableInfo::ImportStatus::Failed,
                                     rows);
    {
      std::lock_guard lock(mu_);
      auto& j = jobs_[job_id].pb;
      j.set_state(ok ? v1::ImportJob::DONE : v1::ImportJob::FAILED);
      j.set_rows_imported(rows);
      j.set_rows_rejected(rejected);
      for (auto& e : errors) j.add_errors(e);
      running_tables_.erase({ds, table});
    }
    if (opts_.on_catalog_changed) opts_.on_catalog_changed();
    emit_progress(job_id, ds, rows, ok ? "done" : (errors.empty() ? "failed" : errors.front()));
  };

  if (temp) {
    auto p = fetch_https(uri, 0);
    if (!p) return finish(false, 0, 0, {p.error().message});
    csv = *p;
  }

  auto last_emit = std::chrono::steady_clock::now();
  storage::ImportSpec spec{csv, schema, unit, shards, catalog_.table_dir(ds, table)};
  auto st = storage::import_csv(spec, [&](std::uint64_t bytes, std::uint64_t rows) {
    {
      std::lock_guard lock(mu_);
      auto& j = jobs_[job_id].pb;
      j.set_bytes_read(bytes);
      j.set_rows_imported(rows);
    }
    auto now = std::chrono::steady_clock::now();
    if (now - last_emit >= std::chrono::milliseconds(250)) {
      last_emit = now;
      emit_progress(job_id, ds, rows, "running");
    }
  });
  if (temp) {
    std::error_code ec;
    fs::remove(csv, ec);
  }
  if (!st) return finish(false, 0, 0, {st.error().message});
  finish(true, st->rows, st->rejected, st->errors);
}

grpc::Status AdminService::GetImportStatus(Ctx* ctx, const v1::ImportJobId* req, v1::ImportJob* resp) {
  CHECK_KEY(ctx);
  std::lock_guard lock(mu_);
  auto it = jobs_.find(req->job_id());
  if (it == jobs_.end()) return {grpc::StatusCode::NOT_FOUND, "unknown import job"};
  *resp = it->second.pb;
  return Status::OK;
}

// control-plane pushes

grpc::Status AdminService::PushAuth(Ctx* ctx, const v1::AuthSnapshot* req, v1::Ack* resp) {
  CHECK_KEY(ctx);
  AuthSnapshot snap;
  snap.version = req->version();
  for (const auto& t : req->tokens())
    snap.tokens[t.token_sha256_hex()] = {t.user_id(), t.user_name(), t.expires_at_unix()};
  for (const auto& g : req->grants()) {
    auto& set = snap.grants[g.user_id()];
    for (auto d : g.dataset_ids()) set.insert(d);
  }
  queries_.set_auth(std::move(snap));
  resp->set_ok(true);
  return Status::OK;
}

grpc::Status AdminService::PushPolicy(Ctx* ctx, const v1::PolicySnapshot* req, v1::Ack* resp) {
  CHECK_KEY(ctx);
  if (!catalog_.dataset(req->dataset_id())) return {grpc::StatusCode::NOT_FOUND, "dataset not found"};
  catalog::PolicyInfo p;
  p.max_epsilon_micro = req->max_epsilon_micro();
  p.auto_approve_epsilon_micro = req->auto_approve_epsilon_micro();
  p.default_epsilon_micro = req->default_epsilon_micro();
  p.default_delta_pico = req->default_delta_pico();
  p.max_groups = req->max_groups();
  p.max_rows = req->max_rows();
  p.version = req->version();
  if (auto r = catalog_.set_policy(req->dataset_id(), p); !r) return to_status(r.error());
  resp->set_ok(true);
  return Status::OK;
}

grpc::Status AdminService::GrantApproval(Ctx* ctx, const v1::Approval* req, v1::Ack* resp) {
  CHECK_KEY(ctx);
  queries_.add_approval({req->approval_id(), req->dataset_id(), req->user_id(), req->sql_hash(), req->expires_at_unix()});
  resp->set_ok(true);
  return Status::OK;
}

// queries

grpc::Status AdminService::ExecuteQuery(Ctx* ctx, const v1::QueryRequest* req, v1::QueryResponse* resp) {
  CHECK_KEY(ctx);
  auto session = queries_.session_for(req->user_id(), req->dataset_id());
  if (!session) {
    fill_error(session.error(), resp->mutable_error());
    return Status::OK;
  }
  apply_settings(*session, *req);

  // Propagate gRPC cancellation into the query.
  std::stop_source stop;
  std::optional<CancelWatcher> watcher(std::in_place, [ctx] { return ctx->IsCancelled(); }, stop);
  auto results = queries_.execute(*session, req->sql(), stop.get_token());
  watcher.reset();

  if (results.empty()) return Status::OK;
  auto& last = results.back();
  if (!last) {
    fill_error(last.error(), resp->mutable_error());
    return Status::OK;
  }
  auto& r = *last;
  resp->set_query_id(r.query_id);
  for (const auto& c : r.columns) {
    auto* col = resp->add_columns();
    col->set_name(c.name);
    col->set_type(to_pb(c.type));
  }
  for (const auto& row : r.rows) {
    auto* pr = resp->add_rows();
    for (const auto& v : row) to_pb(v, pr->add_values());
  }
  for (const auto& m : r.mechanisms) fill_mechanism(m, resp->add_mechanisms());
  resp->set_epsilon_spent_micro(r.eps_spent_micro);
  resp->set_delta_spent_pico(r.delta_spent_pico);
  resp->set_epsilon_remaining_micro(r.eps_remaining_micro);
  for (const auto& n : r.notices) resp->add_notices(n);
  return Status::OK;
}

grpc::Status AdminService::ExplainPrivacy(Ctx* ctx, const v1::QueryRequest* req, v1::ExplainResponse* resp) {
  CHECK_KEY(ctx);
  auto fail = [&](const Error& e) {
    fill_error(e, resp->mutable_error());
    return Status::OK;
  };
  auto session = queries_.session_for(req->user_id(), req->dataset_id());
  if (!session) return fail(session.error());
  apply_settings(*session, *req);

  auto stmt = sql::parse_one(req->sql());
  if (!stmt) return fail(stmt.error());
  const sql::SelectStmt* select = std::get_if<sql::SelectStmt>(&*stmt);
  if (!select)
    if (auto* ex = std::get_if<sql::ExplainPrivacyStmt>(&*stmt)) select = &ex->select;
  if (!select) return fail(Error{Code::InvalidArgument, "only SELECT statements can be explained", {}, {}});
  std::string canonical = sql::to_sql(*stmt);
  constexpr std::string_view kPrefix = "EXPLAIN PRIVACY ";
  if (canonical.starts_with(kPrefix)) canonical.erase(0, kPrefix.size());

  std::string hash;
  auto plan = queries_.plan_query(*session, *select, canonical, &hash);
  if (!plan) return fail(plan.error());

  for (const auto& m : plan->mechanisms) {
    auto* o = resp->add_mechanisms();
    const bool selection = m.agg_index < 0;
    o->set_mechanism(selection ? "laplace threshold" : "discrete laplace");
    o->set_aggregate(m.aggregate + " [" + m.part + "]");
    o->set_sensitivity(m.sensitivity);
    o->set_epsilon_micro(m.eps_micro);
    o->set_delta_pico(selection ? plan->cost.delta_pico : 0);
    o->set_noise_scale(m.scale.to_double());
    o->set_ci95(m.ci95);
    o->set_output_column(-1);
  }
  resp->set_epsilon_cost_micro(plan->cost.eps_micro);
  resp->set_delta_cost_pico(plan->cost.delta_pico);
  if (auto st = ledger_.state(req->dataset_id())) {
    auto rem = st->remaining();
    resp->set_epsilon_remaining_micro(rem.eps_micro);
    resp->set_delta_remaining_pico(rem.delta_pico);
  }
  if (auto ds = catalog_.dataset(req->dataset_id()))
    resp->set_requires_approval(plan->cost.eps_micro > ds->policy.auto_approve_epsilon_micro);
  resp->set_sql_hash(hash);
  if (plan->selection == privacy::SelectionMode::Threshold) resp->set_selection_threshold(plan->tau);
  return Status::OK;
}

grpc::Status AdminService::GetBudget(Ctx* ctx, const v1::DatasetRef* req, v1::Budget* resp) {
  CHECK_KEY(ctx);
  auto st = ledger_.state(req->dataset_id());
  if (!st) return {grpc::StatusCode::NOT_FOUND, "dataset not found"};
  resp->set_dataset_id(req->dataset_id());
  resp->set_epsilon_total_micro(st->total.eps_micro);
  resp->set_epsilon_spent_micro(st->spent.eps_micro);
  resp->set_epsilon_reserved_micro(st->reserved.eps_micro);
  resp->set_delta_total_pico(st->total.delta_pico);
  resp->set_delta_spent_pico(st->spent.delta_pico);
  return Status::OK;
}

grpc::Status AdminService::ClusterStatus(Ctx* ctx, const v1::Empty*, v1::ClusterStatusResponse* resp) {
  CHECK_KEY(ctx);
  auto all = catalog_.datasets();
  auto* n = resp->add_nodes();
  n->set_id("coordinator");
  n->set_role("coordinator");
  n->set_address(opts_.address);
  n->set_up(true);
  n->set_last_seen_unix_ms(now_ms());
  if (opts_.describe_cluster) {
    opts_.describe_cluster(resp);  // workers own the shards
  } else {
    std::uint32_t shards = 1;
    for (const auto& d : all) shards = std::max(shards, d->shard_count);
    for (std::uint32_t s = 0; s < shards; ++s) n->add_shards(s);
  }
  resp->set_datasets(all.size());
  resp->set_queries_total(opts_.queries_total ? opts_.queries_total() : 0);
  return Status::OK;
}

grpc::Status AdminService::StreamEvents(Ctx* ctx, const v1::EventsRequest* req, grpc::ServerWriter<v1::EngineEvent>* w) {
  CHECK_KEY(ctx);
  std::uint64_t cursor = req->after_seq();
  // The reader is ahead of us, so our log is younger than its cursor: someone replaced the data
  // directory. Send everything from the start. The reader may see an event twice and drops
  // duplicates by query/approval id, but a skipped event would be gone for good.
  if (cursor >= queries_.events().next_seq()) cursor = 0;
  while (!ctx->IsCancelled()) {
    auto evs = queries_.events().read_after(cursor, std::chrono::seconds(1));
    for (const auto& e : evs) {
      v1::EngineEvent pb;
      fill_event(e, &pb);
      if (!w->Write(pb)) return Status::OK;
      cursor = e.seq;
    }
  }
  return Status::OK;
}

}  // namespace ldb::server
