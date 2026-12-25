// laplaced: LaplaceDB coordinator (PostgreSQL protocol + EngineAdmin gRPC + Prometheus metrics).

#include <grpcpp/grpcpp.h>

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstdio>
#include <format>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>

#include <unistd.h>

#include "catalog/catalog.h"
#include "common/fs.h"
#include "net/pg_server.h"
#include "privacy/budget_ledger.h"
#include "server/admin_service.h"
#include "server/metrics.h"
#include "server/query_service.h"
#include "dist/cluster.h"
#include "dist/worker_service.h"

namespace {
// The control plane and the coordinator ping every 30 s, even on idle streams. By default a
// gRPC server puts up with one such ping per 5 min and answers the rest with GOAWAY
// ENHANCE_YOUR_CALM. That kept killing our event stream.
void allow_client_keepalive(grpc::ServerBuilder& b) {
  b.AddChannelArgument(GRPC_ARG_HTTP2_MIN_RECV_PING_INTERVAL_WITHOUT_DATA_MS, 10'000);
  b.AddChannelArgument(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, 1);
}
}  // namespace

namespace {

using nlohmann::json;

void log(const char* level, const std::string& msg, json extra = json::object()) {
  json j = {{"ts", std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now()))},
            {"level", level},
            {"msg", msg}};
  for (auto& [k, v] : extra.items()) j[k] = v;
  std::cerr << j.dump() << std::endl;
}

struct Config {
  std::string data_dir = "./data";
  std::string pg_host = "0.0.0.0";
  int pg_port = 5433;
  std::string grpc_addr = "0.0.0.0:50051";
  int metrics_port = 9187;
  std::string engine_key;
  std::string import_root;
  unsigned threads = 0;
  std::string role = "coordinator";
  std::string dev_auth;
  bool insecure_dev = false;
  std::string workers;   // coordinator: comma-separated worker gRPC addresses (SPEC §9)
  std::string node_id;   // worker: name reported in Health
};

const char* kUsage =
    "usage: laplaced [--data-dir D] [--pg-host H] [--pg-port P] [--grpc-addr A] [--metrics-port P]\n"
    "                [--engine-key K] [--insecure-dev] [--import-root D] [--threads N]\n"
    "                [--role coordinator|worker] [--workers H:P,H:P] [--node-id ID] [--dev-auth FILE]\n"
    "env fallbacks: LDB_DATA_DIR LDB_PG_HOST LDB_PG_PORT LDB_GRPC_ADDR LDB_METRICS_PORT LDB_ENGINE_KEY\n"
    "               LDB_IMPORT_ROOT LDB_THREADS LDB_ROLE LDB_DEV_AUTH LDB_WORKERS LDB_NODE_ID\n";

bool parse_args(int argc, char** argv, Config& c) {
  auto env = [](const char* n) -> std::optional<std::string> {
    const char* v = std::getenv(n);
    if (v && *v) return std::string(v);
    return std::nullopt;
  };
  if (auto v = env("LDB_DATA_DIR")) c.data_dir = *v;
  if (auto v = env("LDB_PG_HOST")) c.pg_host = *v;
  if (auto v = env("LDB_PG_PORT")) c.pg_port = std::atoi(v->c_str());
  if (auto v = env("LDB_GRPC_ADDR")) c.grpc_addr = *v;
  if (auto v = env("LDB_METRICS_PORT")) c.metrics_port = std::atoi(v->c_str());
  if (auto v = env("LDB_ENGINE_KEY")) c.engine_key = *v;
  if (auto v = env("LDB_IMPORT_ROOT")) c.import_root = *v;
  if (auto v = env("LDB_THREADS")) c.threads = unsigned(std::atoi(v->c_str()));
  if (auto v = env("LDB_ROLE")) c.role = *v;
  if (auto v = env("LDB_WORKERS")) c.workers = *v;
  if (auto v = env("LDB_NODE_ID")) c.node_id = *v;
  if (auto v = env("LDB_DEV_AUTH")) c.dev_auth = *v;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto val = [&]() -> std::optional<std::string> {
      if (i + 1 >= argc) return std::nullopt;
      return std::string(argv[++i]);
    };
    if (a == "--insecure-dev") { c.insecure_dev = true; continue; }
    if (a == "--help" || a == "-h") { std::cout << kUsage; std::exit(0); }
    auto v = val();
    if (!v) { std::cerr << "missing value for " << a << "\n" << kUsage; return false; }
    if (a == "--data-dir") c.data_dir = *v;
    else if (a == "--pg-host") c.pg_host = *v;
    else if (a == "--pg-port") c.pg_port = std::atoi(v->c_str());
    else if (a == "--grpc-addr") c.grpc_addr = *v;
    else if (a == "--metrics-port") c.metrics_port = std::atoi(v->c_str());
    else if (a == "--engine-key") c.engine_key = *v;
    else if (a == "--import-root") c.import_root = *v;
    else if (a == "--threads") c.threads = unsigned(std::atoi(v->c_str()));
    else if (a == "--role") c.role = *v;
    else if (a == "--workers") c.workers = *v;
    else if (a == "--node-id") c.node_id = *v;
    else if (a == "--dev-auth") c.dev_auth = *v;
    else { std::cerr << "unknown flag " << a << "\n" << kUsage; return false; }
  }
  return true;
}

std::mutex g_mu;
std::condition_variable g_cv;
bool g_quit = false;

// Worker node: Worker gRPC service + a minimal /healthz and /metrics endpoint.
int run_worker(const Config& cfg) {
  using namespace ldb;
  std::error_code fec;
  std::filesystem::create_directories(cfg.data_dir, fec);
  // Name for the cluster view: --node-id / LDB_NODE_ID, else the host name. The bind address is
  // no good here, 0.0.0.0:50051 could be any of the workers.
  std::string node_id = cfg.node_id;
  if (node_id.empty()) {
    char host[256] = {};
    node_id = ::gethostname(host, sizeof host - 1) == 0 && host[0] ? std::string(host) : cfg.grpc_addr;
  }
  dist::WorkerOptions wo{cfg.data_dir, cfg.engine_key, cfg.insecure_dev, node_id, cfg.threads};
  auto worker = dist::WorkerService::open(wo);
  if (!worker) { log("error", "cannot open worker: " + worker.error().message); return 1; }
  grpc::ServerBuilder builder;
  int grpc_port = 0;
  builder.SetMaxReceiveMessageSize(64 * 1024 * 1024);
  allow_client_keepalive(builder);
  builder.AddListeningPort(cfg.grpc_addr, grpc::InsecureServerCredentials(), &grpc_port);
  builder.RegisterService(worker->get());
  auto server = builder.BuildAndStart();
  if (!server || grpc_port == 0) { log("error", "cannot start worker gRPC on " + cfg.grpc_addr); return 1; }
  log("info", "worker listening", {{"addr", cfg.grpc_addr}, {"port", grpc_port}, {"node", wo.node_id}});

  asio::io_context io;
  asio::ip::tcp::acceptor http(io);
  asio::error_code ec;
  http.open(asio::ip::tcp::v4(), ec);
  http.set_option(asio::socket_base::reuse_address(true), ec);
  http.bind({asio::ip::make_address(cfg.pg_host, ec), std::uint16_t(cfg.metrics_port)}, ec);
  if (!ec) http.listen(16, ec);
  if (ec) log("warn", "worker metrics endpoint disabled: " + ec.message());
  std::function<void()> accept = [&] {
    http.async_accept([&](asio::error_code aec, asio::ip::tcp::socket sock) {
      if (aec) return;
      char buf[1024];
      asio::error_code rec;
      const std::size_t n = sock.read_some(asio::buffer(buf), rec);
      const std::string req(buf, n);
      std::string body, status = "200 OK";
      if (req.starts_with("GET /healthz")) body = "ok\n";
      else if (req.starts_with("GET /metrics")) body = "# TYPE ldb_worker_up gauge\nldb_worker_up 1\n";
      else { status = "404 Not Found"; body = "not found\n"; }
      const std::string resp = "HTTP/1.1 " + status + "\r\nContent-Type: text/plain; version=0.0.4\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
      asio::write(sock, asio::buffer(resp), rec);
      accept();
    });
  };
  if (!ec) accept();
  asio::signal_set signals(io, SIGINT, SIGTERM);
  signals.async_wait([&](const asio::error_code&, int sig) {
    log("info", "signal received, shutting down", {{"signal", sig}});
    http.close();
    io.stop();
  });
  io.run();
  server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  server->Wait();
  log("info", "bye");
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  using namespace ldb;
  Config cfg;
  if (!parse_args(argc, argv, cfg)) return 2;
  if (cfg.role != "coordinator" && cfg.role != "worker") {
    std::cerr << "unsupported --role '" << cfg.role << "': use coordinator or worker\n";
    return 2;
  }
  if (cfg.engine_key.empty() && !cfg.insecure_dev) {
    std::cerr << "--engine-key (or LDB_ENGINE_KEY) is required unless --insecure-dev is given\n";
    return 2;
  }
  if (cfg.insecure_dev) log("warn", "running with --insecure-dev: gRPC calls are NOT authenticated");
  if (cfg.role == "worker") return run_worker(cfg);

  std::error_code fec;
  std::filesystem::create_directories(cfg.data_dir, fec);
  auto catalog = catalog::Catalog::open(cfg.data_dir);
  if (!catalog) { log("error", "cannot open catalog: " + catalog.error().message); return 1; }
  auto ledger = privacy::BudgetLedger::open(std::filesystem::path(cfg.data_dir) / "ledger.wal");
  if (!ledger) { log("error", "cannot open ledger: " + ledger.error().message); return 1; }
  for (const auto& ds : (*catalog)->datasets()) {
    if (!(*ledger)->state(ds->id)) {
      if (auto r = (*ledger)->set_total(ds->id, ds->total); !r) {
        log("error", "cannot set ledger total: " + r.error().message);
        return 1;
      }
      log("info", "ledger total initialised", {{"dataset", ds->name}});
    }
  }
  log("info", "storage opened", {{"data_dir", cfg.data_dir},
                                 {"datasets", (*catalog)->datasets().size()},
                                 {"ledger_records", (*ledger)->recovered_records()}});

  std::unique_ptr<dist::Cluster> cluster;
  if (!cfg.workers.empty()) {
    std::vector<std::string> addrs;
    for (std::size_t b = 0, e; b <= cfg.workers.size(); b = e + 1) {
      e = cfg.workers.find(',', b);
      if (e == std::string::npos) e = cfg.workers.size();
      if (e > b) addrs.push_back(cfg.workers.substr(b, e - b));
    }
    cluster = std::make_unique<dist::Cluster>(**catalog, addrs, cfg.engine_key);
    log("info", "distributed mode", {{"workers", addrs.size()}});
    if (auto r = cluster->push_catalog(); !r) log("warn", "initial catalog push failed: " + r.error().message);
  }
  server::QueryService service(**catalog, **ledger, server::QueryServiceOptions{cfg.threads, cluster.get()});
  if (auto r = service.events().open_file(std::filesystem::path(cfg.data_dir) / "events.jsonl"); !r) {
    log("error", "cannot open event log: " + r.error().message);
    return 1;
  }

  if (!cfg.dev_auth.empty()) {
    auto text = read_text_file(cfg.dev_auth);
    if (!text) { log("error", "cannot read --dev-auth: " + text.error().message); return 1; }
    auto j = json::parse(*text, nullptr, false);
    if (j.is_discarded()) { log("error", "--dev-auth is not valid JSON"); return 1; }
    server::AuthSnapshot snap;
    for (const auto& t : j.value("tokens", json::array()))
      snap.tokens[server::sha256_hex(t.value("token", ""))] = {t.value("user_id", ""), t.value("user_name", ""),
                                                               t.value("expires_at", std::int64_t(4'000'000'000))};
    for (const auto& [user, ids] : j.value("grants", json::object()).items())
      for (const auto& id : ids) snap.grants[user].insert(id.get<std::uint64_t>());
    snap.version = 0;
    service.set_auth(std::move(snap));
    log("info", "dev auth applied");
  }

  asio::io_context io;
  auto guard = asio::make_work_guard(io);
  net::PgServer::Options po;
  po.host = cfg.pg_host;
  po.port = std::uint16_t(cfg.pg_port);
  if (cfg.threads) po.worker_threads = cfg.threads;
  net::PgServer pg(io, service, po);
  std::vector<std::thread> io_threads;
  for (int i = 0; i < 2; ++i) io_threads.emplace_back([&] { io.run(); });
  auto pg_port = pg.start();
  if (!pg_port) {
    log("error", "pg server: " + pg_port.error().message);
    guard.reset(); io.stop();
    for (auto& t : io_threads) t.join();
    return 1;
  }
  log("info", "postgres protocol listening", {{"host", cfg.pg_host}, {"port", *pg_port}});

  server::Metrics metrics(**catalog, **ledger, service);
  auto mport = metrics.start(cfg.pg_host, std::uint16_t(cfg.metrics_port));
  if (!mport) log("error", "metrics: " + mport.error().message);
  else log("info", "metrics listening", {{"port", *mport}});

  server::AdminOptions ao;
  ao.engine_key = cfg.engine_key;
  ao.insecure = cfg.insecure_dev;
  ao.import_root = cfg.import_root;
  ao.data_dir = cfg.data_dir;
  ao.address = cfg.grpc_addr;
  ao.queries_total = [&] { return metrics.queries_total(); };
  if (cluster) {
    ao.on_table_imported = [&](std::uint64_t ds, const std::string& table) { return cluster->push_table(ds, table); };
    ao.on_catalog_changed = [&] {
      if (auto r = cluster->push_catalog(); !r) log("warn", "catalog push failed: " + r.error().message);
    };
    ao.describe_cluster = [&](laplacedb::v1::ClusterStatusResponse* resp) { cluster->describe(resp); };
  }
  server::AdminService admin(**catalog, **ledger, service, ao);
  grpc::ServerBuilder builder;
  int grpc_port = 0;
  allow_client_keepalive(builder);
  builder.AddListeningPort(cfg.grpc_addr, grpc::InsecureServerCredentials(), &grpc_port);
  builder.RegisterService(&admin);
  auto grpc_server = builder.BuildAndStart();
  if (!grpc_server || grpc_port == 0) {
    log("error", "cannot start gRPC server on " + cfg.grpc_addr);
    pg.stop(); metrics.stop(); guard.reset(); io.stop();
    for (auto& t : io_threads) t.join();
    return 1;
  }
  log("info", "grpc listening", {{"addr", cfg.grpc_addr}, {"port", grpc_port}});

  asio::signal_set signals(io, SIGINT, SIGTERM);
  signals.async_wait([](const asio::error_code&, int sig) {
    log("info", "signal received, shutting down", {{"signal", sig}});
    std::lock_guard lock(g_mu);
    g_quit = true;
    g_cv.notify_all();
  });
  {
    std::unique_lock lock(g_mu);
    g_cv.wait(lock, [] { return g_quit; });
  }

  grpc_server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  grpc_server->Wait();
  pg.stop();
  metrics.stop();
  guard.reset();
  io.stop();
  for (auto& t : io_threads) t.join();
  log("info", "bye");
  return 0;
}
