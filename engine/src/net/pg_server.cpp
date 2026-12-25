#include "net/pg_server.h"

#include <sodium.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <iostream>
#include <map>
#include <optional>
#include <type_traits>

#include "net/pg_messages.h"

namespace ldb::net {

using asio::ip::tcp;
using asio::use_awaitable;

namespace {

const auto as_tuple_await = asio::as_tuple(asio::use_awaitable);
constexpr std::size_t kFlushThreshold = 64 * 1024;

// Looks for a $n parameter outside literals, quoted identifiers and comments.
// We don't support query parameters, so this is how we catch them.
bool has_parameter_ref(std::string_view s) {
  for (std::size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (c == '\'' || c == '"') {
      for (++i; i < s.size() && s[i] != c; ++i) {
      }
    } else if (c == '-' && i + 1 < s.size() && s[i + 1] == '-') {
      while (i < s.size() && s[i] != '\n') ++i;
    } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') {
      auto end = s.find("*/", i + 2);
      if (end == std::string_view::npos) return false;
      i = end + 1;
    } else if (c == '$' && i + 1 < s.size() && std::isdigit(static_cast<unsigned char>(s[i + 1]))) {
      return true;
    }
  }
  return false;
}

bool blank(std::string_view s) {
  for (char c : s)
    if (!std::isspace(static_cast<unsigned char>(c)) && c != ';') return false;
  return true;
}

}  // namespace

class PgServer::Connection {
 public:
  Connection(PgServer& s, tcp::socket sock) : s_(s), sock_(std::move(sock)) { s_.track_socket(&sock_); }
  ~Connection() {
    if (registered_) s_.unregister_backend(pid_);
    if (admitted_) s_.sessions_.fetch_sub(1);
    s_.untrack_socket(&sock_);
  }
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  asio::awaitable<void> run();

 private:
  enum class ReadStatus { Ok, Eof, Bad };
  enum class Action { Continue, Close };

  // Moves a blocking call to the worker pool and comes back on the io executor.
  template <class F>
  auto on_pool(F f) -> asio::awaitable<std::invoke_result_t<F&>> {
    using R = std::invoke_result_t<F&>;
    co_return co_await asio::co_spawn(
        s_.pool_, [f = std::move(f)]() mutable -> asio::awaitable<R> { co_return f(); }, use_awaitable);
  }

  asio::awaitable<bool> flush() {
    if (out_.empty()) co_return true;
    auto [ec, n] = co_await asio::async_write(sock_, asio::buffer(out_), as_tuple_await);
    (void)n;
    out_.clear();
    co_return !ec;
  }

  asio::awaitable<ReadStatus> read_frame(bool startup, char& type, std::string& body);
  asio::awaitable<void> fatal(std::string_view sqlstate, std::string_view msg, std::string_view hint = {}) {
    out_ += pg::error_response("FATAL", sqlstate, msg, hint);
    co_await flush();
  }

  asio::awaitable<bool> startup_phase();
  asio::awaitable<Action> handle(char type, const std::string& body);
  asio::awaitable<Action> simple_query(const std::string& body);
  asio::awaitable<void> emit_results(std::vector<Result<server::StatementResult>>& rs, bool with_desc,
                                     bool& failed);
  asio::awaitable<void> describe_sql(const std::string& sql, bool want_params, bool& failed);

  void ext_error(std::string_view sqlstate, std::string_view msg, std::string_view hint = {}) {
    out_ += pg::error_response("ERROR", sqlstate, msg, hint);
    skip_ = true;
  }
  void ext_error(const Error& e) { ext_error(sqlstate(e.code), e.message, e.hint); }

  PgServer& s_;
  tcp::socket sock_;
  std::string out_;
  server::Session session_;
  std::int32_t pid_ = 0;
  bool registered_ = false;
  bool admitted_ = false;
  bool skip_ = false;  // discarding extended-protocol messages until Sync
  std::map<std::string, std::string> statements_;  // name -> sql
  std::map<std::string, std::string> portals_;     // name -> sql
};

asio::awaitable<PgServer::Connection::ReadStatus> PgServer::Connection::read_frame(bool startup, char& type,
                                                                                    std::string& body) {
  std::uint32_t len = 0;
  if (startup) {
    char hdr[4];
    auto [ec, n] = co_await asio::async_read(sock_, asio::buffer(hdr), as_tuple_await);
    (void)n;
    if (ec) co_return ReadStatus::Eof;
    for (char c : hdr) len = (len << 8) | static_cast<std::uint8_t>(c);
    if (len < 8 || len > pg::kMaxStartupLen) co_return ReadStatus::Bad;
  } else {
    char hdr[5];
    auto [ec, n] = co_await asio::async_read(sock_, asio::buffer(hdr), as_tuple_await);
    (void)n;
    if (ec) co_return ReadStatus::Eof;
    type = hdr[0];
    for (int i = 1; i < 5; ++i) len = (len << 8) | static_cast<std::uint8_t>(hdr[i]);
    if (len < 4 || len - 4 > pg::kMaxMessageLen) co_return ReadStatus::Bad;
  }
  body.resize(len - 4);
  if (!body.empty()) {
    auto [ec, n] = co_await asio::async_read(sock_, asio::buffer(body), as_tuple_await);
    (void)n;
    if (ec) co_return ReadStatus::Eof;
  }
  co_return ReadStatus::Ok;
}

// Everything before the first query: SSL/GSS negotiation, cancel requests, startup, auth.
// True means the client can start sending queries.
asio::awaitable<bool> PgServer::Connection::startup_phase() {
  std::string body;
  char type = 0;
  pg::StartupMessage startup;
  for (;;) {
    auto st = co_await read_frame(true, type, body);
    if (st == ReadStatus::Eof) co_return false;
    if (st == ReadStatus::Bad) {
      co_await fatal("08P01", "invalid length of startup packet");
      co_return false;
    }
    auto pkt = pg::decode_startup(body);
    if (!pkt) {
      co_await fatal("08P01", pkt.error().message);
      co_return false;
    }
    if (std::holds_alternative<pg::SslRequest>(*pkt) || std::holds_alternative<pg::GssEncRequest>(*pkt)) {
      out_ = "N";
      if (!co_await flush()) co_return false;
      continue;
    }
    if (auto* c = std::get_if<pg::CancelRequest>(&*pkt)) {
      s_.cancel_backend(c->pid, c->secret);
      co_return false;  // cancel connections get no reply
    }
    startup = std::move(std::get<pg::StartupMessage>(*pkt));
    break;
  }

  if (s_.stopping_) {
    co_await fatal("57P01", "the database system is shutting down");
    co_return false;
  }
  if (s_.sessions_.fetch_add(1) >= s_.opts_.max_connections) {
    s_.sessions_.fetch_sub(1);
    co_await fatal("53300", "too many connections");
    co_return false;
  }
  admitted_ = true;

  out_ += pg::auth_cleartext_password();
  if (!co_await flush()) co_return false;
  auto st = co_await read_frame(false, type, body);
  if (st == ReadStatus::Eof) co_return false;
  if (st == ReadStatus::Bad || type != 'p') {
    co_await fatal("08P01", "expected password response");
    co_return false;
  }
  auto password = pg::decode_password(body);
  if (!password) {
    co_await fatal("08P01", password.error().message);
    co_return false;
  }
  auto user = startup.user();
  auto database = startup.database();
  auto auth = co_await on_pool([&] { return s_.handler_.authenticate(user, database, *password); });
  if (!auth) {
    co_await fatal(sqlstate(auth.error().code), auth.error().message, auth.error().hint);
    co_return false;
  }
  session_ = std::move(*auth);

  pid_ = s_.next_pid_.fetch_add(1);
  std::int32_t secret = 0;
  randombytes_buf(&secret, sizeof secret);
  s_.register_backend(pid_, secret);
  registered_ = true;

  auto app = startup.params.find("application_name");
  out_ += pg::auth_ok();
  out_ += pg::parameter_status("server_version", "16.0 (LaplaceDB)");
  out_ += pg::parameter_status("server_encoding", "UTF8");
  out_ += pg::parameter_status("client_encoding", "UTF8");
  out_ += pg::parameter_status("DateStyle", "ISO, MDY");
  out_ += pg::parameter_status("integer_datetimes", "on");
  out_ += pg::parameter_status("standard_conforming_strings", "on");
  out_ += pg::parameter_status("TimeZone", "UTC");
  out_ += pg::parameter_status("application_name", app == startup.params.end() ? "" : app->second);
  out_ += pg::backend_key_data(pid_, secret);
  out_ += pg::ready_for_query('I');
  co_return co_await flush();
}

asio::awaitable<void> PgServer::Connection::run() {
  if (!co_await startup_phase()) co_return;
  std::string body;
  char type = 0;
  for (;;) {
    auto st = co_await read_frame(false, type, body);
    if (st == ReadStatus::Eof) co_return;
    if (st == ReadStatus::Bad) {
      co_await fatal("08P01", "invalid message length");
      co_return;
    }
    auto action = co_await handle(type, body);
    if (action == Action::Close) {
      co_await flush();
      co_return;
    }
    if (type == 'Q' || type == 'S' || type == 'H' || skip_ || out_.size() >= kFlushThreshold) {
      if (!co_await flush()) co_return;
    }
  }
}

asio::awaitable<void> PgServer::Connection::emit_results(std::vector<Result<server::StatementResult>>& rs,
                                                         bool with_desc, bool& failed) {
  for (auto& r : rs) {
    if (!r) {
      out_ += pg::error_response("ERROR", sqlstate(r.error().code), r.error().message, r.error().hint);
      failed = true;
      co_return;
    }
    for (const auto& n : r->notices) out_ += pg::notice_response(n);
    if (with_desc && !r->columns.empty()) out_ += pg::row_description(r->columns);
    for (const auto& row : r->rows) {
      out_ += pg::data_row(row);
      if (out_.size() >= kFlushThreshold && !co_await flush()) {
        failed = true;  // client gone; the read loop will notice
        co_return;
      }
    }
    out_ += pg::command_complete(r->command_tag);
  }
}

asio::awaitable<PgServer::Connection::Action> PgServer::Connection::simple_query(const std::string& body) {
  auto q = pg::decode_query(body);
  if (!q) {
    co_await fatal("08P01", q.error().message);
    co_return Action::Close;
  }
  auto stop = s_.begin_query(pid_);
  auto results = co_await on_pool([&] { return s_.handler_.execute(session_, *q, stop); });
  if (results.empty()) {
    out_ += pg::empty_query_response();
  } else {
    bool failed = false;
    co_await emit_results(results, true, failed);
  }
  out_ += pg::ready_for_query('I');
  co_return Action::Continue;
}

asio::awaitable<void> PgServer::Connection::describe_sql(const std::string& sql, bool want_params,
                                                         bool& failed) {
  if (want_params) out_ += pg::parameter_description();
  if (blank(sql)) {
    out_ += pg::no_data();
    co_return;
  }
  s_.begin_query(pid_);
  auto cols = co_await on_pool([&] { return s_.handler_.describe(session_, sql); });
  if (!cols) {
    ext_error(cols.error());
    failed = true;
    co_return;
  }
  out_ += cols->empty() ? pg::no_data() : pg::row_description(*cols);
}

asio::awaitable<PgServer::Connection::Action> PgServer::Connection::handle(char type, const std::string& body) {
  if (type == 'X') co_return Action::Close;
  if (type == 'S') {  // Sync
    skip_ = false;
    out_ += pg::ready_for_query('I');
    co_return Action::Continue;
  }
  auto bad = [&](const Error& e) -> Action {
    out_ += pg::error_response("FATAL", "08P01", e.message);
    return Action::Close;
  };
  if (skip_) co_return Action::Continue;  // after an error: discard until Sync

  switch (type) {
    case 'Q':
      co_return co_await simple_query(body);
    case 'P': {
      auto m = pg::decode_parse(body);
      if (!m) co_return bad(m.error());
      if (has_parameter_ref(m->sql)) {
        ext_error("0A000", "query parameters are not supported", "LaplaceDB queries take no $n parameters");
      } else if (!m->name.empty() && statements_.contains(m->name)) {
        ext_error("42P05", "prepared statement \"" + m->name + "\" already exists");
      } else {
        statements_[m->name] = std::move(m->sql);
        out_ += pg::parse_complete();
      }
      co_return Action::Continue;
    }
    case 'B': {
      auto m = pg::decode_bind(body);
      if (!m) co_return bad(m.error());
      auto it = statements_.find(m->statement);
      if (it == statements_.end()) {
        ext_error("26000", "prepared statement \"" + m->statement + "\" does not exist");
      } else if (!m->params.empty()) {
        ext_error("0A000", "query parameters are not supported");
      } else if (std::ranges::any_of(m->result_formats, [](std::int16_t f) { return f != 0; })) {
        ext_error("0A000", "binary result format is not supported", "use text format");
      } else {
        portals_[m->portal] = it->second;
        out_ += pg::bind_complete();
      }
      co_return Action::Continue;
    }
    case 'D': {
      auto m = pg::decode_describe_or_close(body);
      if (!m) co_return bad(m.error());
      auto& table = m->kind == 'S' ? statements_ : portals_;
      auto it = table.find(m->name);
      if (it == table.end()) {
        if (m->kind == 'S') {
          ext_error("26000", "prepared statement \"" + m->name + "\" does not exist");
        } else {
          ext_error("34000", "portal \"" + m->name + "\" does not exist");
        }
        co_return Action::Continue;
      }
      bool failed = false;
      std::string sql = it->second;
      co_await describe_sql(sql, m->kind == 'S', failed);
      co_return Action::Continue;
    }
    case 'E': {
      auto m = pg::decode_execute(body);
      if (!m) co_return bad(m.error());
      auto it = portals_.find(m->portal);
      if (it == portals_.end()) {
        ext_error("34000", "portal \"" + m->portal + "\" does not exist");
        co_return Action::Continue;
      }
      std::string sql = it->second;
      auto stop = s_.begin_query(pid_);
      auto results = co_await on_pool([&] { return s_.handler_.execute(session_, sql, stop); });
      if (results.empty()) {
        out_ += pg::empty_query_response();
      } else {
        bool failed = false;
        co_await emit_results(results, false, failed);
        if (failed) skip_ = true;
      }
      co_return Action::Continue;
    }
    case 'C': {
      auto m = pg::decode_describe_or_close(body);
      if (!m) co_return bad(m.error());
      (m->kind == 'S' ? statements_ : portals_).erase(m->name);
      out_ += pg::close_complete();
      co_return Action::Continue;
    }
    case 'H':  // Flush: the read loop flushes
      co_return Action::Continue;
    default:
      out_ += pg::error_response("FATAL", "08P01",
                                 std::string("invalid frontend message type ") + std::to_string(static_cast<int>(type)));
      co_return Action::Close;
  }
}

// PgServer

PgServer::PgServer(asio::io_context& io, server::QueryHandler& handler, Options opts)
    : io_(io),
      handler_(handler),
      opts_(std::move(opts)),
      pool_(opts_.worker_threads == 0 ? 1 : opts_.worker_threads),
      acceptor_(io) {}

PgServer::~PgServer() { stop(); }

Result<std::uint16_t> PgServer::start() {
  if (started_.exchange(true)) return err(Code::Internal, "server already started");
  if (sodium_init() < 0) return err(Code::Internal, "libsodium initialisation failed");
  std::error_code ec;
  auto addr = asio::ip::make_address(opts_.host, ec);
  if (ec) return err(Code::InvalidArgument, "invalid listen address '" + opts_.host + "': " + ec.message());
  tcp::endpoint ep(addr, opts_.port);
  acceptor_.open(ep.protocol(), ec);
  if (!ec) acceptor_.set_option(tcp::acceptor::reuse_address(true), ec);
  if (!ec) acceptor_.bind(ep, ec);
  if (!ec) acceptor_.listen(asio::socket_base::max_listen_connections, ec);
  if (ec) return err(Code::IoError, "cannot listen on " + opts_.host + ":" + std::to_string(opts_.port) + ": " + ec.message());
  auto port = acceptor_.local_endpoint(ec).port();
  asio::co_spawn(io_, accept_loop(), asio::detached);
  return port;
}

asio::awaitable<void> PgServer::accept_loop() {
  for (;;) {
    auto [ec, sock] = co_await acceptor_.async_accept(as_tuple_await);
    if (ec) {
      if (stopping_ || ec == asio::error::operation_aborted || !acceptor_.is_open()) co_return;
      continue;  // transient accept error (e.g. EMFILE, ECONNABORTED)
    }
    sock.set_option(tcp::no_delay(true), ec);
    {
      std::lock_guard lk(mu_);
      ++live_;
    }
    asio::co_spawn(io_, run_connection(std::move(sock)), asio::detached);
  }
}

asio::awaitable<void> PgServer::run_connection(tcp::socket sock) {
  try {
    Connection c(*this, std::move(sock));
    co_await c.run();
  } catch (const std::exception& e) {
    std::cerr << "pg_server: connection error: " << e.what() << '\n';
  }
  std::lock_guard lk(mu_);
  --live_;
  cv_.notify_all();
}

void PgServer::stop() {
  if (!started_ || stopping_.exchange(true)) return;
  {
    std::lock_guard lk(mu_);
    for (auto& [pid, b] : backends_) b.stop.request_stop();
  }
  // Close the acceptor and sockets on the io thread(s).
  asio::post(io_, [this] {
    std::error_code ec;
    acceptor_.close(ec);
    std::lock_guard lk(mu_);
    for (auto* s : sockets_) s->close(ec);
  });
  std::unique_lock lk(mu_);
  cv_.wait_for(lk, std::chrono::seconds(10), [this] { return live_ == 0; });
  lk.unlock();
  pool_.join();
}

void PgServer::register_backend(std::int32_t pid, std::int32_t secret) {
  std::lock_guard lk(mu_);
  backends_[pid] = Backend{secret, std::stop_source{}};
}

void PgServer::unregister_backend(std::int32_t pid) {
  std::lock_guard lk(mu_);
  backends_.erase(pid);
}

std::stop_token PgServer::begin_query(std::int32_t pid) {
  std::lock_guard lk(mu_);
  auto it = backends_.find(pid);
  if (it == backends_.end()) return {};
  it->second.stop = std::stop_source{};
  return it->second.stop.get_token();
}

void PgServer::cancel_backend(std::int32_t pid, std::int32_t secret) {
  std::lock_guard lk(mu_);
  auto it = backends_.find(pid);
  if (it != backends_.end() && it->second.secret == secret) it->second.stop.request_stop();
}

void PgServer::track_socket(tcp::socket* s) {
  std::lock_guard lk(mu_);
  sockets_.insert(s);
}

void PgServer::untrack_socket(tcp::socket* s) {
  std::lock_guard lk(mu_);
  sockets_.erase(s);
}

}  // namespace ldb::net
