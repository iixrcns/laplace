#include "server/query_service.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <random>

#include "storage/csv_import.h"

namespace ldb::server {
namespace {

namespace fs = std::filesystem;

// Synthetic hospital: 600 patients in 4 big regions + 1 patient in region "tiny".
// Each patient has 1–3 visits, all in one department.
struct Truth {
  std::int64_t visits = 0;
  std::map<std::string, std::int64_t> by_dept;
  double stay_sum = 0;
};

class QueryServiceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::temp_directory_path() / ("ldb-qs-" + std::to_string(::getpid()) + "-" +
                                        ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(dir_);
    fs::create_directories(dir_);
    catalog_ = catalog::Catalog::open(dir_ / "data").value();
    ledger_ = privacy::BudgetLedger::open(dir_ / "data" / "ledger.wal").value();

    ds_ = catalog_->create_dataset({"hospital", "patient_id", {20'000'000, 100'000'000}, 3, 0.01}).value();
    ASSERT_TRUE(ledger_->set_total(ds_, {20'000'000, 100'000'000}));
    catalog::PolicyInfo pol;
    pol.max_epsilon_micro = 5'000'000;
    pol.auto_approve_epsilon_micro = 2'000'000;
    pol.default_epsilon_micro = 1'000'000;
    pol.default_delta_pico = 1'000'000;  // 1e-6
    pol.max_groups = 1;
    pol.max_rows = 3;
    ASSERT_TRUE(catalog_->set_policy(ds_, pol));

    std::mt19937_64 g(7);
    const char* depts[] = {"cardio", "onco", "neuro"};
    const char* regions[] = {"north", "south", "east", "west"};
    std::string visits = "visit_id,patient_id,dept,region,stay\n";
    std::string patients = "patient_id,age\n";
    int vid = 0;
    for (int p = 1; p <= 601; ++p) {
      const std::string dept = depts[p % 2];  // "neuro" never occurs: an empty public-domain group
      const std::string region = p == 601 ? "tiny" : regions[p % 4];
      patients += std::format("{},{}\n", p, 20 + p % 60);
      const int n = 1 + int(g() % 3);
      for (int v = 0; v < n; ++v) {
        const double stay = double(g() % 2000) / 100.0;  // 0..19.99 days
        visits += std::format("{},{},{},{},{:.2f}\n", ++vid, p, dept, region, stay);
        ++truth_.visits;
        ++truth_.by_dept[dept];
        truth_.stay_sum += stay;
      }
    }
    import("visits", visits, [](catalog::TableInfo& t) {
      t.column("dept");
      for (auto& c : t.columns) {
        if (c.name == "dept")
          c.public_domain = std::vector<Value>{Value{std::string("cardio")}, Value{std::string("onco")},
                                               Value{std::string("neuro")}};
        if (c.name == "stay") {
          c.lower = 0;
          c.upper = 30;
        }
      }
    });
    import("patients", patients, [](catalog::TableInfo& t) {
      for (auto& c : t.columns)
        if (c.name == "age") {
          c.lower = 0;
          c.upper = 120;
        }
    });

    svc_ = std::make_unique<QueryService>(*catalog_, *ledger_, QueryServiceOptions{2});
    AuthSnapshot auth;
    auth.tokens[sha256_hex("tok-analyst")] = {"u-analyst", "analyst", 4'000'000'000};
    auth.tokens[sha256_hex("tok-expired")] = {"u-analyst", "analyst", 1};
    auth.tokens[sha256_hex("tok-nogrant")] = {"u-other", "other", 4'000'000'000};
    auth.grants["u-analyst"] = {ds_};
    svc_->set_auth(auth);
    session_ = svc_->authenticate("analyst", "hospital", "tok-analyst").value();
  }

  void TearDown() override {
    svc_.reset();
    fs::remove_all(dir_);
  }

  template <typename Fn>
  void import(const std::string& table, const std::string& csv, Fn customise) {
    const fs::path f = dir_ / (table + ".csv");
    std::ofstream(f) << csv;
    auto schema = storage::infer_csv_schema(f).value();
    catalog::TableInfo t;
    t.name = table;
    for (const auto& c : schema) t.columns.push_back({c.name, c.type, c.name == "patient_id", {}, {}, {}});
    customise(t);
    ASSERT_TRUE(catalog_->put_table(ds_, t));
    auto st = storage::import_csv({f, schema, "patient_id", 3, catalog_->table_dir(ds_, table)});
    ASSERT_TRUE(st) << st.error().message;
    ASSERT_TRUE(catalog_->set_import_status(ds_, table, catalog::TableInfo::ImportStatus::Done, st->rows));
  }

  Result<StatementResult> run(std::string_view sql) {
    auto r = svc_->execute(session_, sql, std::stop_token{});
    if (r.empty()) return err(Code::Internal, "no result");
    return std::move(r.back());
  }

  StatementResult ok(std::string_view sql) {
    auto r = run(sql);
    EXPECT_TRUE(r) << sql << " → " << (r ? "" : r.error().message);
    return r ? std::move(*r) : StatementResult{};
  }

  Code code_of(std::string_view sql) {
    auto r = run(sql);
    EXPECT_FALSE(r) << sql << " unexpectedly succeeded";
    return r ? Code::Internal : r.error().code;
  }

  std::uint64_t spent() { return ledger_->state(ds_)->spent.eps_micro; }

  fs::path dir_;
  std::unique_ptr<catalog::Catalog> catalog_;
  std::unique_ptr<privacy::BudgetLedger> ledger_;
  std::unique_ptr<QueryService> svc_;
  privacy::DatasetId ds_ = 0;
  Session session_;
  Truth truth_;
};

TEST_F(QueryServiceTest, Authentication) {
  EXPECT_EQ(svc_->authenticate("x", "hospital", "wrong").error().code, Code::AuthFailed);
  EXPECT_EQ(svc_->authenticate("x", "hospital", "tok-expired").error().code, Code::AuthFailed);
  EXPECT_EQ(svc_->authenticate("x", "hospital", "tok-nogrant").error().code, Code::AccessDenied);
  EXPECT_EQ(svc_->authenticate("x", "nosuchdb", "tok-analyst").error().code, Code::AccessDenied);
  EXPECT_EQ(session_.user_id, "u-analyst");
}

TEST_F(QueryServiceTest, PrivacyRulesRejectWithHints) {
  auto r = run("SELECT * FROM visits");
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error().code, Code::PrivacyViolation);
  EXPECT_FALSE(r.error().hint.empty());
  EXPECT_EQ(code_of("SELECT dept FROM visits"), Code::PrivacyViolation);
  EXPECT_EQ(code_of("SELECT patient_id, COUNT(*) FROM visits GROUP BY patient_id"), Code::PrivacyViolation);
  EXPECT_EQ(code_of("SELECT SUM(visit_id) FROM visits"), Code::PrivacyViolation);  // no bounds
  EXPECT_EQ(code_of("SELECT MAX(stay) FROM visits"), Code::PrivacyViolation);
  EXPECT_EQ(code_of("SELECT SUM(stay * 2) FROM visits"), Code::PrivacyViolation);
  EXPECT_EQ(code_of("SELECT COUNT(*) FROM visits v JOIN patients p ON v.visit_id = p.age"), Code::PrivacyViolation);
  EXPECT_EQ(code_of("SELECT dept, COUNT(*) FROM visits"), Code::GroupingError);
  EXPECT_EQ(code_of("SELECT COUNT(*) FROM nope"), Code::UndefinedTable);
  EXPECT_EQ(code_of("DELETE FROM visits"), Code::ReadOnly);
  EXPECT_EQ(spent(), 0u) << "rejected queries must not spend budget";
}

TEST_F(QueryServiceTest, CountIsNoisyButAccurate) {
  auto r = ok("SELECT COUNT(*) AS n FROM visits");
  ASSERT_EQ(r.rows.size(), 1u);
  EXPECT_EQ(r.columns[0].name, "n");
  const auto n = std::get<std::int64_t>(r.rows[0][0]);
  // k=1, m=3: every visit counts (≤3 per patient); ε=1, Δ=3 → 95% CI ≈ ±9.
  EXPECT_NEAR(double(n), double(truth_.visits), 40.0);
  EXPECT_EQ(spent(), 1'000'000u);
  EXPECT_FALSE(r.notices.empty());
}

TEST_F(QueryServiceTest, PublicDomainReleasesEveryGroupIncludingEmpty) {
  auto r = ok("SET laplace.epsilon = 2; SELECT dept, COUNT(*) FROM visits GROUP BY dept ORDER BY dept");
  ASSERT_EQ(r.rows.size(), 3u);
  EXPECT_EQ(std::get<std::string>(r.rows[0][0]), "cardio");
  EXPECT_EQ(std::get<std::string>(r.rows[1][0]), "neuro");  // zero true rows, still released
  EXPECT_EQ(std::get<std::string>(r.rows[2][0]), "onco");
  EXPECT_NEAR(double(std::get<std::int64_t>(r.rows[0][1])), double(truth_.by_dept["cardio"]), 30.0);
  EXPECT_LT(std::get<std::int64_t>(r.rows[1][1]), 30);
}

TEST_F(QueryServiceTest, ThresholdSelectionSuppressesRareGroups) {
  for (int i = 0; i < 3; ++i) {
    auto r = ok("SELECT region, COUNT(DISTINCT patient_id) FROM visits GROUP BY region");
    std::set<std::string> seen;
    for (const auto& row : r.rows) seen.insert(std::get<std::string>(row[0]));
    EXPECT_FALSE(seen.contains("tiny")) << "a single-patient group must be suppressed";
    EXPECT_EQ(seen.size(), 4u);
    for (const auto& row : r.rows) EXPECT_NEAR(double(std::get<std::int64_t>(row[1])), 150.0, 25.0);
  }
}

TEST_F(QueryServiceTest, AvgAndSumWithBounds) {
  auto r = ok("SET laplace.epsilon = 2; SELECT AVG(stay), SUM(stay) FROM visits");
  const double avg = std::get<double>(r.rows[0][0]);
  const double sum = std::get<double>(r.rows[0][1]);
  EXPECT_NEAR(avg, truth_.stay_sum / double(truth_.visits), 1.0);
  EXPECT_NEAR(sum, truth_.stay_sum, truth_.stay_sum * 0.05);
  EXPECT_GE(avg, 0.0);
  EXPECT_LE(avg, 30.0);
}

TEST_F(QueryServiceTest, JoinOnPrivacyUnitAndPostProcessing) {
  auto r = ok("SELECT v.dept, COUNT(*) AS c, AVG(p.age) AS a FROM visits v JOIN patients p ON v.patient_id = p.patient_id "
              "GROUP BY v.dept HAVING COUNT(*) > 100 ORDER BY c DESC LIMIT 5");
  ASSERT_EQ(r.rows.size(), 2u);  // neuro (≈0) is filtered by HAVING
  EXPECT_GE(std::get<std::int64_t>(r.rows[0][1]), std::get<std::int64_t>(r.rows[1][1]));
  EXPECT_EQ(r.columns[2].type, DataType::Float64);
}

TEST_F(QueryServiceTest, ExplainPrivacyIsFree) {
  auto r = ok("EXPLAIN PRIVACY SELECT region, COUNT(*), AVG(stay) FROM visits GROUP BY region");
  EXPECT_EQ(spent(), 0u);
  EXPECT_GE(r.rows.size(), 4u);  // selection + count + avg.sum + avg.count + total
  EXPECT_EQ(std::get<std::string>(r.rows.back()[0]), "total");
  EXPECT_LE(std::get<double>(r.rows.back()[3]), 1.0);  // split remainder is not charged
  EXPECT_GT(std::get<double>(r.rows.back()[3]), 0.99999);
}

TEST_F(QueryServiceTest, BudgetExhaustionAndPersistence) {
  ok("SET laplace.epsilon = 2");
  for (int i = 0; i < 10; ++i) ok("SELECT COUNT(*) FROM visits");
  EXPECT_EQ(spent(), 20'000'000u);
  EXPECT_EQ(code_of("SELECT COUNT(*) FROM visits"), Code::BudgetExhausted);
  ledger_.reset();
  svc_.reset();
  auto reopened = privacy::BudgetLedger::open(dir_ / "data" / "ledger.wal").value();
  EXPECT_EQ(reopened->state(ds_)->spent.eps_micro, 20'000'000u);
}

TEST_F(QueryServiceTest, ApprovalFlowIsOneTime) {
  const std::string q = "SELECT COUNT(*) FROM visits";
  ok("SET laplace.epsilon = 3");
  auto r = run(q);
  ASSERT_FALSE(r);
  ASSERT_EQ(r.error().code, Code::ApprovalRequired);
  EXPECT_EQ(spent(), 0u);
  auto evs = svc_->events().read_after(0, std::chrono::milliseconds(0));
  auto req = std::ranges::find_if(evs, [](const EngineEvent& e) { return e.type == "APPROVAL_REQUESTED"; });
  ASSERT_NE(req, evs.end());
  ASSERT_FALSE(req->approval_id.empty());
  ASSERT_FALSE(req->sql_hash.empty());

  svc_->add_approval({req->approval_id, ds_, "u-analyst", req->sql_hash, 4'000'000'000});
  ok("SET laplace.approval = '" + req->approval_id + "'");
  // Same query with different whitespace/case: same canonical hash.
  ok("select   count(*)\n from VISITS");
  EXPECT_EQ(spent(), 3'000'000u);
  EXPECT_EQ(code_of(q), Code::ApprovalInvalid);  // single use

  // An approval does not transfer to a different query.
  svc_->add_approval({"other", ds_, "u-analyst", req->sql_hash, 4'000'000'000});
  ok("SET laplace.approval = 'other'");
  EXPECT_EQ(code_of("SELECT COUNT(*) FROM patients"), Code::ApprovalInvalid);
  EXPECT_EQ(code_of("SET laplace.epsilon = 6"), Code::EpsilonTooLarge);
}

TEST_F(QueryServiceTest, SessionCommandsAndCompatibility) {
  EXPECT_EQ(code_of("SET laplace.epsilon = 'abc'"), Code::InvalidArgument);
  EXPECT_EQ(code_of("SET laplace.bogus = 1"), Code::InvalidArgument);
  auto r = ok("SET laplace.epsilon = 0.5; SHOW laplace.epsilon");
  EXPECT_EQ(std::get<std::string>(r.rows[0][0]), "0.5");
  r = ok("SELECT version()");
  EXPECT_NE(std::get<std::string>(r.rows[0][0]).find("LaplaceDB"), std::string::npos);
  r = ok("SELECT current_database()");
  EXPECT_EQ(std::get<std::string>(r.rows[0][0]), "hospital");
  r = ok("BEGIN");
  EXPECT_EQ(r.command_tag, "BEGIN");
  auto cols = svc_->describe(session_, "SELECT dept, COUNT(*) AS n FROM visits GROUP BY dept").value();
  ASSERT_EQ(cols.size(), 2u);
  EXPECT_EQ(cols[1].name, "n");
  EXPECT_EQ(spent(), 0u);
}

TEST_F(QueryServiceTest, EventsAreEmittedForAudit) {
  ok("SELECT COUNT(*) FROM visits");
  (void)run("SELECT * FROM visits");
  auto evs = svc_->events().read_after(0, std::chrono::milliseconds(0));
  ASSERT_GE(evs.size(), 2u);
  EXPECT_EQ(evs[0].type, "QUERY_EXECUTED");
  EXPECT_EQ(evs[0].eps_micro, 1'000'000u);
  EXPECT_EQ(evs[1].type, "QUERY_REJECTED");
  EXPECT_EQ(evs[1].error_code, "LDB01");
  EXPECT_LT(evs[0].seq, evs[1].seq);
}

}  // namespace
}  // namespace ldb::server

namespace ldb::server {
namespace {

TEST(EventLogFile, SurvivesRestartAndContinuesSequence) {
  const auto dir = std::filesystem::temp_directory_path() / ("ldb-events-" + std::to_string(::getpid()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto path = dir / "events.jsonl";
  {
    EventLog log;
    ASSERT_TRUE(log.open_file(path));
    for (int i = 0; i < 3; ++i) {
      EngineEvent e;
      e.type = "APPROVAL_REQUESTED";
      e.approval_id = "a" + std::to_string(i);
      e.sql = "SELECT 'x\ny' -- \"quoted\"";
      e.eps_micro = 3'000'000;
      log.append(std::move(e));
    }
  }
  std::ofstream(path, std::ios::app) << R"({"seq":4,"ty)";  // torn tail of a crashed write
  {
    EventLog log;
    ASSERT_TRUE(log.open_file(path));
    auto evs = log.read_after(0, std::chrono::milliseconds(0));
    ASSERT_EQ(evs.size(), 3u);
    EXPECT_EQ(evs[1].approval_id, "a1");
    EXPECT_EQ(evs[1].sql, "SELECT 'x\ny' -- \"quoted\"");
    EXPECT_EQ(evs[2].eps_micro, 3'000'000u);
    EngineEvent e;
    e.type = "QUERY_EXECUTED";
    EXPECT_EQ(log.append(std::move(e)), 4u) << "sequence continues after restart";
  }
  {
    EventLog log;
    ASSERT_TRUE(log.open_file(path));
    auto evs = log.read_after(3, std::chrono::milliseconds(0));
    ASSERT_EQ(evs.size(), 1u);
    EXPECT_EQ(evs[0].type, "QUERY_EXECUTED");
  }
  std::filesystem::remove_all(dir);
}

}  // namespace
}  // namespace ldb::server
