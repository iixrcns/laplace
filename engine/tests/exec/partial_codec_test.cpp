#include "exec/partial_codec.h"

#include <gtest/gtest.h>

namespace ldb::exec {
namespace {

PartialResult sample() {
  PartialResult p;
  p.rows_scanned = 1000;
  p.rows_after_filter = 700;
  for (int i = 0; i < 3; ++i) {
    GroupAcc g;
    g.key = {Value{std::string("dept") + char('a' + i)}, Value{std::int64_t(i)}, Value{}, Value{Date{19000 + i}},
             Value{i % 2 == 0}, Value{1.5 * i}};
    g.units = 10 + i;
    g.aggs.resize(2);
    g.aggs[0].count = 42 + i;
    g.aggs[0].sum_q = -(static_cast<__int128>(1) << 70) + i;  // exercises the high word and sign
    g.aggs[1].distinct = {"x", "y" + std::to_string(i)};
    p.groups.emplace(encode_key(g.key), std::move(g));
  }
  return p;
}

TEST(PartialCodec, RoundTrip) {
  const PartialResult p = sample();
  auto bytes = encode_partial(p, 2);
  auto q = decode_partial(bytes, 2);
  ASSERT_TRUE(q) << q.error().message;
  EXPECT_EQ(q->rows_scanned, 1000u);
  EXPECT_EQ(q->rows_after_filter, 700u);
  ASSERT_EQ(q->groups.size(), 3u);
  for (const auto& [k, g] : p.groups) {
    const GroupAcc& h = q->groups.at(k);
    EXPECT_EQ(h.key, g.key);
    EXPECT_EQ(h.units, g.units);
    EXPECT_EQ(h.aggs[0].count, g.aggs[0].count);
    EXPECT_TRUE(h.aggs[0].sum_q == g.aggs[0].sum_q);
    EXPECT_EQ(h.aggs[1].distinct, g.aggs[1].distinct);
  }
}

TEST(PartialCodec, MergeAfterTransferMatchesLocalMerge) {
  PartialResult a = sample(), b = sample(), local = sample();
  local.merge(sample());
  a.merge(decode_partial(encode_partial(b, 2), 2).value());
  for (const auto& [k, g] : local.groups) {
    EXPECT_EQ(a.groups.at(k).units, g.units);
    EXPECT_TRUE(a.groups.at(k).aggs[0].sum_q == g.aggs[0].sum_q);
  }
}

TEST(PartialCodec, RejectsCorruptInput) {
  auto bytes = encode_partial(sample(), 2);
  EXPECT_FALSE(decode_partial(bytes, 3));  // wrong aggregate count
  auto truncated = bytes;
  truncated.resize(truncated.size() - 5);
  EXPECT_FALSE(decode_partial(truncated, 2));
  auto trailing = bytes;
  trailing.push_back(std::byte{0});
  EXPECT_FALSE(decode_partial(trailing, 2));
  auto bad = bytes;
  bad[0] = std::byte{'X'};
  EXPECT_FALSE(decode_partial(bad, 2));
  EXPECT_TRUE(decode_partial(encode_partial(PartialResult{}, 0), 0));
}

}  // namespace
}  // namespace ldb::exec
