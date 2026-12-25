// Contribution bounding in execute_shard (SPEC §7.3): at most k groups per privacy unit and at
// most m rows per (unit, group), both chosen uniformly at random.
#include "exec/shard_exec.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>

#include "catalog/catalog.h"
#include "plan/binder.h"
#include "sql/parser.h"
#include "storage/csv_import.h"

namespace ldb::exec {
namespace {

namespace fs = std::filesystem;

// Builds a dataset with one table `t(pid, dept, region, amount)` from a CSV string.
class Fixture {
 public:
  Fixture(const std::string& name, const std::string& csv, std::uint32_t shards, const std::string& unit = "pid") {
    dir_ = fs::temp_directory_path() / std::format("ldb-shard-{}-{}", name, ::getpid());
    fs::remove_all(dir_);
    fs::create_directories(dir_);
    cat_ = catalog::Catalog::open(dir_ / "data").value();
    ds_ = cat_->create_dataset({"h", unit, {1'000'000'000, 1'000'000}, shards, 0.01}).value();
    std::ofstream(dir_ / "t.csv") << csv;
    auto schema = storage::infer_csv_schema(dir_ / "t.csv").value();
    catalog::TableInfo t;
    t.name = "t";
    for (const auto& c : schema) {
      t.columns.push_back({c.name, c.type, c.name == unit, {}, {}, {}});
      if (c.name == "amount") {
        t.columns.back().lower = 0;
        t.columns.back().upper = 1000;
      }
    }
    EXPECT_TRUE(cat_->put_table(ds_, t));
    EXPECT_TRUE(storage::import_csv({dir_ / "t.csv", schema, unit, shards, cat_->table_dir(ds_, "t")}));
  }
  ~Fixture() { fs::remove_all(dir_); }

  // Runs `sql` over every shard with one deterministic RNG and merges the partials.
  PartialResult run(const std::string& sql, std::uint32_t k, std::uint32_t m, std::uint64_t seed) {
    auto stmt = sql::parse_one(sql).value();
    auto q = plan::bind(std::get<sql::SelectStmt>(stmt), cat_->dataset(ds_)).value();
    auto plan = privacy::analyze(q, {1'000'000, 1'000'000, k, m, 50}).value();
    std::vector<fs::path> dirs{cat_->table_dir(ds_, "t")};
    privacy::TestRng rng(seed);
    PartialResult merged;
    for (std::uint32_t s = 0; s < cat_->dataset(ds_)->shard_count; ++s) {
      auto part = execute_shard(q, plan, dirs, s, rng, {});
      EXPECT_TRUE(part) << part.error().message;
      merged.merge(std::move(*part));
    }
    return merged;
  }

 private:
  fs::path dir_;
  std::unique_ptr<catalog::Catalog> cat_;
  std::uint64_t ds_ = 0;
};

// Order-sensitive FNV-1a digest of everything a partial result carries.
std::uint64_t digest(const PartialResult& r) {
  std::uint64_t h = 0xcbf29ce484222325ull;
  auto mix = [&](std::uint64_t x) {
    for (int i = 0; i < 8; ++i) {
      h ^= (x >> (8 * i)) & 0xFF;
      h *= 0x100000001b3ull;
    }
  };
  for (const auto& [k, g] : r.groups) {
    for (char c : k) mix(std::uint8_t(c));
    mix(g.units);
    for (const auto& a : g.aggs) {
      mix(std::uint64_t(a.count));
      mix(std::uint64_t(a.sum_q));
      mix(std::uint64_t(a.sum_q >> 64));
      mix(a.distinct.size());
      for (const auto& d : a.distinct)
        for (char c : d) mix(std::uint8_t(c));
    }
  }
  return h;
}

// 600 units with 1..12 visits each spread over 7 departments and 3 regions.
std::string visits_csv(bool string_units) {
  std::string csv = "pid,dept,region,amount\n";
  std::uint64_t x = 42;
  auto next = [&] { return x = x * 6364136223846793005ull + 1442695040888963407ull, std::uint32_t(x >> 33); };
  for (int p = 0; p < 600; ++p) {
    const int visits = 1 + int(next() % 12);
    for (int v = 0; v < visits; ++v) {
      const std::string pid = string_units ? std::format("p{}", p) : std::to_string(p);
      csv += std::format("{},d{},r{},{}\n", pid, next() % 7, next() % 3, next() % 900);
    }
  }
  return csv;
}

// Bounding results for fixed TestRng seeds. Recorded from the reference implementation:
// a faster bounding must draw the same random numbers in the same order and produce
// identical partials.
TEST(ContributionBounding, MatchesReferenceDigests) {
  struct Case {
    const char* sql;
    std::uint32_t k, m;
    std::uint64_t seed;
    std::uint64_t int_units, string_units;  // expected digests
  };
  const Case cases[] = {
      {"SELECT dept, COUNT(*), SUM(amount), COUNT(DISTINCT pid) FROM t GROUP BY dept", 2, 3, 1,
       0x861875f205e9ec62ull, 0x358aba9a2ea47aafull},
      {"SELECT dept, region, COUNT(*), AVG(amount) FROM t GROUP BY dept, region", 1, 1, 2,
       0x12e6af9610d95959ull, 0x3cf50ea12c484188ull},
      {"SELECT region, COUNT(DISTINCT amount) FROM t WHERE amount > 100 GROUP BY region", 3, 2, 3,
       0x034d36611adfcf8full, 0xb1ffdb1e1107d3b0ull},
      {"SELECT COUNT(*), SUM(amount) FROM t", 1, 4, 4, 0x3968ca71fee2ee85ull, 0x7aa9197737701d49ull},
  };
  for (bool string_units : {false, true}) {
    Fixture f(string_units ? "golden-s" : "golden-i", visits_csv(string_units), 4);
    for (const auto& c : cases) {
      const auto d = digest(f.run(c.sql, c.k, c.m, c.seed));
      EXPECT_EQ(d, string_units ? c.string_units : c.int_units)
          << (string_units ? "string" : "int") << " units, k=" << c.k << " m=" << c.m << ": " << c.sql;
    }
  }
}

TEST(ContributionBounding, DigestDependsOnTheSeed) {
  Fixture f("seed", visits_csv(false), 4);
  const char* sql = "SELECT dept, COUNT(*), SUM(amount) FROM t GROUP BY dept";
  EXPECT_EQ(digest(f.run(sql, 1, 2, 7)), digest(f.run(sql, 1, 2, 7)));
  EXPECT_NE(digest(f.run(sql, 1, 2, 7)), digest(f.run(sql, 1, 2, 8)));
}

// Every unit has rows in at most k groups, so no group is dropped and each (unit, group)
// contributes exactly min(rows, m): the bounded counts are known in advance.
TEST(ContributionBounding, KeepsMinOfRowsAndMPerUnitAndGroup) {
  std::string csv = "pid,dept,region,amount\n";
  std::map<std::string, std::int64_t> expect_count, expect_units;
  const std::uint32_t m = 3;
  for (int p = 0; p < 400; ++p) {
    std::map<std::string, int> per_group;
    const int g1 = p % 5, g2 = (p * 3 + 1) % 5;  // two (possibly equal) departments
    for (int v = 0; v < 1 + p % 9; ++v) {
      const std::string d = std::format("d{}", v % 2 ? g1 : g2);
      csv += std::format("{},{},r0,{}\n", p, d, v);
      ++per_group[d];
    }
    for (const auto& [d, n] : per_group) {
      expect_count[d] += std::min<std::int64_t>(n, m);
      ++expect_units[d];
    }
  }
  Fixture f("exact", csv, 3);
  auto r = f.run("SELECT dept, COUNT(*) FROM t GROUP BY dept", 2, m, 11);
  ASSERT_EQ(r.groups.size(), expect_count.size());
  for (const auto& [k, g] : r.groups) {
    const auto& name = std::get<std::string>(g.key[0]);
    EXPECT_EQ(g.aggs[0].count, expect_count[name]) << name;
    EXPECT_EQ(std::int64_t(g.units), expect_units[name]) << name;
  }
}

// With k = 1 every unit lands in exactly one group, whatever the data.
TEST(ContributionBounding, OneGroupPerUnitWhenKIsOne) {
  Fixture f("k1", visits_csv(true), 4);
  auto r = f.run("SELECT dept, COUNT(*) FROM t GROUP BY dept", 1, 2, 5);
  std::uint64_t units = 0;
  for (const auto& [_, g] : r.groups) {
    units += g.units;
    EXPECT_LE(g.aggs[0].count, std::int64_t(2 * g.units));
  }
  EXPECT_EQ(units, 600u);
}

// Pearson chi-square of observed counts against a uniform expectation.
double chi2(const std::vector<int>& obs) {
  double n = 0;
  for (int o : obs) n += o;
  const double e = n / double(obs.size());
  double x = 0;
  for (int o : obs) x += (o - e) * (o - e) / e;
  return x;
}

// One unit with rows in 4 groups and k = 1: each group is chosen with probability 1/4.
TEST(ContributionBounding, GroupChoiceIsUniform) {
  Fixture f("ugroups", "pid,dept,region,amount\n1,a,r,1\n1,b,r,2\n1,c,r,3\n1,d,r,4\n1,d,r,5\n", 1);
  std::map<std::string, int> seen;
  for (std::uint64_t seed = 1; seed <= 4000; ++seed)
    for (const auto& [_, g] : f.run("SELECT dept, COUNT(*) FROM t GROUP BY dept", 1, 10, seed).groups)
      ++seen[std::get<std::string>(g.key[0])];
  ASSERT_EQ(seen.size(), 4u);
  std::vector<int> obs;
  for (const auto& [_, n] : seen) obs.push_back(n);
  EXPECT_LT(chi2(obs), 16.27);  // 3 d.o.f., p = 0.001
}

// One unit with 5 rows in one group and m = 1: SUM reveals which row was kept; each with p = 1/5.
TEST(ContributionBounding, RowChoiceIsUniform) {
  Fixture f("urows", "pid,dept,region,amount\n1,a,r,10\n1,a,r,20\n1,a,r,30\n1,a,r,40\n1,a,r,50\n", 1);
  std::map<std::int64_t, int> seen;
  for (std::uint64_t seed = 1; seed <= 5000; ++seed) {
    auto r = f.run("SELECT SUM(amount) FROM t", 1, 1, seed);
    ++seen[std::int64_t(r.groups.begin()->second.aggs[0].sum_q)];
  }
  ASSERT_EQ(seen.size(), 5u);
  std::vector<int> obs;
  for (const auto& [_, n] : seen) obs.push_back(n);
  EXPECT_LT(chi2(obs), 18.47);  // 4 d.o.f., p = 0.001
}

// Throughput of the row phase on one shard of 250k rows / 25k units (a quarter of the load test).
// Disabled by default; run in a Release build:  ldb_tests --gtest_also_run_disabled_tests
//   --gtest_filter='*BoundingThroughput*'
TEST(ContributionBounding, DISABLED_BoundingThroughput) {
  std::string csv = "pid,dept,region,amount\n";
  std::uint64_t x = 7;
  auto next = [&] { return x = x * 6364136223846793005ull + 1442695040888963407ull, std::uint32_t(x >> 33); };
  for (int i = 0; i < 250'000; ++i)
    csv += std::format("{},d{},r{:02},{}\n", next() % 25'000, next() % 8, next() % 16, next() % 30);
  Fixture f("bench", csv, 1);
  for (const char* sql : {"SELECT dept, COUNT(*) FROM t GROUP BY dept", "SELECT region, AVG(amount) FROM t GROUP BY region",
                          "SELECT COUNT(DISTINCT pid) FROM t"}) {
    f.run(sql, 3, 5, 1);  // warm-up (page cache)
    const auto t0 = std::chrono::steady_clock::now();
    const int reps = 10;
    for (int i = 0; i < reps; ++i) f.run(sql, 3, 5, 1 + i);
    const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / reps;
    std::printf("BENCH %-55s %8.1f ms/query\n", sql, ms);
  }
}

}  // namespace
}  // namespace ldb::exec
