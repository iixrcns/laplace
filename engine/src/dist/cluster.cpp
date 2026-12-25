#include "dist/cluster.h"

#include <format>
#include <fstream>
#include <thread>

#include "common/fs.h"
#include "dist/proto_convert.h"
#include "exec/partial_codec.h"
#include "storage/table_store.h"

namespace ldb::dist {

namespace fs = std::filesystem;
namespace v1 = laplacedb::v1;

namespace {

Code code_from_sqlstate(const std::string& s) {
  if (s == "57014") return Code::QueryCanceled;
  if (s == "XX001") return Code::Corruption;
  if (s == "58030") return Code::IoError;
  if (s == "22023") return Code::InvalidArgument;
  return Code::Internal;
}

std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

}  // namespace

Cluster::Cluster(const catalog::Catalog& catalog, std::vector<std::string> worker_addrs, std::string engine_key)
    : catalog_(catalog), key_(std::move(engine_key)) {
  for (auto& a : worker_addrs) {
    grpc::ChannelArguments args;
    args.SetMaxReceiveMessageSize(512 * 1024 * 1024);
    auto ch = grpc::CreateCustomChannel(a, grpc::InsecureChannelCredentials(), args);
    workers_.push_back({a, v1::Worker::NewStub(ch)});
  }
}

void Cluster::prepare(grpc::ClientContext& ctx, std::chrono::seconds deadline) const {
  ctx.AddMetadata("x-engine-key", key_);
  ctx.set_deadline(std::chrono::system_clock::now() + deadline);
}

Result<exec::PartialResult> Cluster::run(const plan::BoundQuery& q, const privacy::PrivacyPlan& plan,
                                         const std::string& query_id, const std::string& canonical_sql,
                                         std::stop_token stop) {
  const std::size_t W = workers_.size();
  std::vector<std::vector<std::uint32_t>> shards(W);
  for (std::uint32_t s = 0; s < q.dataset->shard_count; ++s) shards[owner_of(s)].push_back(s);

  std::vector<Result<exec::PartialResult>> parts(W, exec::PartialResult{});
  {
    std::vector<std::jthread> calls;
    for (std::size_t w = 0; w < W; ++w) {
      if (shards[w].empty()) continue;
      calls.emplace_back([&, w] {
        const v1::FragmentRequest req = to_proto(make_fragment(query_id, q.dataset->id, canonical_sql, plan, shards[w]));
        v1::FragmentResponse resp;
        grpc::ClientContext ctx;
        prepare(ctx, std::chrono::seconds(300));
        std::stop_callback cancel(stop, [&] { ctx.TryCancel(); });
        const grpc::Status st = workers_[w].stub->ExecuteFragment(&ctx, req, &resp);
        if (!st.ok()) {
          parts[w] = stop.stop_requested()
                         ? err(Code::QueryCanceled, "canceling statement due to user request")
                         : err(Code::IoError, std::format("worker {} unavailable: {}", workers_[w].addr, st.error_message()),
                               "the query was not charged; retry when the cluster is healthy");
          return;
        }
        if (!resp.sqlstate().empty()) {
          parts[w] = err(code_from_sqlstate(resp.sqlstate()),
                         std::format("worker {}: {}", workers_[w].addr, resp.message()));
          return;
        }
        const auto* data = reinterpret_cast<const std::byte*>(resp.partial().data());
        parts[w] = exec::decode_partial({data, resp.partial().size()}, q.aggs.size());
      });
    }
  }
  exec::PartialResult merged;
  for (auto& p : parts) {
    if (!p) return std::unexpected(p.error());
    merged.merge(std::move(*p));
  }
  return merged;
}

Result<> Cluster::push_catalog() {
  auto text = read_text_file(catalog_.data_dir() / "catalog.json");
  if (!text) return std::unexpected(text.error());
  v1::CatalogSnapshot snap;
  snap.set_catalog_json(*text);
  for (auto& n : workers_) {
    grpc::ClientContext ctx;
    prepare(ctx, std::chrono::seconds(30));
    v1::WorkerAck ack;
    const auto st = n.stub->PushCatalog(&ctx, snap, &ack);
    if (!st.ok()) return err(Code::IoError, std::format("worker {}: {}", n.addr, st.error_message()));
    if (!ack.ok()) return err(Code::IoError, std::format("worker {}: {}", n.addr, ack.error()));
  }
  return {};
}

Result<> Cluster::push_table(std::uint64_t dataset, const std::string& table) {
  LDB_TRY(push_catalog());  // workers must know the table's schema before it is queried
  auto ds = catalog_.dataset(dataset);
  if (!ds) return err(Code::InvalidArgument, std::format("dataset {} not found", dataset));
  const fs::path table_dir = catalog_.table_dir(dataset, table);
  const fs::path root = catalog_.data_dir();

  for (std::size_t w = 0; w < workers_.size(); ++w) {
    grpc::ClientContext ctx;
    prepare(ctx, std::chrono::seconds(600));
    v1::WorkerAck ack;
    auto writer = workers_[w].stub->PushFiles(&ctx, &ack);
    auto send_file = [&](const fs::path& file) -> Result<> {
      auto bytes = read_file(file);
      if (!bytes) return std::unexpected(bytes.error());
      const std::string rel = fs::relative(file, root).generic_string();
      constexpr std::size_t kChunk = 1 << 20;
      std::size_t off = 0;
      do {
        v1::FileChunk c;
        if (off == 0) c.set_path(rel);
        const std::size_t n = std::min(kChunk, bytes->size() - off);
        c.set_data(reinterpret_cast<const char*>(bytes->data()) + off, n);
        off += n;
        c.set_last(off == bytes->size());
        if (!writer->Write(c)) return err(Code::IoError, std::format("worker {}: stream closed", workers_[w].addr));
      } while (off < bytes->size());
      return {};
    };
    for (std::uint32_t s = 0; s < ds->shard_count; ++s) {
      if (owner_of(s) != w) continue;
      const fs::path shard = table_dir / std::format("shard-{}", s);
      auto segs = storage::shard_segments(shard);
      if (!segs) return std::unexpected(segs.error());
      for (const auto& seg : *segs) LDB_TRY(send_file(seg));
      LDB_TRY(send_file(shard / "manifest.json"));  // last: publishes the shard atomically
    }
    writer->WritesDone();
    const auto st = writer->Finish();
    if (!st.ok()) return err(Code::IoError, std::format("worker {}: {}", workers_[w].addr, st.error_message()));
    if (!ack.ok()) return err(Code::IoError, std::format("worker {}: {}", workers_[w].addr, ack.error()));
  }
  return {};
}

void Cluster::describe(v1::ClusterStatusResponse* resp) {
  for (std::size_t w = 0; w < workers_.size(); ++w) {
    auto* n = resp->add_nodes();
    n->set_id(std::format("worker-{}", w));
    n->set_role("worker");
    n->set_address(workers_[w].addr);
    grpc::ClientContext ctx;
    prepare(ctx, std::chrono::seconds(2));
    v1::HealthResponse h;
    const auto st = workers_[w].stub->Health(&ctx, v1::HealthRequest{}, &h);
    n->set_up(st.ok());
    if (st.ok()) {
      n->set_last_seen_unix_ms(now_ms());
      if (!h.node_id().empty()) n->set_id(h.node_id());
    }
    for (std::uint32_t s = 0; s < 1024; ++s) {
      if (owner_of(s) != w) continue;
      bool used = false;
      for (const auto& d : catalog_.datasets()) used = used || s < d->shard_count;
      if (used) n->add_shards(s);
    }
  }
}

}  // namespace ldb::dist
