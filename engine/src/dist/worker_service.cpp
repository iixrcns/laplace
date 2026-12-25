#include "dist/worker_service.h"

#include <fcntl.h>
#include <unistd.h>

#include <format>
#include <optional>
#include <regex>
#include <set>
#include <thread>

#include "common/cancel_watcher.h"
#include "common/fs.h"
#include "dist/fragment.h"
#include "dist/proto_convert.h"
#include "exec/partial_codec.h"
#include "storage/table_store.h"

namespace ldb::dist {

namespace fs = std::filesystem;
namespace v1 = laplacedb::v1;

Result<std::unique_ptr<WorkerService>> WorkerService::open(WorkerOptions opts) {
  auto cat = catalog::Catalog::open(opts.data_dir);
  if (!cat) return std::unexpected(cat.error());
  if (opts.threads == 0) opts.threads = std::max(1u, std::thread::hardware_concurrency());
  std::unique_ptr<WorkerService> w(new WorkerService(std::move(opts)));
  w->catalog_ = std::shared_ptr<catalog::Catalog>(std::move(*cat));
  return w;
}

grpc::Status WorkerService::check_key(grpc::ServerContext* ctx) const {
  if (opts_.insecure) return grpc::Status::OK;
  const auto& md = ctx->client_metadata();
  auto it = md.find("x-engine-key");
  if (it == md.end() || std::string(it->second.data(), it->second.size()) != opts_.engine_key)
    return {grpc::StatusCode::UNAUTHENTICATED, "missing or invalid x-engine-key"};
  return grpc::Status::OK;
}

std::shared_ptr<catalog::Catalog> WorkerService::catalog() const {
  std::lock_guard lock(mu_);
  return catalog_;
}

bool WorkerService::valid_relative_path(const std::string& p) {
  static const std::regex re(R"(^datasets/[0-9]+/[a-z_][a-z0-9_]{0,62}/shard-[0-9]+/(seg-[0-9]+\.lseg|manifest\.json)$)");
  return std::regex_match(p, re);
}

grpc::Status WorkerService::ExecuteFragment(grpc::ServerContext* ctx, const v1::FragmentRequest* req,
                                            v1::FragmentResponse* resp) {
  if (auto s = check_key(ctx); !s.ok()) return s;
  FragmentSpec spec = from_proto(*req);
  // Cancellation: a background watcher flips the stop token when the call is cancelled.
  std::stop_source stop;
  std::optional<CancelWatcher> watcher(std::in_place, [ctx] { return ctx->IsCancelled(); }, stop);
  std::size_t n_aggs = 0;
  auto part = run_fragment(*catalog(), spec, opts_.threads, stop.get_token(), &n_aggs);
  watcher.reset();
  if (!part) {
    resp->set_sqlstate(std::string(sqlstate(part.error().code)));
    resp->set_message(part.error().message);
    return grpc::Status::OK;
  }
  resp->set_rows_scanned(part->rows_scanned);
  auto bytes = exec::encode_partial(*part, n_aggs);
  resp->set_partial(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
  return grpc::Status::OK;
}

grpc::Status WorkerService::PushCatalog(grpc::ServerContext* ctx, const v1::CatalogSnapshot* req, v1::WorkerAck* resp) {
  if (auto s = check_key(ctx); !s.ok()) return s;
  std::lock_guard lock(mu_);
  if (auto r = write_file_atomic(opts_.data_dir / "catalog.json", req->catalog_json()); !r) {
    resp->set_error(r.error().message);
    return grpc::Status::OK;
  }
  auto cat = catalog::Catalog::open(opts_.data_dir);
  if (!cat) {
    resp->set_error(cat.error().message);
    return grpc::Status::OK;
  }
  catalog_ = std::shared_ptr<catalog::Catalog>(std::move(*cat));  // running fragments keep the old one
  resp->set_ok(true);
  return grpc::Status::OK;
}

grpc::Status WorkerService::PushFiles(grpc::ServerContext* ctx, grpc::ServerReader<v1::FileChunk>* reader,
                                      v1::WorkerAck* resp) {
  if (auto s = check_key(ctx); !s.ok()) return s;
  v1::FileChunk chunk;
  std::string current;  // relative path of the file being received
  std::string body;
  auto fail = [&](std::string msg) {
    resp->set_ok(false);
    resp->set_error(std::move(msg));
    return grpc::Status::OK;
  };
  while (reader->Read(&chunk)) {
    if (!chunk.path().empty()) {
      if (!current.empty()) return fail(std::format("file {} was not terminated", current));
      if (!valid_relative_path(chunk.path())) return fail(std::format("rejected path \"{}\"", chunk.path()));
      current = chunk.path();
      body.clear();
    }
    if (current.empty()) return fail("chunk without a path");
    body += chunk.data();
    if (body.size() > (1ull << 31)) return fail("file too large");
    if (!chunk.last()) continue;

    const fs::path target = opts_.data_dir / current;
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    if (ec) return fail(ec.message());
    if (auto r = write_file_atomic(target, body); !r) return fail(r.error().message);
    if (target.filename() == "manifest.json") {
      // The new manifest is safely on disk, so files it doesn't list can go.
      auto m = storage::Manifest::load(target.parent_path());
      if (!m) return fail(m.error().message);
      std::set<std::string> live;
      for (const auto& seg : m->segments) live.insert(seg.file);
      for (const auto& e : fs::directory_iterator(target.parent_path(), ec))
        if (e.path().extension() == ".lseg" && !live.contains(e.path().filename().string())) fs::remove(e.path(), ec);
    }
    current.clear();
  }
  if (!current.empty()) return fail(std::format("stream ended inside {}", current));
  resp->set_ok(true);
  return grpc::Status::OK;
}

grpc::Status WorkerService::Health(grpc::ServerContext* ctx, const v1::HealthRequest*, v1::HealthResponse* resp) {
  if (auto s = check_key(ctx); !s.ok()) return s;
  resp->set_node_id(opts_.node_id);
  auto cat = catalog();
  resp->set_catalog_datasets(cat->datasets().size());
  std::set<std::uint32_t> shards;
  std::error_code ec;
  const fs::path root = opts_.data_dir / "datasets";
  if (fs::exists(root, ec))
    for (const auto& e : fs::recursive_directory_iterator(root, ec)) {
      const std::string name = e.path().filename().string();
      if (e.is_directory() && name.starts_with("shard-")) shards.insert(std::uint32_t(std::stoul(name.substr(6))));
    }
  for (auto s : shards) resp->add_shards(s);
  return grpc::Status::OK;
}

}  // namespace ldb::dist
