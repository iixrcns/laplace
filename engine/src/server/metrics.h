#pragma once

// Tiny HTTP/1.1 server on Asio with GET /metrics for Prometheus and GET /healthz (SPEC §13).

#include <asio.hpp>

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include "catalog/catalog.h"
#include "common/result.h"
#include "privacy/budget_ledger.h"
#include "server/query_service.h"

namespace ldb::server {

class Metrics {
 public:
  Metrics(catalog::Catalog& catalog, privacy::BudgetLedger& ledger, QueryService& queries);
  ~Metrics();

  // Starts the event tailer and the HTTP listener; returns the bound port (0 = ephemeral).
  Result<std::uint16_t> start(const std::string& host, std::uint16_t port);
  void stop();

  std::uint64_t queries_total() const { return executed_ + rejected_ + failed_; }
  // Prometheus text format 0.0.4.
  std::string render() const;

 private:
  void tail();
  void accept();
  void handle(std::shared_ptr<asio::ip::tcp::socket> sock);

  static constexpr std::array<double, 9> kBuckets = {.005, .01, .05, .1, .5, 1, 2, 5, 10};

  catalog::Catalog& catalog_;
  privacy::BudgetLedger& ledger_;
  QueryService& queries_;

  std::atomic<std::uint64_t> executed_{0}, rejected_{0}, failed_{0};
  std::array<std::atomic<std::uint64_t>, kBuckets.size() + 1> hist_{};  // per-bucket (non-cumulative), last = +Inf
  std::atomic<std::uint64_t> hist_count_{0};
  std::atomic<std::uint64_t> hist_sum_ms_{0};

  asio::io_context io_;
  std::unique_ptr<asio::ip::tcp::acceptor> acceptor_;
  std::thread io_thread_, tail_thread_;
  std::atomic<bool> stopping_{false};
};

}  // namespace ldb::server
