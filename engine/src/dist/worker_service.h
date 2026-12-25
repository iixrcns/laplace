#pragma once

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#include <grpcpp/grpcpp.h>

#include "catalog/catalog.h"
#include "worker.grpc.pb.h"

namespace ldb::dist {

struct WorkerOptions {
  std::filesystem::path data_dir;
  std::string engine_key;  // expected in metadata `x-engine-key`
  bool insecure = false;   // dev only: accept calls without the key
  std::string node_id;
  unsigned threads = 0;
};

// Worker node (SPEC §9): keeps shard files and runs query fragments. It never adds noise and
// never picks privacy parameters, those come with each request.
class WorkerService final : public laplacedb::v1::Worker::Service {
 public:
  static Result<std::unique_ptr<WorkerService>> open(WorkerOptions opts);

  grpc::Status ExecuteFragment(grpc::ServerContext*, const laplacedb::v1::FragmentRequest*,
                               laplacedb::v1::FragmentResponse*) override;
  grpc::Status PushCatalog(grpc::ServerContext*, const laplacedb::v1::CatalogSnapshot*,
                           laplacedb::v1::WorkerAck*) override;
  grpc::Status PushFiles(grpc::ServerContext*, grpc::ServerReader<laplacedb::v1::FileChunk>*,
                         laplacedb::v1::WorkerAck*) override;
  grpc::Status Health(grpc::ServerContext*, const laplacedb::v1::HealthRequest*,
                      laplacedb::v1::HealthResponse*) override;

  // Validates a pushed relative path: datasets/<digits>/<ident>/shard-<digits>/<file>.
  static bool valid_relative_path(const std::string& p);

 private:
  explicit WorkerService(WorkerOptions opts) : opts_(std::move(opts)) {}
  grpc::Status check_key(grpc::ServerContext* ctx) const;
  std::shared_ptr<catalog::Catalog> catalog() const;

  WorkerOptions opts_;
  mutable std::mutex mu_;
  std::shared_ptr<catalog::Catalog> catalog_;
};

}  // namespace ldb::dist
