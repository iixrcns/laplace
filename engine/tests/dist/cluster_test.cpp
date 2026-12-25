#include "dist/cluster.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>
#include <format>
#include <fstream>

#include "dist/worker_service.h"
#include "plan/binder.h"
#include "server/query_service.h"
#include "sql/parser.h"
#include "storage/csv_import.h"

namespace ldb::dist {
namespace {

namespace fs = std::filesystem;

struct WorkerProc {
  std::unique_ptr<WorkerService> svc;
  std::unique_ptr<grpc::Server> server;
  std::string addr;
};

class ClusterTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::temp_directory_path() / ("ldb-cluster-" + std::to_string(::getpid()));
    fs::remove_all(dir_);
    fs::create_directories(dir_);
    for (int w = 0; w < 2; ++w) {
      WorkerProc p;
      p.svc = WorkerService::open({dir_ / std::format("w{}", w), "k", false, std::format("worker-{}", w), 2}).value();
      grpc::ServerBuilder b;
      int port = 0;
      b.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
      b.RegisterService(p.svc.get());
      p.server = b.BuildAndStart();
      ASSERT_TRUE(p.server);
      p.addr = std::format("127.0.0.1:{}", port);
      workers_.push_back(std::move(p));
    }
    cat_ = catalog::Catalog::open(dir_ / "coord").value();
    ledger_ = privacy::BudgetLedger::open(dir_ / "coord" / "ledger.wal").value();
    ds_ = cat_->create_dataset({"h", "pid", {50'000'000, 1'000'000}, 5, 0.01}).value();
    ASSERT_TRUE(ledger_->set_total(ds_, {50'000'000, 1'000'000}));
    std::string csv = "pid,dept,amount\n";
    for (int p = 0; p < 400; ++p)
      for (int v = 0; v < 1 + p % 3; ++v) csv += std::format("{},d{},{}\n", p, p % 4, p % 50);
    std::ofstream(dir_ / "t.csv") << csv;
    auto schema = storage::infer_csv_schema(dir_ / "t.csv").value();
    catalog::TableInfo t;
    t.name = "t";
    for (const auto& c : schema) t.columns.push_back({c.name, c.type, c.name == "pid", {}, {}, {}});
    t.columns[2].lower = 0;
    t.columns[2].upper = 100;
    ASSERT_TRUE(cat_->put_table(ds_, t));
    ASSERT_TRUE(storage::import_csv({dir_ / "t.csv", schema, "pid", 5, cat_->table_dir(ds_, "t")}));
    ASSERT_TRUE(cat_->set_import_status(ds_, "t", catalog::TableInfo::ImportStatus::Done, 0));

    std::vector<std::string> addrs;
    for (auto& w : workers_) addrs.push_back(w.addr);
    cluster_ = std::make_unique<Cluster>(*cat_, addrs, "k");
  }
  void TearDown() override {
    for (auto& w : workers_) w.server->Shutdown();
    fs::remove_all(dir_);
  }

  fs::path dir_;
  std::vector<WorkerProc> workers_;
  std::unique_ptr<catalog::Catalog> cat_;
  std::unique_ptr<privacy::BudgetLedger> ledger_;
  std::unique_ptr<Cluster> cluster_;
  std::uint64_t ds_ = 0;
};

TEST_F(ClusterTest, ShardsAreShippedToOwners) {
  ASSERT_TRUE(cluster_->push_table(ds_, "t")) << "push failed";
  // shard s → worker s % 2: worker 0 holds 0,2,4; worker 1 holds 1,3.
  for (int s = 0; s < 5; ++s) {
    const fs::path shard = fs::path(std::format("datasets/{}/t/shard-{}", ds_, s));
    EXPECT_EQ(fs::exists(dir_ / std::format("w{}", s % 2) / shard / "manifest.json"), true) << s;
    EXPECT_EQ(fs::exists(dir_ / std::format("w{}", 1 - s % 2) / shard / "manifest.json"), false) << s;
  }
  laplacedb::v1::ClusterStatusResponse st;
  cluster_->describe(&st);
  ASSERT_EQ(st.nodes_size(), 2);
  EXPECT_TRUE(st.nodes(0).up());
  EXPECT_EQ(st.nodes(0).id(), "worker-0");
  EXPECT_EQ(st.nodes(0).shards_size(), 3);
}

TEST_F(ClusterTest, DistributedPartialsEqualLocal) {
  ASSERT_TRUE(cluster_->push_table(ds_, "t"));
  auto stmt = sql::parse_one("SELECT dept, COUNT(*), SUM(amount), COUNT(DISTINCT pid) FROM t GROUP BY dept").value();
  const std::string canonical = sql::to_sql(stmt);
  auto q = plan::bind(std::get<sql::SelectStmt>(stmt), cat_->dataset(ds_)).value();
  auto plan = privacy::analyze(q, {1'000'000, 1'000'000, 10, 100, 50}).value();
  LocalShardRunner local(*cat_, 2);
  auto a = local.run(q, plan, "q", canonical, {}).value();
  auto b = cluster_->run(q, plan, "q", canonical, {});
  ASSERT_TRUE(b) << b.error().message;
  ASSERT_EQ(a.groups.size(), b->groups.size());
  for (const auto& [k, g] : a.groups) {
    EXPECT_EQ(b->groups.at(k).units, g.units);
    for (std::size_t i = 0; i < g.aggs.size(); ++i) {
      EXPECT_EQ(b->groups.at(k).aggs[i].count, g.aggs[i].count);
      EXPECT_TRUE(b->groups.at(k).aggs[i].sum_q == g.aggs[i].sum_q);
    }
  }
}

TEST_F(ClusterTest, QueryServiceOverWorkersAndWorkerFailure) {
  ASSERT_TRUE(cluster_->push_table(ds_, "t"));
  server::QueryService svc(*cat_, *ledger_, {2, cluster_.get()});
  server::AuthSnapshot auth;
  auth.tokens[server::sha256_hex("tok")] = {"u", "u", 4'000'000'000};
  auth.grants["u"] = {ds_};
  svc.set_auth(auth);
  auto s = svc.authenticate("u", "h", "tok").value();
  // eps = 0.5 (auto-approve limit), m = 10 -> DLap scale b = 20; tolerance 10b fails with p ~ 5e-5.
  auto r = svc.execute(s, "SET laplace.epsilon = 0.5; SELECT COUNT(*) FROM t", {});
  ASSERT_TRUE(r.back()) << r.back().error().message;
  EXPECT_NEAR(double(std::get<std::int64_t>(r.back()->rows[0][0])), 799.0, 200.0);  // 400 patients, 1..3 visits
  const auto spent = ledger_->state(ds_)->spent.eps_micro;
  EXPECT_GT(spent, 0u);

  workers_[1].server->Shutdown();  // a worker goes down
  auto r2 = svc.execute(s, "SELECT COUNT(*) FROM t", {});
  ASSERT_FALSE(r2.back());
  EXPECT_EQ(r2.back().error().code, Code::IoError);
  EXPECT_EQ(ledger_->state(ds_)->spent.eps_micro, spent) << "a failed distributed query must not be charged";
}

TEST_F(ClusterTest, WorkerRejectsBadKeyAndPaths) {
  Cluster bad(*cat_, {workers_[0].addr}, "wrong");
  EXPECT_FALSE(bad.push_catalog());
  EXPECT_FALSE(WorkerService::valid_relative_path("../etc/passwd"));
  EXPECT_FALSE(WorkerService::valid_relative_path("datasets/1/t/shard-0/../../../x.lseg"));
  EXPECT_FALSE(WorkerService::valid_relative_path("/abs/datasets/1/t/shard-0/seg-000001.lseg"));
  EXPECT_FALSE(WorkerService::valid_relative_path("datasets/1/t/shard-0/evil.sh"));
  EXPECT_TRUE(WorkerService::valid_relative_path("datasets/1/t/shard-0/seg-000001.lseg"));
  EXPECT_TRUE(WorkerService::valid_relative_path("datasets/12/visits_2026/shard-3/manifest.json"));
}

}  // namespace
}  // namespace ldb::dist
