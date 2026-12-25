#include "server/metrics.h"

#include <format>

namespace ldb::server {

namespace {
std::string esc(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '\\' || c == '"') o += '\\';
    if (c == '\n') { o += "\\n"; continue; }
    o += c;
  }
  return o;
}
}  // namespace

Metrics::Metrics(catalog::Catalog& c, privacy::BudgetLedger& l, QueryService& q) : catalog_(c), ledger_(l), queries_(q) {}

Metrics::~Metrics() { stop(); }

Result<std::uint16_t> Metrics::start(const std::string& host, std::uint16_t port) {
  asio::error_code ec;
  auto addr = asio::ip::make_address(host, ec);
  if (ec) return err(Code::InvalidArgument, "invalid metrics host");
  acceptor_ = std::make_unique<asio::ip::tcp::acceptor>(io_);
  asio::ip::tcp::endpoint ep(addr, port);
  acceptor_->open(ep.protocol(), ec);
  if (!ec) acceptor_->set_option(asio::socket_base::reuse_address(true), ec);
  if (!ec) acceptor_->bind(ep, ec);
  if (!ec) acceptor_->listen(16, ec);
  if (ec) return err(Code::IoError, "metrics listen failed: " + ec.message());
  const auto bound = acceptor_->local_endpoint().port();
  accept();
  io_thread_ = std::thread([this] { io_.run(); });
  tail_thread_ = std::thread([this] { tail(); });
  return bound;
}

void Metrics::stop() {
  if (stopping_.exchange(true)) return;
  io_.stop();
  if (io_thread_.joinable()) io_thread_.join();
  if (tail_thread_.joinable()) tail_thread_.join();
}

void Metrics::tail() {
  std::uint64_t cursor = 0;
  while (!stopping_) {
    for (const auto& e : queries_.events().read_after(cursor, std::chrono::milliseconds(200))) {
      cursor = e.seq;
      bool timed = false;
      if (e.type == "QUERY_EXECUTED") { ++executed_; timed = true; }
      else if (e.type == "QUERY_REJECTED") ++rejected_;
      else if (e.type == "QUERY_FAILED") { ++failed_; timed = true; }
      if (!timed) continue;
      const double s = double(e.duration_ms) / 1000.0;
      std::size_t i = 0;
      while (i < kBuckets.size() && s > kBuckets[i]) ++i;
      ++hist_[i];
      ++hist_count_;
      hist_sum_ms_ += static_cast<std::uint64_t>(std::max<std::int64_t>(0, e.duration_ms));
    }
  }
}

std::string Metrics::render() const {
  std::string o;
  o += "# HELP ldb_queries_total Queries by outcome.\n# TYPE ldb_queries_total counter\n";
  o += std::format("ldb_queries_total{{status=\"executed\"}} {}\n", executed_.load());
  o += std::format("ldb_queries_total{{status=\"rejected\"}} {}\n", rejected_.load());
  o += std::format("ldb_queries_total{{status=\"failed\"}} {}\n", failed_.load());
  o += "# HELP ldb_query_duration_seconds Query duration.\n# TYPE ldb_query_duration_seconds histogram\n";
  std::uint64_t cum = 0;
  for (std::size_t i = 0; i < kBuckets.size(); ++i) {
    cum += hist_[i];
    o += std::format("ldb_query_duration_seconds_bucket{{le=\"{}\"}} {}\n", kBuckets[i], cum);
  }
  cum += hist_[kBuckets.size()];
  o += std::format("ldb_query_duration_seconds_bucket{{le=\"+Inf\"}} {}\n", cum);
  o += std::format("ldb_query_duration_seconds_sum {}\n", double(hist_sum_ms_.load()) / 1000.0);
  o += std::format("ldb_query_duration_seconds_count {}\n", hist_count_.load());

  auto dss = catalog_.datasets();
  o += "# HELP ldb_datasets Number of datasets.\n# TYPE ldb_datasets gauge\n";
  o += std::format("ldb_datasets {}\n", dss.size());
  o += "# HELP ldb_budget_remaining_epsilon Remaining epsilon per dataset.\n# TYPE ldb_budget_remaining_epsilon gauge\n";
  std::string spent;
  for (const auto& d : dss) {
    auto st = ledger_.state(d->id);
    if (!st) continue;
    o += std::format("ldb_budget_remaining_epsilon{{dataset=\"{}\"}} {}\n", esc(d->name), double(st->remaining().eps_micro) / 1e6);
    spent += std::format("ldb_budget_spent_epsilon{{dataset=\"{}\"}} {}\n", esc(d->name), double(st->spent.eps_micro) / 1e6);
  }
  o += "# HELP ldb_budget_spent_epsilon Spent epsilon per dataset.\n# TYPE ldb_budget_spent_epsilon gauge\n" + spent;
  return o;
}

void Metrics::accept() {
  auto sock = std::make_shared<asio::ip::tcp::socket>(io_);
  acceptor_->async_accept(*sock, [this, sock](asio::error_code ec) {
    if (ec) return;
    handle(sock);
    accept();
  });
}

void Metrics::handle(std::shared_ptr<asio::ip::tcp::socket> sock) {
  auto buf = std::make_shared<asio::streambuf>(8192);
  asio::async_read_until(*sock, *buf, "\r\n\r\n", [this, sock, buf](asio::error_code ec, std::size_t) {
    if (ec) return;
    std::istream in(buf.get());
    std::string method, target;
    in >> method >> target;
    std::string status = "404 Not Found", body = "not found\n", ctype = "text/plain";
    if (method == "GET" && target == "/metrics") {
      status = "200 OK";
      body = render();
      ctype = "text/plain; version=0.0.4; charset=utf-8";
    } else if (method == "GET" && target == "/healthz") {
      status = "200 OK";
      body = "ok";
    }
    auto resp = std::make_shared<std::string>(std::format(
        "HTTP/1.1 {}\r\nContent-Type: {}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}", status, ctype, body.size(), body));
    asio::async_write(*sock, asio::buffer(*resp), [sock, resp](asio::error_code, std::size_t) {
      asio::error_code ig;
      sock->shutdown(asio::ip::tcp::socket::shutdown_both, ig);
    });
  });
}

}  // namespace ldb::server
