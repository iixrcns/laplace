#pragma once

#include <memory>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "catalog/catalog.h"
#include "dist/fragment.h"
#include "engine_admin.pb.h"
#include "worker.grpc.pb.h"

namespace ldb::dist {

// How the coordinator sees its workers (SPEC §9). Shard s of any dataset lives on worker s % W.
// As a ShardRunner it sends fragments to the owners in parallel and merges what comes back.
class Cluster final : public ShardRunner {
 public:
  Cluster(const catalog::Catalog& catalog, std::vector<std::string> worker_addrs, std::string engine_key);

  std::size_t size() const { return workers_.size(); }
  std::size_t owner_of(std::uint32_t shard) const { return shard % workers_.size(); }

  Result<exec::PartialResult> run(const plan::BoundQuery& q, const privacy::PrivacyPlan& plan,
                                  const std::string& query_id, const std::string& canonical_sql,
                                  std::stop_token stop) override;

  // Pushes catalog.json to every worker.
  Result<> push_catalog();
  // Ships every shard of a table to its owning worker (segments first, manifest last).
  Result<> push_table(std::uint64_t dataset, const std::string& table);
  // Adds one Node per worker (Health RPC) to a ClusterStatus response.
  void describe(laplacedb::v1::ClusterStatusResponse* resp);

 private:
  struct Node {
    std::string addr;
    std::unique_ptr<laplacedb::v1::Worker::Stub> stub;
  };
  void prepare(grpc::ClientContext& ctx, std::chrono::seconds deadline) const;

  const catalog::Catalog& catalog_;
  std::string key_;
  std::vector<Node> workers_;
};

}  // namespace ldb::dist
