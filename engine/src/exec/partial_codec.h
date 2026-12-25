#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "common/result.h"
#include "exec/shard_exec.h"

namespace ldb::exec {

// Binary format of PartialResult on its way from worker to coordinator (SPEC §9).
// The aggregates inside are bounded but have NO noise yet. Never let them out of the cluster.
// Layout, little endian:
//   "LDBP" u32 version=1 | u64 rows_scanned | u64 rows_after_filter | u32 n_aggs | u64 n_groups
//   per group: str key | u32 n_key | values... | u64 units |
//              per agg: i64 count | u64 sum_lo | i64 sum_hi | u32 n_distinct | str...
//   value: u8 tag (variant index) | payload (i64 / u8 / f64 bits / i32 / str)
std::vector<std::byte> encode_partial(const PartialResult& p, std::size_t n_aggs);
Result<PartialResult> decode_partial(std::span<const std::byte> data, std::size_t n_aggs);

}  // namespace ldb::exec
