#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "common/result.h"

namespace ldb::privacy {

using DatasetId = std::uint64_t;
using QueryId = std::array<std::uint8_t, 16>;

// Privacy budget in integer units: ε × 10⁶ and δ × 10¹² (SPEC §3).
struct Budget {
  std::uint64_t eps_micro = 0;
  std::uint64_t delta_pico = 0;
  friend bool operator==(const Budget&, const Budget&) = default;
};

struct Reservation {
  std::uint64_t id = 0;
  DatasetId dataset = 0;
  Budget cost;
};

struct BudgetState {
  Budget total;
  Budget spent;     // durably committed
  Budget reserved;  // in flight, memory only
  Budget remaining() const;
};

// The privacy budget on disk (SPEC §7.6–7.7). Trust the WAL and nothing else: a query's
// cost is appended and fdatasync'ed before its result may go out.
// Reservations live only in memory. A crash loses them, and that's fine, because no result
// was released for them.
//
// Record: u32 len | u32 crc32c(payload) | payload
// payload: u8 type | u64 dataset | 16B query_id | u64 eps_micro | u64 delta_pico
class BudgetLedger {
 public:
  static Result<std::unique_ptr<BudgetLedger>> open(const std::filesystem::path& path);
  ~BudgetLedger();
  BudgetLedger(const BudgetLedger&) = delete;
  BudgetLedger& operator=(const BudgetLedger&) = delete;

  // Sets (or changes) the total budget of a dataset. Durable.
  Result<> set_total(DatasetId ds, Budget total);

  // Fails with BudgetExhausted if spent + reserved + cost would exceed the total.
  Result<Reservation> reserve(DatasetId ds, Budget cost);

  // Writes the reservation to disk. Don't release the result until this succeeds.
  Result<> commit(const Reservation& r, const QueryId& query);

  // Gives a reservation back when the query failed or was cancelled.
  void release(const Reservation& r);

  std::optional<BudgetState> state(DatasetId ds) const;

  // Number of valid records replayed at open (for logs / tests).
  std::uint64_t recovered_records() const { return recovered_; }
  // Bytes of a torn/corrupt tail that were truncated at open.
  std::uint64_t truncated_bytes() const { return truncated_; }

  enum class RecordType : std::uint8_t { Commit = 1, SetTotal = 2 };

 private:
  explicit BudgetLedger(int fd) : fd_(fd) {}
  Result<> append(RecordType type, DatasetId ds, const QueryId& q, Budget b);
  Result<> replay(const std::filesystem::path& path);

  int fd_ = -1;
  bool poisoned_ = false;  // a failed write left the file state unknown
  std::uint64_t file_size_ = 0;
  std::uint64_t next_reservation_ = 1;
  std::uint64_t recovered_ = 0;
  std::uint64_t truncated_ = 0;
  mutable std::mutex mu_;
  std::unordered_map<DatasetId, BudgetState> states_;
  std::unordered_map<std::uint64_t, Reservation> open_;
};

}  // namespace ldb::privacy
