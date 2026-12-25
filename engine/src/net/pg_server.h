#pragma once

// PostgreSQL v3 server (SPEC §8). One asio coroutine per connection on the caller's
// io_context, while queries run on a separate thread pool.

#include <asio.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <set>
#include <stop_token>
#include <string>
#include <unordered_map>

#include "common/result.h"
#include "server/query_handler.h"

namespace ldb::net {

class PgServer {
 public:
  struct Options {
    std::string host = "127.0.0.1";
    std::uint16_t port = 5432;  // 0 = ephemeral
    unsigned worker_threads = 4;
    std::size_t max_connections = 100;
  };

  PgServer(asio::io_context& io, server::QueryHandler& handler, Options opts);
  ~PgServer();
  PgServer(const PgServer&) = delete;
  PgServer& operator=(const PgServer&) = delete;

  // Binds, listens and spawns the accept loop. Returns the bound port.
  Result<std::uint16_t> start();
  // Stops accepting, cancels running queries, closes connections and waits a limited time for
  // the coroutines to finish. Keep the io_context running meanwhile, or they never will.
  void stop();

 private:
  class Connection;

  asio::awaitable<void> accept_loop();
  asio::awaitable<void> run_connection(asio::ip::tcp::socket sock);

  // Cancel registry.
  void register_backend(std::int32_t pid, std::int32_t secret);
  void unregister_backend(std::int32_t pid);
  std::stop_token begin_query(std::int32_t pid);  // fresh stop_source for the next query
  void cancel_backend(std::int32_t pid, std::int32_t secret);

  void track_socket(asio::ip::tcp::socket* s);
  void untrack_socket(asio::ip::tcp::socket* s);

  asio::io_context& io_;
  server::QueryHandler& handler_;
  Options opts_;
  asio::thread_pool pool_;
  asio::ip::tcp::acceptor acceptor_;

  struct Backend {
    std::int32_t secret = 0;
    std::stop_source stop;
  };
  std::mutex mu_;
  std::condition_variable cv_;
  std::unordered_map<std::int32_t, Backend> backends_;
  std::set<asio::ip::tcp::socket*> sockets_;
  std::size_t live_ = 0;           // running connection coroutines
  std::atomic<std::size_t> sessions_{0};  // authenticated/admitted connections
  std::atomic<std::int32_t> next_pid_{1};
  std::atomic<bool> started_{false};
  std::atomic<bool> stopping_{false};
};

}  // namespace ldb::net
