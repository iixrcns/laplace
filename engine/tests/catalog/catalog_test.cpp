#include "catalog/catalog.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>

namespace ldb::catalog {
namespace {

namespace fs = std::filesystem;

class CatalogTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::temp_directory_path() / ("ldb-catalog-" + std::to_string(::getpid()) + "-" +
                                        ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(dir_);
  }
  void TearDown() override { fs::remove_all(dir_); }
  fs::path dir_;
};

TableInfo visits() {
  TableInfo t;
  t.name = "visits";
  t.columns = {
      {"patient_id", DataType::Int64, true, {}, {}, {}},
      {"dept", DataType::String, false, {}, {}, std::vector<Value>{Value{std::string("cardio")}, Value{std::string("onco")}}},
      {"stay", DataType::Float64, false, 0.0, 60.0, {}},
      {"admitted", DataType::Date, false, {}, {}, {}},
  };
  return t;
}

TEST_F(CatalogTest, PersistsDatasetsTablesAndPolicy) {
  DatasetId id;
  {
    auto c = Catalog::open(dir_).value();
    id = c->create_dataset({"hospital", "patient_id", {1'000'000, 1'000'000}, 4, 0.01}).value();
    ASSERT_TRUE(c->put_table(id, visits()));
    PolicyInfo p;
    p.max_groups = 3;
    ASSERT_TRUE(c->set_policy(id, p));
    ASSERT_TRUE(c->set_import_status(id, "visits", TableInfo::ImportStatus::Done, 1234));
  }
  auto c = Catalog::open(dir_).value();
  auto d = c->dataset_by_name("hospital");
  ASSERT_TRUE(d);
  EXPECT_EQ(d->id, id);
  EXPECT_EQ(d->shard_count, 4u);
  EXPECT_EQ(d->policy.max_groups, 3u);
  EXPECT_EQ(d->policy.version, 1u);
  const TableInfo* t = d->table("visits");
  ASSERT_TRUE(t);
  EXPECT_EQ(t->row_count, 1234u);
  EXPECT_EQ(t->privacy_unit()->name, "patient_id");
  EXPECT_EQ(*t->column("stay")->upper, 60.0);
  ASSERT_TRUE(t->column("dept")->public_domain);
  EXPECT_EQ(t->column("dept")->public_domain->size(), 2u);
  // Table ids keep increasing after reopen.
  TableInfo other = visits();
  other.name = "labs";
  EXPECT_GT(c->put_table(id, other).value(), t->id);
}

TEST_F(CatalogTest, SnapshotsAreImmutable) {
  auto c = Catalog::open(dir_).value();
  const auto id = c->create_dataset({"h", "pid", {1, 0}, 1, 0.01}).value();
  auto before = c->dataset(id);
  TableInfo t;
  t.name = "x";
  t.columns = {{"pid", DataType::Int64, true, {}, {}, {}}};
  ASSERT_TRUE(c->put_table(id, t));
  EXPECT_TRUE(before->tables.empty());
  EXPECT_EQ(c->dataset(id)->tables.size(), 1u);
}

TEST_F(CatalogTest, Validation) {
  auto c = Catalog::open(dir_).value();
  EXPECT_FALSE(c->create_dataset({"Bad Name", "pid", {1, 0}, 1, 0.01}));
  EXPECT_FALSE(c->create_dataset({"ok", "pid", {0, 0}, 1, 0.01}));
  const auto id = c->create_dataset({"ok", "patient_id", {1, 0}, 1, 0.01}).value();
  EXPECT_FALSE(c->create_dataset({"ok", "patient_id", {1, 0}, 1, 0.01}));  // duplicate

  TableInfo t = visits();
  t.columns[0].is_privacy_unit = false;  // unit column present but not marked
  EXPECT_FALSE(c->put_table(id, t));
  t = visits();
  t.columns[2].upper.reset();  // only one bound
  EXPECT_FALSE(c->put_table(id, t));
  t = visits();
  t.columns[2].lower = 100.0;  // lower > upper
  EXPECT_FALSE(c->put_table(id, t));
  t = visits();
  t.columns[1].lower = 0;  // bounds on a string column
  t.columns[1].upper = 1;
  EXPECT_FALSE(c->put_table(id, t));

  PolicyInfo p;
  p.default_epsilon_micro = p.max_epsilon_micro + 1;
  EXPECT_FALSE(c->set_policy(id, p));
}

}  // namespace
}  // namespace ldb::catalog
