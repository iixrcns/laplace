#include "server/admin_service.h"

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>

namespace ldb::server {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

constexpr char kKey[] = "secret-key";

class AdminServiceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::temp_directory_path() / ("ldb-admin-" + std::to_string(::getpid()));
    fs::remove_all(dir_);
    fs::create_directories(dir_ / "import");
    catalog_ = catalog::Catalog::open(dir_ / "data").value();
    ledger_ = privacy::BudgetLedger::open(dir_ / "data" / "ledger.wal").value();
    queries_ = std::make_unique<QueryService>(*catalog_, *ledger_, QueryServiceOptions{2});
    AdminOptions o;
    o.engine_key = kKey;
    o.import_root = dir_ / "import";
    o.data_dir = dir_ / "data";
    service_ = std::make_unique<AdminService>(*catalog_, *ledger_, *queries_, o);
    grpc::ServerBuilder b;
    int port = 0;
    b.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    b.RegisterService(service_.get());
    server_ = b.BuildAndStart();
    ASSERT_TRUE(server_);
    ASSERT_NE(port, 0);
    stub_ = v1::EngineAdmin::NewStub(grpc::CreateChannel(std::format("127.0.0.1:{}", port), grpc::InsecureChannelCredentials()));
  }
  void TearDown() override {
    server_->Shutdown(std::chrono::system_clock::now() + 1s);
    server_->Wait();
    server_.reset();
    service_.reset();
    queries_.reset();
    fs::remove_all(dir_);
  }

  std::unique_ptr<grpc::ClientContext> ctx(bool key = true) {
    auto c = std::make_unique<grpc::ClientContext>();
    if (key) c->AddMetadata("x-engine-key", kKey);
    c->set_deadline(std::chrono::system_clock::now() + 20s);
    return c;
  }

  v1::QueryResponse query(const std::string& sql, std::map<std::string, std::string> settings = {}) {
    v1::QueryRequest r;
    r.set_user_id("u1");
    r.set_dataset_id(ds_);
    r.set_sql(sql);
    for (auto& [k, v] : settings) (*r.mutable_settings())[k] = v;
    v1::QueryResponse resp;
    auto c = ctx();
    auto st = stub_->ExecuteQuery(c.get(), r, &resp);
    EXPECT_TRUE(st.ok()) << st.error_message();
    return resp;
  }

  fs::path dir_;
  std::unique_ptr<catalog::Catalog> catalog_;
  std::unique_ptr<privacy::BudgetLedger> ledger_;
  std::unique_ptr<QueryService> queries_;
  std::unique_ptr<AdminService> service_;
  std::unique_ptr<grpc::Server> server_;
  std::unique_ptr<v1::EngineAdmin::Stub> stub_;
  std::uint64_t ds_ = 0;
};

TEST_F(AdminServiceTest, RequiresEngineKey) {
  v1::DatasetRef r;
  v1::Budget b;
  auto c = ctx(false);
  EXPECT_EQ(stub_->GetBudget(c.get(), r, &b).error_code(), grpc::StatusCode::UNAUTHENTICATED);
  grpc::ClientContext bad;
  bad.AddMetadata("x-engine-key", "nope");
  EXPECT_EQ(stub_->GetBudget(&bad, r, &b).error_code(), grpc::StatusCode::UNAUTHENTICATED);
}

TEST_F(AdminServiceTest, PathTraversalRejected) {
  std::ofstream(dir_ / "secret.csv") << "a\n1\n";
  for (auto uri : {"file://" + (dir_ / "import" / ".." / "secret.csv").string(), "file://" + (dir_ / "secret.csv").string(),
                   std::string("file://relative.csv")}) {
    v1::InferSchemaRequest r;
    r.set_source_uri(uri);
    v1::InferSchemaResponse resp;
    auto c = ctx();
    EXPECT_FALSE(stub_->InferSchema(c.get(), r, &resp).ok()) << uri;
  }
}

TEST_F(AdminServiceTest, FullFlow) {
  // dataset
  {
    v1::CreateDatasetRequest r;
    r.set_name("hospital");
    r.set_privacy_unit("patient_id");
    r.set_epsilon_total_micro(20'000'000);
    r.set_delta_total_pico(100'000'000);
    r.set_shard_count(2);
    v1::CreateDatasetResponse resp;
    auto c = ctx();
    ASSERT_TRUE(stub_->CreateDataset(c.get(), r, &resp).ok());
    ds_ = resp.dataset_id();
    ASSERT_NE(ds_, 0u);
  }
  // csv + infer
  std::string csv = "patient_id,visits\n";
  for (int i = 1; i <= 300; ++i) csv += std::format("{},{}\n", i, i % 5);
  const fs::path file = dir_ / "import" / "p.csv";
  std::ofstream(file) << csv;
  const std::string uri = "file://" + file.string();
  v1::InferSchemaResponse inferred;
  {
    v1::InferSchemaRequest r;
    r.set_source_uri(uri);
    auto c = ctx();
    ASSERT_TRUE(stub_->InferSchema(c.get(), r, &inferred).ok());
    ASSERT_EQ(inferred.columns_size(), 2);
    EXPECT_EQ(inferred.columns(0).type(), v1::INT64);
  }
  // import
  v1::ImportJob job;
  {
    v1::StartImportRequest r;
    r.set_dataset_id(ds_);
    r.set_table("patients");
    r.set_source_uri(uri);
    for (auto& col : inferred.columns()) {
      auto* n = r.add_columns();
      *n = col;
      n->set_is_privacy_unit(col.name() == "patient_id");
      if (col.name() == "visits") {
        n->set_lower_bound(0);
        n->set_upper_bound(10);
      }
    }
    auto c = ctx();
    auto st = stub_->StartImport(c.get(), r, &job);
    ASSERT_TRUE(st.ok()) << st.error_message();
    ASSERT_FALSE(job.job_id().empty());
  }
  for (int i = 0; i < 200 && job.state() != v1::ImportJob::DONE && job.state() != v1::ImportJob::FAILED; ++i) {
    std::this_thread::sleep_for(50ms);
    v1::ImportJobId id;
    id.set_job_id(job.job_id());
    auto c = ctx();
    ASSERT_TRUE(stub_->GetImportStatus(c.get(), id, &job).ok());
  }
  ASSERT_EQ(job.state(), v1::ImportJob::DONE) << (job.errors_size() ? job.errors(0) : "");
  EXPECT_EQ(job.rows_imported(), 300u);

  // auth + policy
  {
    v1::AuthSnapshot a;
    a.set_version(1);
    auto* g = a.add_grants();
    g->set_user_id("u1");
    g->add_dataset_ids(ds_);
    v1::Ack ack;
    auto c = ctx();
    ASSERT_TRUE(stub_->PushAuth(c.get(), a, &ack).ok());
    v1::PolicySnapshot p;
    p.set_dataset_id(ds_);
    p.set_version(1);
    p.set_max_epsilon_micro(5'000'000);
    p.set_auto_approve_epsilon_micro(2'000'000);
    p.set_default_epsilon_micro(1'000'000);
    p.set_default_delta_pico(1'000'000);
    p.set_max_groups(1);
    p.set_max_rows(3);
    auto c2 = ctx();
    ASSERT_TRUE(stub_->PushPolicy(c2.get(), p, &ack).ok());
  }

  // count
  auto r1 = query("SELECT COUNT(*) FROM patients");
  ASSERT_FALSE(r1.has_error()) << r1.error().message();
  ASSERT_EQ(r1.rows_size(), 1);
  ASSERT_GE(r1.mechanisms_size(), 1);
  EXPECT_EQ(r1.mechanisms(0).output_column(), 0);
  EXPECT_GT(r1.epsilon_spent_micro(), 0u);

  // privacy violation
  auto r2 = query("SELECT * FROM patients");
  ASSERT_TRUE(r2.has_error());
  EXPECT_EQ(r2.error().sqlstate(), "LDB01");

  // approval
  auto r3 = query("SELECT COUNT(*) FROM patients", {{"laplace.epsilon", "3"}});
  ASSERT_TRUE(r3.has_error());
  EXPECT_EQ(r3.error().sqlstate(), "LDB03");
  ASSERT_FALSE(r3.error().approval_id().empty());
  ASSERT_FALSE(r3.error().sql_hash().empty());
  {
    v1::Approval a;
    a.set_approval_id(r3.error().approval_id());
    a.set_dataset_id(ds_);
    a.set_user_id("u1");
    a.set_sql_hash(r3.error().sql_hash());
    a.set_expires_at_unix(4'000'000'000);
    v1::Ack ack;
    auto c = ctx();
    ASSERT_TRUE(stub_->GrantApproval(c.get(), a, &ack).ok());
  }
  auto r4 = query("SELECT COUNT(*) FROM patients", {{"laplace.epsilon", "3"}, {"laplace.approval", r3.error().approval_id()}});
  EXPECT_FALSE(r4.has_error()) << r4.error().message();

  // explain does not spend
  auto budget = [&] {
    v1::DatasetRef r;
    r.set_dataset_id(ds_);
    v1::Budget b;
    auto c = ctx();
    EXPECT_TRUE(stub_->GetBudget(c.get(), r, &b).ok());
    return b;
  };
  const auto before = budget();
  {
    v1::QueryRequest r;
    r.set_user_id("u1");
    r.set_dataset_id(ds_);
    r.set_sql("EXPLAIN PRIVACY SELECT COUNT(*) FROM patients");
    v1::ExplainResponse e;
    auto c = ctx();
    ASSERT_TRUE(stub_->ExplainPrivacy(c.get(), r, &e).ok());
    ASSERT_FALSE(e.has_error()) << e.error().message();
    EXPECT_GE(e.mechanisms_size(), 1);
    EXPECT_EQ(e.mechanisms(0).mechanism(), "discrete laplace");
    EXPECT_GT(e.epsilon_cost_micro(), 0u);
    EXPECT_FALSE(e.sql_hash().empty());
    EXPECT_FALSE(e.requires_approval());
  }
  const auto after = budget();
  EXPECT_EQ(before.epsilon_spent_micro(), after.epsilon_spent_micro());
  EXPECT_GT(after.epsilon_spent_micro(), 0u);

  // events
  {
    auto c = ctx();
    v1::EventsRequest er;
    er.set_after_seq(0);
    auto reader = stub_->StreamEvents(c.get(), er);
    std::set<std::string> types;
    v1::EngineEvent ev;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline && reader->Read(&ev)) {
      types.insert(ev.type());
      if (types.contains("QUERY_EXECUTED") && types.contains("APPROVAL_REQUESTED") && types.contains("IMPORT_PROGRESS")) break;
    }
    c->TryCancel();
    EXPECT_TRUE(types.contains("QUERY_EXECUTED"));
    EXPECT_TRUE(types.contains("APPROVAL_REQUESTED"));
    EXPECT_TRUE(types.contains("IMPORT_PROGRESS"));
  }
}

}  // namespace
}  // namespace ldb::server
