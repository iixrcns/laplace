#pragma once

// EngineAdmin gRPC service (SPEC §10): control plane <-> coordinator.

#include <atomic>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include "catalog/catalog.h"
#include "engine_admin.grpc.pb.h"
#include "privacy/budget_ledger.h"
#include "server/query_service.h"
#include "storage/table_store.h"

namespace ldb::server {

namespace v1 = laplacedb::v1;

struct AdminOptions {
  std::string engine_key;        // shared secret expected in metadata `x-engine-key`
  bool insecure = false;         // accept calls without the key (dev only)
  std::filesystem::path import_root;  // file:// sources must live under this directory
  std::filesystem::path data_dir;     // https downloads go to data_dir/tmp
  std::string address;                // advertised in ClusterStatus
  std::function<std::uint64_t()> queries_total;  // optional, for ClusterStatus
  // Distributed mode (SPEC §9): send a new table to the workers BEFORE it is marked Done, and
  // push the catalog on every change. Left unset on a single node.
  std::function<Result<>(std::uint64_t dataset, const std::string& table)> on_table_imported;
  std::function<void()> on_catalog_changed;
  // Optional: extra nodes for ClusterStatus (workers).
  std::function<void(v1::ClusterStatusResponse*)> describe_cluster;
};

class AdminService final : public laplacedb::v1::EngineAdmin::Service {
 public:
  AdminService(catalog::Catalog& catalog, privacy::BudgetLedger& ledger, QueryService& queries, AdminOptions opts);
  ~AdminService() override;

  using Ctx = grpc::ServerContext;
  using Status = grpc::Status;

  Status CreateDataset(Ctx*, const v1::CreateDatasetRequest*, v1::CreateDatasetResponse*) override;
  Status InferSchema(Ctx*, const v1::InferSchemaRequest*, v1::InferSchemaResponse*) override;
  Status StartImport(Ctx*, const v1::StartImportRequest*, v1::ImportJob*) override;
  Status GetImportStatus(Ctx*, const v1::ImportJobId*, v1::ImportJob*) override;
  Status PushAuth(Ctx*, const v1::AuthSnapshot*, v1::Ack*) override;
  Status PushPolicy(Ctx*, const v1::PolicySnapshot*, v1::Ack*) override;
  Status GrantApproval(Ctx*, const v1::Approval*, v1::Ack*) override;
  Status ExecuteQuery(Ctx*, const v1::QueryRequest*, v1::QueryResponse*) override;
  Status ExplainPrivacy(Ctx*, const v1::QueryRequest*, v1::ExplainResponse*) override;
  Status GetBudget(Ctx*, const v1::DatasetRef*, v1::Budget*) override;
  Status ClusterStatus(Ctx*, const v1::Empty*, v1::ClusterStatusResponse*) override;
  Status StreamEvents(Ctx*, const v1::EventsRequest*, grpc::ServerWriter<v1::EngineEvent>*) override;

 private:
  struct Job {
    v1::ImportJob pb;
    bool finished = false;
  };
  Status check_key(Ctx* ctx) const;
  Result<std::filesystem::path> resolve_file_uri(const std::string& uri) const;
  Result<std::filesystem::path> fetch_https(const std::string& uri, std::uint64_t max_bytes);
  void run_import(std::string job_id, std::filesystem::path csv, bool temp, std::string uri, std::uint64_t ds,
                  std::string table, std::vector<storage::ColumnDef> schema, std::string unit,
                  std::uint32_t shards);
  void emit_progress(const std::string& job_id, std::uint64_t ds, std::uint64_t rows, const std::string& msg);

  catalog::Catalog& catalog_;
  privacy::BudgetLedger& ledger_;
  QueryService& queries_;
  AdminOptions opts_;

  std::mutex mu_;
  std::map<std::string, Job> jobs_;
  std::set<std::pair<std::uint64_t, std::string>> running_tables_;
  std::list<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>> workers_;
};

}  // namespace ldb::server
