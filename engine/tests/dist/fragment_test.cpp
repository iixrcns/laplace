#include "dist/fragment.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>
#include <format>
#include <fstream>

#include "exec/partial_codec.h"
#include "plan/binder.h"
#include "sql/parser.h"
#include "storage/csv_import.h"

namespace ldb::dist {
namespace {

namespace fs = std::filesystem;

class FragmentTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::temp_directory_path() / ("ldb-frag-" + std::to_string(::getpid()));
    fs::remove_all(dir_);
    fs::create_directories(dir_);
    cat_ = catalog::Catalog::open(dir_ / "data").value();
    ds_ = cat_->create_dataset({"h", "pid", {10'000'000, 1'000'000}, 4, 0.01}).value();
    std::string csv = "pid,dept,amount\n";
    for (int p = 0; p < 300; ++p)
      for (int v = 0; v < 1 + p % 3; ++v) csv += std::format("{},d{},{}.{}\n", p, p % 5, p % 40, v);
    std::ofstream(dir_ / "t.csv") << csv;
    auto schema = storage::infer_csv_schema(dir_ / "t.csv").value();
    catalog::TableInfo t;
    t.name = "t";
    for (const auto& c : schema) t.columns.push_back({c.name, c.type, c.name == "pid", {}, {}, {}});
    t.columns[2].lower = 0;
    t.columns[2].upper = 50;
    ASSERT_TRUE(cat_->put_table(ds_, t));
    ASSERT_TRUE(storage::import_csv({dir_ / "t.csv", schema, "pid", 4, cat_->table_dir(ds_, "t")}));
  }
  void TearDown() override { fs::remove_all(dir_); }

  fs::path dir_;
  std::unique_ptr<catalog::Catalog> cat_;
  std::uint64_t ds_ = 0;
};

TEST_F(FragmentTest, FragmentsOverShardSubsetsEqualLocalRun) {
  const std::string sql = "SELECT dept, COUNT(*), SUM(amount), COUNT(DISTINCT pid) FROM t GROUP BY dept";
  auto stmt = sql::parse_one(sql).value();
  const std::string canonical = sql::to_sql(stmt);
  auto q = plan::bind(std::get<sql::SelectStmt>(stmt), cat_->dataset(ds_)).value();
  // k, m large enough that bounding drops nothing → deterministic partials.
  auto plan = privacy::analyze(q, {1'000'000, 1'000'000, 10, 100, 50}).value();

  LocalShardRunner local(*cat_, 4);
  auto all = local.run(q, plan, "q1", canonical, {}).value();

  // Two "workers": shards {0, 2} and {1, 3}, shipped through the wire codec.
  exec::PartialResult merged;
  for (std::vector<std::uint32_t> shards : {std::vector<std::uint32_t>{0, 2}, std::vector<std::uint32_t>{1, 3}}) {
    auto spec = make_fragment("q1", ds_, canonical, plan, shards);
    std::size_t n_aggs = 0;
    auto part = run_fragment(*cat_, spec, 2, {}, &n_aggs);
    ASSERT_TRUE(part) << part.error().message;
    merged.merge(exec::decode_partial(exec::encode_partial(*part, n_aggs), n_aggs).value());
  }
  ASSERT_EQ(merged.groups.size(), all.groups.size());
  EXPECT_EQ(merged.rows_scanned, all.rows_scanned);
  for (const auto& [k, g] : all.groups) {
    const auto& h = merged.groups.at(k);
    EXPECT_EQ(h.units, g.units);
    for (std::size_t a = 0; a < g.aggs.size(); ++a) {
      EXPECT_EQ(h.aggs[a].count, g.aggs[a].count);
      EXPECT_TRUE(h.aggs[a].sum_q == g.aggs[a].sum_q);
    }
  }
}

TEST_F(FragmentTest, WorkerUsesCoordinatorBoundsNotItsCatalog) {
  const std::string sql = "SELECT SUM(amount) FROM t";
  auto stmt = sql::parse_one(sql).value();
  auto q = plan::bind(std::get<sql::SelectStmt>(stmt), cat_->dataset(ds_)).value();
  auto plan = privacy::analyze(q, {1'000'000, 0, 10, 100, 50}).value();
  auto spec = make_fragment("q", ds_, sql::to_sql(stmt), plan, {0, 1, 2, 3});
  spec.aggs[0].upper_q = 1000;  // coordinator says: clamp at 10.00
  auto part = run_fragment(*cat_, spec, 2, {}).value();
  // Every value clamps to ≤ 1000 quanta, so the sum is at most rows × 1000.
  EXPECT_LE(part.groups.begin()->second.aggs[0].sum_q, __int128(600) * 1000);

  spec.aggs.pop_back();
  EXPECT_FALSE(run_fragment(*cat_, spec, 2, {}));  // aggregate mismatch is an error
  spec = make_fragment("q", ds_, sql::to_sql(stmt), plan, {7});
  EXPECT_FALSE(run_fragment(*cat_, spec, 2, {}));  // shard out of range
}

}  // namespace
}  // namespace ldb::dist
