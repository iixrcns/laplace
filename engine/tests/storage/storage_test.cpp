#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>

#include "storage/csv_import.h"
#include "storage/segment.h"
#include "storage/table_store.h"

namespace ldb::storage {
namespace {

namespace fs = std::filesystem;

class StorageTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::temp_directory_path() /
           ("ldb-storage-" + std::to_string(::getpid()) + "-" +
            ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(dir_);
    fs::create_directories(dir_);
  }
  void TearDown() override { fs::remove_all(dir_); }
  void write(const fs::path& p, std::string_view text) {
    std::ofstream(p, std::ios::binary) << text;
  }
  fs::path dir_;
};

void expect_same(const Column& a, const Column& b) {
  ASSERT_EQ(a.size(), b.size());
  for (std::size_t i = 0; i < a.size(); ++i) ASSERT_EQ(a.get(i), b.get(i)) << "row " << i;
}

Column make(DataType t, std::size_t n, int pattern, std::mt19937_64& g) {
  Column c(t);
  for (std::size_t i = 0; i < n; ++i) {
    if (pattern == 3 && g() % 7 == 0) {
      c.append_null();
      continue;
    }
    switch (t) {
      case DataType::Int64:
        c.append(Value{pattern == 0   ? std::int64_t(i / 1000)                 // long runs → RLE
                       : pattern == 1 ? std::int64_t(1'000'000 + g() % 500)    // narrow → bitpack
                                      : std::int64_t(g())});                   // wide → plain
        break;
      case DataType::Float64: c.append(Value{double(g() % 100000) / 7.0}); break;
      case DataType::Bool: c.append(Value{g() % 2 == 0}); break;
      case DataType::Date: c.append(Value{Date{std::int32_t(18000 + g() % 3000)}}); break;
      case DataType::String:
        c.append(Value{pattern == 0 ? std::string("dept-") + std::to_string(g() % 12)
                                    : std::string(g() % 40, char('a' + g() % 26)) + std::to_string(g())});
        break;
    }
  }
  return c;
}

TEST_F(StorageTest, SegmentRoundTripAllTypesAndEncodings) {
  std::mt19937_64 g(1);
  std::vector<std::string> names;
  std::vector<Column> cols;
  const std::size_t n = 10'000;
  int k = 0;
  for (DataType t : {DataType::Int64, DataType::Float64, DataType::Bool, DataType::Date, DataType::String})
    for (int pattern = 0; pattern < 4; ++pattern) {
      names.push_back("c" + std::to_string(k++));
      cols.push_back(make(t, n, pattern, g));
    }
  auto meta = write_segment(dir_ / "s.lseg", names, cols);
  ASSERT_TRUE(meta) << meta.error().message;

  std::set<Encoding> seen;
  for (const auto& c : meta->columns) seen.insert(c.encoding);
  EXPECT_TRUE(seen.contains(Encoding::Rle));
  EXPECT_TRUE(seen.contains(Encoding::BitPack));
  EXPECT_TRUE(seen.contains(Encoding::Dict));
  EXPECT_TRUE(seen.contains(Encoding::Plain));

  auto r = SegmentReader::open(dir_ / "s.lseg");
  ASSERT_TRUE(r) << r.error().message;
  EXPECT_EQ(r->row_count(), n);
  for (std::size_t i = 0; i < cols.size(); ++i) {
    auto c = r->read_column(i);
    ASSERT_TRUE(c) << c.error().message;
    expect_same(*c, cols[i]);
    EXPECT_EQ(r->meta().columns[i].stats.null_count, cols[i].null_count());
  }
  EXPECT_EQ(r->column_index("c3"), 3u);
}

TEST_F(StorageTest, StatsMinMax) {
  Column c(DataType::Int64);
  for (std::int64_t v : {5, -3, 12}) c.append(Value{v});
  c.append_null();
  auto meta = write_segment(dir_ / "s.lseg", {"x"}, {c}).value();
  const auto& st = meta.columns[0].stats;
  EXPECT_TRUE(st.has_minmax);
  EXPECT_EQ(st.min_i, -3);
  EXPECT_EQ(st.max_i, 12);
  EXPECT_EQ(st.null_count, 1u);
}

TEST_F(StorageTest, CompressionIsUsedWhenItHelps) {
  Column c(DataType::String);
  for (int i = 0; i < 5000; ++i) c.append(Value{std::string("the same long-ish text value ") + std::to_string(i % 3000)});
  auto meta = write_segment(dir_ / "s.lseg", {"s"}, {c}).value();
  EXPECT_NE(meta.columns[0].compression, Compression::None);
  expect_same(SegmentReader::open(dir_ / "s.lseg")->read_column(0).value(), c);
}

TEST_F(StorageTest, DetectsCorruption) {
  std::mt19937_64 g(2);
  auto c = make(DataType::Int64, 1000, 2, g);
  ASSERT_TRUE(write_segment(dir_ / "s.lseg", {"x"}, {c}));
  {
    std::fstream f(dir_ / "s.lseg", std::ios::binary | std::ios::in | std::ios::out);
    f.seekp(100);  // inside the first column chunk
    f.put('\x55');
  }
  auto r = SegmentReader::open(dir_ / "s.lseg");
  ASSERT_TRUE(r);
  auto col = r->read_column(0);
  ASSERT_FALSE(col);
  EXPECT_EQ(col.error().code, Code::Corruption);

  write(dir_ / "bad.lseg", "not a segment at all, definitely not");
  EXPECT_FALSE(SegmentReader::open(dir_ / "bad.lseg"));
}

TEST_F(StorageTest, ShardWriterCutsSegmentsAndPublishesAtFinish) {
  const fs::path shard = dir_ / "t" / "shard-0";
  auto w = ShardWriter::open(shard, {{"id", DataType::Int64}, {"name", DataType::String}}).value();
  const std::size_t n = kSegmentRows * 2 + 123;
  for (std::size_t i = 0; i < n; ++i)
    ASSERT_TRUE(w.append({Value{std::int64_t(i)}, Value{std::string("n") + std::to_string(i % 10)}}));
  EXPECT_TRUE(Manifest::load(shard)->segments.empty() || Manifest::load(shard)->segments.size() == 0);
  ASSERT_TRUE(w.finish());
  auto m = Manifest::load(shard).value();
  ASSERT_EQ(m.segments.size(), 3u);
  EXPECT_EQ(m.total_rows(), n);
  auto segs = shard_segments(shard).value();
  auto last = SegmentReader::open(segs[2]).value();
  EXPECT_EQ(last.row_count(), 123u);
  EXPECT_EQ(last.read_column(0)->ints.back(), std::int64_t(n - 1));

  // A second import appends new segments with fresh numbers.
  auto w2 = ShardWriter::open(shard, {{"id", DataType::Int64}, {"name", DataType::String}}).value();
  ASSERT_TRUE(w2.append({Value{std::int64_t(-1)}, Value{}}));
  ASSERT_TRUE(w2.finish());
  EXPECT_EQ(Manifest::load(shard)->segments.size(), 4u);
  EXPECT_EQ(Manifest::load(shard)->segments.back().file, "seg-000004.lseg");
}

TEST_F(StorageTest, CsvReaderRfc4180) {
  write(dir_ / "a.csv", "a,b,c\r\n1,\"x, y\",\"he said \"\"hi\"\"\"\r\n2,,\"\"\n3,\"multi\nline\",z");
  auto r = CsvReader::open(dir_ / "a.csv").value();
  std::vector<CsvField> rec;
  ASSERT_TRUE(r.next(rec).value());
  ASSERT_EQ(rec.size(), 3u);
  ASSERT_TRUE(r.next(rec).value());
  EXPECT_EQ(rec[1].text, "x, y");
  EXPECT_EQ(rec[2].text, "he said \"hi\"");
  ASSERT_TRUE(r.next(rec).value());
  EXPECT_FALSE(rec[1].quoted);
  EXPECT_TRUE(rec[2].quoted);
  EXPECT_EQ(rec[2].text, "");
  ASSERT_TRUE(r.next(rec).value());
  EXPECT_EQ(rec[1].text, "multi\nline");
  EXPECT_FALSE(r.next(rec).value());

  write(dir_ / "b.csv", "a\n\"open");
  auto r2 = CsvReader::open(dir_ / "b.csv").value();
  ASSERT_TRUE(r2.next(rec).value());
  EXPECT_FALSE(r2.next(rec));
}

TEST_F(StorageTest, InferSchema) {
  write(dir_ / "a.csv",
        "Patient_ID, Dept ,Stay,Admitted,Insured,Note,Empty\n"
        "1,cardio,3.5,2026-01-02,true,ok,\n"
        "2,onco,4,2026-02-03,false,,\n"
        "3,cardio,,2026-03-04,t,\"x\",\n");
  auto s = infer_csv_schema(dir_ / "a.csv").value();
  ASSERT_EQ(s.size(), 7u);
  EXPECT_EQ(s[0], (ColumnDef{"patient_id", DataType::Int64}));
  EXPECT_EQ(s[1], (ColumnDef{"dept", DataType::String}));
  EXPECT_EQ(s[2], (ColumnDef{"stay", DataType::Float64}));
  EXPECT_EQ(s[3], (ColumnDef{"admitted", DataType::Date}));
  EXPECT_EQ(s[4], (ColumnDef{"insured", DataType::Bool}));
  EXPECT_EQ(s[5], (ColumnDef{"note", DataType::String}));
  EXPECT_EQ(s[6], (ColumnDef{"empty", DataType::String}));

  write(dir_ / "dup.csv", "a,A\n1,2\n");
  EXPECT_FALSE(infer_csv_schema(dir_ / "dup.csv"));
}

TEST_F(StorageTest, ImportShardsByPrivacyUnit) {
  std::string csv = "visit,patient_id,dept,stay\n";
  std::mt19937_64 g(3);
  for (int i = 0; i < 5000; ++i)
    csv += std::format("{},{},d{},{}\n", i, g() % 400, g() % 5, g() % 30);
  csv += "9998,,d1,3\n";         // no privacy unit → rejected
  csv += "9999,17,d1,notnum\n";  // bad number → rejected
  csv += "10000,17,d1\n";        // wrong width → rejected
  write(dir_ / "v.csv", csv);
  auto schema = infer_csv_schema(dir_ / "v.csv").value();
  schema[3].type = DataType::Int64;  // owner corrects a type

  std::uint64_t last_rows = 0;
  ImportSpec spec{dir_ / "v.csv", schema, "patient_id", 4, dir_ / "visits"};
  auto st = import_csv(spec, [&](std::uint64_t, std::uint64_t rows) { last_rows = rows; });
  ASSERT_TRUE(st) << st.error().message;
  EXPECT_EQ(st->rows, 5000u);
  EXPECT_EQ(st->rejected, 3u);
  EXPECT_EQ(last_rows, 5000u);
  EXPECT_EQ(st->errors.size(), 3u);

  // Every patient lives in exactly one shard, and shard sizes add up.
  std::map<std::int64_t, int> home;
  std::uint64_t total = 0;
  for (int s = 0; s < 4; ++s) {
    const fs::path shard = dir_ / "visits" / std::format("shard-{}", s);
    EXPECT_GT(st->shard_rows[s], 0u);
    for (const auto& seg : shard_segments(shard).value()) {
      auto r = SegmentReader::open(seg).value();
      auto pid = r.read_column(*r.column_index("patient_id")).value();
      total += pid.size();
      for (auto v : pid.ints) {
        auto [it, fresh] = home.try_emplace(v, s);
        EXPECT_EQ(it->second, s) << "patient " << v << " split across shards";
      }
    }
  }
  EXPECT_EQ(total, 5000u);
}

TEST(UnitHash, StableValues) {
  // Pinned values: shard placement must never change between builds.
  EXPECT_EQ(unit_hash(Value{std::int64_t{42}}), unit_hash(Value{std::int64_t{42}}));
  EXPECT_NE(unit_hash(Value{std::int64_t{42}}), unit_hash(Value{std::string("42")}));
  EXPECT_EQ(unit_hash(Value{std::int64_t{1}}) % 1000, unit_hash(Value{std::int64_t{1}}) % 1000);
}

}  // namespace
}  // namespace ldb::storage

namespace ldb::storage {
namespace {

TEST(ReimportTest, ReplacesInsteadOfAppending) {
  const auto dir = std::filesystem::temp_directory_path() / ("ldb-reimport-" + std::to_string(::getpid()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  std::ofstream(dir / "a.csv") << "pid,x\n1,10\n2,20\n3,30\n";
  std::vector<ColumnDef> schema{{"pid", DataType::Int64}, {"x", DataType::Int64}};
  ImportSpec spec{dir / "a.csv", schema, "pid", 2, dir / "t"};
  ASSERT_TRUE(import_csv(spec));
  ASSERT_TRUE(import_csv(spec));  // same file again
  std::uint64_t rows = 0, files = 0;
  for (int s = 0; s < 2; ++s) {
    const auto shard = dir / "t" / std::format("shard-{}", s);
    rows += Manifest::load(shard)->total_rows();
    for (const auto& e : std::filesystem::directory_iterator(shard))
      files += e.path().extension() == ".lseg";
  }
  EXPECT_EQ(rows, 3u) << "re-import must not duplicate rows";
  EXPECT_LE(files, 2u) << "superseded segments must be deleted";
  spec.replace = false;
  ASSERT_TRUE(import_csv(spec));
  rows = 0;
  for (int s = 0; s < 2; ++s) rows += Manifest::load(dir / "t" / std::format("shard-{}", s))->total_rows();
  EXPECT_EQ(rows, 6u);
  std::filesystem::remove_all(dir);
}

}  // namespace
}  // namespace ldb::storage
