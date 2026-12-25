#include "net/pg_server.h"

#include <gtest/gtest.h>
#include <libpq-fe.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <unistd.h>

#include "net/pg_messages.h"

namespace ldb::net {
namespace {

using namespace std::chrono_literals;
using server::QueryHandler;
using server::ResultColumn;
using server::Session;
using server::StatementResult;

std::string trim(std::string s) {
  auto sp = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
  while (!s.empty() && sp(s.back())) s.pop_back();
  std::size_t i = 0;
  while (i < s.size() && sp(s[i])) ++i;
  return s.substr(i);
}

// Test double: canned results keyed by statement text.
class FakeQueryHandler : public QueryHandler {
 public:
  std::atomic<bool> slow_started{false};

  Result<Session> authenticate(std::string_view user, std::string_view database,
                               std::string_view password) override {
    if (password != "good") return err(Code::AuthFailed, "invalid API token", "create a token in the console");
    if (database != "db") return err(Code::AccessDenied, "no access to dataset " + std::string(database));
    Session s;
    s.user_name = std::string(user);
    s.dataset_name = std::string(database);
    return s;
  }

  std::vector<Result<StatementResult>> execute(Session&, std::string_view sql, std::stop_token stop) override {
    std::vector<Result<StatementResult>> out;
    std::string rest(sql);
    std::size_t pos = 0;
    while (pos <= rest.size()) {
      auto semi = rest.find(';', pos);
      auto stmt = trim(rest.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos));
      pos = semi == std::string::npos ? rest.size() + 1 : semi + 1;
      if (stmt.empty()) continue;
      auto r = run_one(stmt, stop);
      bool failed = !r;
      out.push_back(std::move(r));
      if (failed) break;
    }
    return out;
  }

  Result<std::vector<ResultColumn>> describe(Session&, std::string_view sql) override {
    auto s = trim(std::string(sql));
    if (s == "select 1") return std::vector<ResultColumn>{{"one", DataType::Int64}};
    if (s == "select types") return types_columns();
    if (s == "set x" || s == "fail privacy") return std::vector<ResultColumn>{};
    return err(Code::SyntaxError, "cannot describe: " + s);
  }

 private:
  static std::vector<ResultColumn> types_columns() {
    return {{"b", DataType::Bool}, {"i", DataType::Int64}, {"f", DataType::Float64},
            {"s", DataType::String}, {"d", DataType::Date}};
  }

  Result<StatementResult> run_one(const std::string& s, std::stop_token stop) {
    StatementResult r;
    if (s == "select 1") {
      r.columns = {{"one", DataType::Int64}};
      r.rows = {{Value{std::int64_t{1}}}};
      r.command_tag = "SELECT 1";
    } else if (s == "select types") {
      r.columns = types_columns();
      r.rows = {{Value{true}, Value{std::int64_t{-9}}, Value{0.1}, Value{std::string("hi")}, Value{Date{19000}}},
                {Value{}, Value{}, Value{}, Value{}, Value{}}};
      r.command_tag = "SELECT 2";
    } else if (s == "set x") {
      r.command_tag = "SET";
    } else if (s == "notice") {
      r.notices = {"be careful"};
      r.command_tag = "SET";
    } else if (s == "fail privacy") {
      return err(Code::PrivacyViolation, "query is not private", "use a GROUP BY on a bounded column");
    } else if (s == "fail budget") {
      return err(Code::BudgetExhausted, "budget exhausted");
    } else if (s == "slow") {
      slow_started = true;
      auto deadline = std::chrono::steady_clock::now() + 30s;
      while (!stop.stop_requested()) {
        if (std::chrono::steady_clock::now() > deadline) return err(Code::Internal, "slow query timed out");
        std::this_thread::sleep_for(1ms);
      }
      return err(Code::QueryCanceled, "canceling statement due to user request");
    } else {
      return err(Code::SyntaxError, "syntax error at or near \"" + s + "\"");
    }
    return r;
  }
};

class PgServerTest : public ::testing::Test {
 protected:
  void SetUp() override { start(100); }

  void start(std::size_t max_connections) {
    PgServer::Options o;
    o.port = 0;
    o.worker_threads = 4;
    o.max_connections = max_connections;
    server_ = std::make_unique<PgServer>(io_, handler_, o);
    auto port = server_->start();
    ASSERT_TRUE(port) << port.error().message;
    port_ = *port;
    guard_ = std::make_unique<asio::executor_work_guard<asio::io_context::executor_type>>(io_.get_executor());
    io_thread_ = std::thread([this] { io_.run(); });
  }

  void TearDown() override {
    server_->stop();
    guard_.reset();
    io_.stop();
    if (io_thread_.joinable()) io_thread_.join();
  }

  std::string conninfo(const std::string& password = "good", const std::string& db = "db") const {
    return "host=127.0.0.1 port=" + std::to_string(port_) + " dbname=" + db + " user=u password=" + password +
           " sslmode=prefer connect_timeout=10";
  }

  struct Conn {
    PGconn* c = nullptr;
    explicit Conn(const std::string& info) : c(PQconnectdb(info.c_str())) {}
    ~Conn() { PQfinish(c); }
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;
    bool ok() const { return PQstatus(c) == CONNECTION_OK; }
  };
  struct Res {
    PGresult* r = nullptr;
    explicit Res(PGresult* p) : r(p) {}
    ~Res() { PQclear(r); }
    Res(const Res&) = delete;
    Res& operator=(const Res&) = delete;
  };

  asio::io_context io_;
  FakeQueryHandler handler_;
  std::unique_ptr<PgServer> server_;
  std::unique_ptr<asio::executor_work_guard<asio::io_context::executor_type>> guard_;
  std::thread io_thread_;
  std::uint16_t port_ = 0;
};

TEST_F(PgServerTest, ConnectsAndReportsParameters) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok()) << PQerrorMessage(c.c);
  EXPECT_STREQ(PQparameterStatus(c.c, "server_version"), "16.0 (LaplaceDB)");
  EXPECT_STREQ(PQparameterStatus(c.c, "client_encoding"), "UTF8");
  EXPECT_STREQ(PQparameterStatus(c.c, "DateStyle"), "ISO, MDY");
  EXPECT_STREQ(PQparameterStatus(c.c, "integer_datetimes"), "on");
  EXPECT_STREQ(PQparameterStatus(c.c, "standard_conforming_strings"), "on");
  EXPECT_STREQ(PQparameterStatus(c.c, "TimeZone"), "UTC");
  EXPECT_EQ(PQtransactionStatus(c.c), PQTRANS_IDLE);
  EXPECT_GT(PQbackendPID(c.c), 0);
}

TEST_F(PgServerTest, WrongPasswordFails) {
  Conn c(conninfo("bad"));
  EXPECT_FALSE(c.ok());
  std::string msg = PQerrorMessage(c.c);
  EXPECT_NE(msg.find("invalid API token"), std::string::npos) << msg;
}

TEST_F(PgServerTest, WrongDatabaseFails) {
  Conn c(conninfo("good", "other"));
  EXPECT_FALSE(c.ok());
  EXPECT_NE(std::string(PQerrorMessage(c.c)).find("no access to dataset other"), std::string::npos);
}

TEST_F(PgServerTest, SimpleQueryMultipleStatements) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  ASSERT_EQ(PQsendQuery(c.c, "select 1; set x; select 1"), 1);
  int results = 0;
  std::vector<std::string> tags;
  while (PGresult* r = PQgetResult(c.c)) {
    Res guard(r);
    ++results;
    EXPECT_NE(PQresultStatus(r), PGRES_FATAL_ERROR);
    tags.push_back(PQcmdStatus(r));
  }
  EXPECT_EQ(results, 3);
  EXPECT_EQ(tags, (std::vector<std::string>{"SELECT 1", "SET", "SELECT 1"}));
}

TEST_F(PgServerTest, ValuesTypesAndNulls) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  Res r(PQexec(c.c, "select types"));
  ASSERT_EQ(PQresultStatus(r.r), PGRES_TUPLES_OK) << PQerrorMessage(c.c);
  ASSERT_EQ(PQnfields(r.r), 5);
  ASSERT_EQ(PQntuples(r.r), 2);
  EXPECT_EQ(PQftype(r.r, 0), 16u);
  EXPECT_EQ(PQftype(r.r, 1), 20u);
  EXPECT_EQ(PQftype(r.r, 2), 701u);
  EXPECT_EQ(PQftype(r.r, 3), 25u);
  EXPECT_EQ(PQftype(r.r, 4), 1082u);
  EXPECT_STREQ(PQfname(r.r, 3), "s");
  EXPECT_STREQ(PQgetvalue(r.r, 0, 0), "t");
  EXPECT_STREQ(PQgetvalue(r.r, 0, 1), "-9");
  EXPECT_STREQ(PQgetvalue(r.r, 0, 2), "0.1");
  EXPECT_STREQ(PQgetvalue(r.r, 0, 3), "hi");
  EXPECT_STREQ(PQgetvalue(r.r, 0, 4), "2022-01-08");
  for (int col = 0; col < 5; ++col) EXPECT_TRUE(PQgetisnull(r.r, 1, col)) << col;
}

TEST_F(PgServerTest, NoticeAndCommandWithoutRows) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  std::string notice;
  PQnoticeReceiver rcv = [](void* arg, const PGresult* res) {
    *static_cast<std::string*>(arg) = PQresultErrorMessage(res);
  };
  PQsetNoticeReceiver(c.c, rcv, &notice);
  Res r(PQexec(c.c, "notice"));
  EXPECT_EQ(PQresultStatus(r.r), PGRES_COMMAND_OK);
  EXPECT_NE(notice.find("be careful"), std::string::npos);
}

TEST_F(PgServerTest, EmptyQuery) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  Res r(PQexec(c.c, ""));
  EXPECT_EQ(PQresultStatus(r.r), PGRES_EMPTY_QUERY);
  Res r2(PQexec(c.c, "select 1"));
  EXPECT_EQ(PQresultStatus(r2.r), PGRES_TUPLES_OK);
}

TEST_F(PgServerTest, ErrorsCarrySqlstateAndHint) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  Res r(PQexec(c.c, "select 1; fail privacy; select 1"));
  // libpq returns the last result of the batch: the error (the third statement never ran).
  ASSERT_EQ(PQresultStatus(r.r), PGRES_FATAL_ERROR);
  EXPECT_STREQ(PQresultErrorField(r.r, PG_DIAG_SQLSTATE), "LDB01");
  EXPECT_STREQ(PQresultErrorField(r.r, PG_DIAG_MESSAGE_PRIMARY), "query is not private");
  EXPECT_STREQ(PQresultErrorField(r.r, PG_DIAG_MESSAGE_HINT), "use a GROUP BY on a bounded column");
  EXPECT_STREQ(PQresultErrorField(r.r, PG_DIAG_SEVERITY_NONLOCALIZED), "ERROR");
  // The connection stays usable.
  Res r2(PQexec(c.c, "fail budget"));
  EXPECT_STREQ(PQresultErrorField(r2.r, PG_DIAG_SQLSTATE), "LDB02");
  EXPECT_EQ(PQresultErrorField(r2.r, PG_DIAG_MESSAGE_HINT), nullptr);
  Res r3(PQexec(c.c, "select 1"));
  EXPECT_EQ(PQresultStatus(r3.r), PGRES_TUPLES_OK);
}

TEST_F(PgServerTest, ExecParamsWithoutParameters) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  Res r(PQexecParams(c.c, "select types", 0, nullptr, nullptr, nullptr, nullptr, 0));
  ASSERT_EQ(PQresultStatus(r.r), PGRES_TUPLES_OK) << PQerrorMessage(c.c);
  EXPECT_EQ(PQntuples(r.r), 2);
  EXPECT_EQ(PQftype(r.r, 4), 1082u);
  EXPECT_STREQ(PQgetvalue(r.r, 0, 4), "2022-01-08");
  EXPECT_TRUE(PQgetisnull(r.r, 1, 0));

  Res e(PQexecParams(c.c, "fail privacy", 0, nullptr, nullptr, nullptr, nullptr, 0));
  EXPECT_STREQ(PQresultErrorField(e.r, PG_DIAG_SQLSTATE), "LDB01");
  // Error was followed by Sync: connection is usable again.
  Res ok(PQexecParams(c.c, "select 1", 0, nullptr, nullptr, nullptr, nullptr, 0));
  EXPECT_EQ(PQresultStatus(ok.r), PGRES_TUPLES_OK);
}

TEST_F(PgServerTest, RealParametersRejected) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  const char* v[] = {"1"};
  Res r(PQexecParams(c.c, "select $1", 1, nullptr, v, nullptr, nullptr, 0));
  ASSERT_EQ(PQresultStatus(r.r), PGRES_FATAL_ERROR);
  EXPECT_STREQ(PQresultErrorField(r.r, PG_DIAG_SQLSTATE), "0A000");
  Res ok(PQexec(c.c, "select 1"));
  EXPECT_EQ(PQresultStatus(ok.r), PGRES_TUPLES_OK);
}

TEST_F(PgServerTest, BinaryResultRejected) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  Res r(PQexecParams(c.c, "select 1", 0, nullptr, nullptr, nullptr, nullptr, 1));
  ASSERT_EQ(PQresultStatus(r.r), PGRES_FATAL_ERROR);
  EXPECT_STREQ(PQresultErrorField(r.r, PG_DIAG_SQLSTATE), "0A000");
}

TEST_F(PgServerTest, PrepareDescribeExecute) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  Res p(PQprepare(c.c, "st1", "select types", 0, nullptr));
  ASSERT_EQ(PQresultStatus(p.r), PGRES_COMMAND_OK) << PQerrorMessage(c.c);
  Res d(PQdescribePrepared(c.c, "st1"));
  ASSERT_EQ(PQresultStatus(d.r), PGRES_COMMAND_OK) << PQerrorMessage(c.c);
  EXPECT_EQ(PQnparams(d.r), 0);
  ASSERT_EQ(PQnfields(d.r), 5);
  EXPECT_EQ(PQftype(d.r, 0), 16u);
  EXPECT_EQ(PQftype(d.r, 4), 1082u);
  EXPECT_STREQ(PQfname(d.r, 1), "i");
  for (int i = 0; i < 2; ++i) {  // a prepared statement can be executed repeatedly
    Res x(PQexecPrepared(c.c, "st1", 0, nullptr, nullptr, nullptr, 0));
    ASSERT_EQ(PQresultStatus(x.r), PGRES_TUPLES_OK) << PQerrorMessage(c.c);
    EXPECT_EQ(PQntuples(x.r), 2);
    EXPECT_STREQ(PQgetvalue(x.r, 0, 3), "hi");
  }
  // Command without rows: NoData.
  Res p2(PQprepare(c.c, "st2", "set x", 0, nullptr));
  ASSERT_EQ(PQresultStatus(p2.r), PGRES_COMMAND_OK);
  Res d2(PQdescribePrepared(c.c, "st2"));
  EXPECT_EQ(PQnfields(d2.r), 0);
  Res x2(PQexecPrepared(c.c, "st2", 0, nullptr, nullptr, nullptr, 0));
  EXPECT_EQ(PQresultStatus(x2.r), PGRES_COMMAND_OK);
  // Unknown statement.
  Res bad(PQexecPrepared(c.c, "nope", 0, nullptr, nullptr, nullptr, 0));
  ASSERT_EQ(PQresultStatus(bad.r), PGRES_FATAL_ERROR);
  EXPECT_STREQ(PQresultErrorField(bad.r, PG_DIAG_SQLSTATE), "26000");
  Res close(PQclosePrepared(c.c, "st1"));
  EXPECT_EQ(PQresultStatus(close.r), PGRES_COMMAND_OK);
  Res again(PQexecPrepared(c.c, "st1", 0, nullptr, nullptr, nullptr, 0));
  EXPECT_EQ(PQresultStatus(again.r), PGRES_FATAL_ERROR);
}

TEST_F(PgServerTest, DescribeOfInvalidStatementIsError) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  Res p(PQprepare(c.c, "bad", "garbage", 0, nullptr));
  ASSERT_EQ(PQresultStatus(p.r), PGRES_COMMAND_OK);
  Res d(PQdescribePrepared(c.c, "bad"));
  ASSERT_EQ(PQresultStatus(d.r), PGRES_FATAL_ERROR);
  EXPECT_STREQ(PQresultErrorField(d.r, PG_DIAG_SQLSTATE), "42601");
}

TEST_F(PgServerTest, CancelSlowQuery) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  std::string sqlstate;
  std::thread t([&] {
    Res r(PQexec(c.c, "slow"));
    if (const char* s = PQresultErrorField(r.r, PG_DIAG_SQLSTATE)) sqlstate = s;
  });
  while (!handler_.slow_started) std::this_thread::sleep_for(1ms);
  PGcancel* cancel = PQgetCancel(c.c);
  ASSERT_NE(cancel, nullptr);
  char errbuf[256] = {};
  EXPECT_EQ(PQcancel(cancel, errbuf, sizeof errbuf), 1) << errbuf;
  PQfreeCancel(cancel);
  t.join();
  EXPECT_EQ(sqlstate, "57014");
  // Cancellation applies to one query only.
  Res r(PQexec(c.c, "select 1"));
  EXPECT_EQ(PQresultStatus(r.r), PGRES_TUPLES_OK);
}

TEST_F(PgServerTest, CancelWithWrongSecretIsIgnored) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  handler_.slow_started = false;
  std::string sqlstate;
  std::thread t([&] {
    Res r(PQexec(c.c, "slow"));
    if (const char* s = PQresultErrorField(r.r, PG_DIAG_SQLSTATE)) sqlstate = s;
  });
  while (!handler_.slow_started) std::this_thread::sleep_for(1ms);
  // Hand-made CancelRequest with a bogus secret.
  asio::io_context cio;
  asio::ip::tcp::socket s(cio);
  s.connect({asio::ip::make_address("127.0.0.1"), port_});
  std::string pkt;
  pg::put_i32(pkt, 16);
  pg::put_i32(pkt, pg::kCancelRequestCode);
  pg::put_i32(pkt, PQbackendPID(c.c));
  pg::put_i32(pkt, 0x1234567);
  asio::write(s, asio::buffer(pkt));
  std::this_thread::sleep_for(100ms);
  EXPECT_TRUE(sqlstate.empty());  // still running
  PGcancel* cancel = PQgetCancel(c.c);
  char errbuf[256];
  PQcancel(cancel, errbuf, sizeof errbuf);
  PQfreeCancel(cancel);
  t.join();
  EXPECT_EQ(sqlstate, "57014");
}

TEST_F(PgServerTest, TwentyConcurrentConnections) {
  constexpr int kN = 20;
  std::atomic<int> ok{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < kN; ++i) {
    threads.emplace_back([&] {
      Conn c(conninfo());
      if (!c.ok()) return;
      for (int k = 0; k < 5; ++k) {
        Res r(PQexec(c.c, "select 1"));
        if (PQresultStatus(r.r) != PGRES_TUPLES_OK || std::string(PQgetvalue(r.r, 0, 0)) != "1") return;
        Res e(PQexec(c.c, "fail privacy"));
        if (std::string(PQresultErrorField(e.r, PG_DIAG_SQLSTATE)) != "LDB01") return;
      }
      ++ok;
    });
  }
  for (auto& t : threads) t.join();
  EXPECT_EQ(ok, kN);
}

TEST_F(PgServerTest, ClientDisconnectMidQuery) {
  {
    Conn c(conninfo());
    ASSERT_TRUE(c.ok());
    handler_.slow_started = false;
    ASSERT_EQ(PQsendQuery(c.c, "select 1; select types"), 1);
  }  // closed without reading the reply
  Conn c2(conninfo());
  ASSERT_TRUE(c2.ok());
  Res r(PQexec(c2.c, "select 1"));
  EXPECT_EQ(PQresultStatus(r.r), PGRES_TUPLES_OK);
}

TEST_F(PgServerTest, OversizedStartupPacketRejected) {
  asio::io_context cio;
  asio::ip::tcp::socket s(cio);
  s.connect({asio::ip::make_address("127.0.0.1"), port_});
  std::string pkt;
  pg::put_i32(pkt, 0x7fffffff);
  asio::write(s, asio::buffer(pkt));
  char type = 0;
  asio::read(s, asio::buffer(&type, 1));
  EXPECT_EQ(type, 'E');
  std::string rest;
  std::error_code ec;
  char buf[256];
  while (true) {
    auto n = s.read_some(asio::buffer(buf), ec);
    if (ec) break;
    rest.append(buf, n);
  }
  EXPECT_NE(rest.find("08P01"), std::string::npos);
}

TEST_F(PgServerTest, UnknownMessageTypeClosesConnection) {
  Conn c(conninfo());
  ASSERT_TRUE(c.ok());
  // Raw socket authenticated by hand.
  asio::io_context cio;
  asio::ip::tcp::socket s(cio);
  s.connect({asio::ip::make_address("127.0.0.1"), port_});
  std::string body;
  pg::put_i32(body, pg::kProtocolV3);
  pg::put_cstr(body, "user");
  pg::put_cstr(body, "u");
  pg::put_cstr(body, "database");
  pg::put_cstr(body, "db");
  body.push_back('\0');
  std::string pkt;
  pg::put_i32(pkt, static_cast<std::int32_t>(body.size() + 4));
  asio::write(s, asio::buffer(pkt + body));
  auto read_msg = [&](char& type) {
    char hdr[5];
    asio::read(s, asio::buffer(hdr));
    type = hdr[0];
    std::uint32_t len = 0;
    for (int i = 1; i < 5; ++i) len = (len << 8) | static_cast<std::uint8_t>(hdr[i]);
    std::string b(len - 4, '\0');
    if (!b.empty()) asio::read(s, asio::buffer(b));
    return b;
  };
  char t = 0;
  read_msg(t);
  ASSERT_EQ(t, 'R');
  std::string pw = pg::frame('p', std::string("good\0", 5));
  asio::write(s, asio::buffer(pw));
  do {
    read_msg(t);
  } while (t != 'Z');
  asio::write(s, asio::buffer(pg::frame('?', "")));
  auto b = read_msg(t);
  EXPECT_EQ(t, 'E');
  EXPECT_NE(b.find("08P01"), std::string::npos);
  char extra;
  std::error_code ec;
  asio::read(s, asio::buffer(&extra, 1), ec);
  EXPECT_TRUE(ec);  // closed
}

TEST_F(PgServerTest, PsqlSelectOne) {
  if (access("/usr/bin/psql", X_OK) != 0) GTEST_SKIP() << "psql not installed";
  std::string cmd = "PGPASSWORD=good PGCONNECT_TIMEOUT=10 /usr/bin/psql -X -A -t -h 127.0.0.1 -p " +
                    std::to_string(port_) + " -U u -d db -c 'select 1' 2>&1";
  FILE* p = popen(cmd.c_str(), "r");
  ASSERT_NE(p, nullptr);
  std::string out;
  char buf[256];
  while (fgets(buf, sizeof buf, p)) out += buf;
  int rc = pclose(p);
  EXPECT_EQ(rc, 0) << out;
  EXPECT_EQ(trim(out), "1");
}

class PgServerLimitTest : public PgServerTest {
 protected:
  void SetUp() override { start(2); }
};

TEST_F(PgServerLimitTest, TooManyConnections) {
  Conn a(conninfo()), b(conninfo());
  ASSERT_TRUE(a.ok());
  ASSERT_TRUE(b.ok());
  Conn c(conninfo());
  EXPECT_FALSE(c.ok());
  EXPECT_NE(std::string(PQerrorMessage(c.c)).find("too many connections"), std::string::npos);
  // A cancel request is still served at the limit, and closing a connection frees a slot.
  PQfinish(std::exchange(a.c, nullptr));
  Conn d(conninfo());
  for (int i = 0; i < 100 && !d.ok(); ++i) {  // the slot is released asynchronously
    std::this_thread::sleep_for(20ms);
    PQfinish(d.c);
    d.c = PQconnectdb(conninfo().c_str());
  }
  EXPECT_TRUE(d.ok());
}

}  // namespace
}  // namespace ldb::net
