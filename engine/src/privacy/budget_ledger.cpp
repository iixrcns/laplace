#include "privacy/budget_ledger.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <format>
#include <vector>

#include "common/crc32c.h"

namespace ldb::privacy {
namespace {

constexpr std::size_t kPayload = 1 + 8 + 16 + 8 + 8;  // 41 bytes
constexpr std::size_t kRecord = 4 + 4 + kPayload;

void put_u32(std::byte* p, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = std::byte(v >> (8 * i));
}
void put_u64(std::byte* p, std::uint64_t v) {
  for (int i = 0; i < 8; ++i) p[i] = std::byte(v >> (8 * i));
}
std::uint32_t get_u32(const std::byte* p) {
  std::uint32_t v = 0;
  for (int i = 0; i < 4; ++i) v |= std::to_integer<std::uint32_t>(p[i]) << (8 * i);
  return v;
}
std::uint64_t get_u64(const std::byte* p) {
  std::uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= std::to_integer<std::uint64_t>(p[i]) << (8 * i);
  return v;
}

Error io_error(std::string_view what) {
  return Error{Code::IoError, std::format("budget ledger: {}: {}", what, std::strerror(errno)), {}};
}

// a + b + c <= limit, without overflow.
bool fits(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t limit) {
  return static_cast<unsigned __int128>(a) + b + c <= limit;
}

}  // namespace

Budget BudgetState::remaining() const {
  auto sub = [](std::uint64_t t, std::uint64_t s, std::uint64_t r) {
    const unsigned __int128 used = static_cast<unsigned __int128>(s) + r;
    return used >= t ? 0 : static_cast<std::uint64_t>(t - used);
  };
  return {sub(total.eps_micro, spent.eps_micro, reserved.eps_micro),
          sub(total.delta_pico, spent.delta_pico, reserved.delta_pico)};
}

Result<std::unique_ptr<BudgetLedger>> BudgetLedger::open(const std::filesystem::path& path) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) return std::unexpected(io_error("open " + path.string()));
  std::unique_ptr<BudgetLedger> ledger(new BudgetLedger(fd));
  LDB_TRY(ledger->replay(path));
  // A new file has to survive a crash too, so sync its directory entry.
  const int dfd = ::open(path.parent_path().empty() ? "." : path.parent_path().c_str(),
                         O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd >= 0) {
    ::fsync(dfd);
    ::close(dfd);
  }
  return ledger;
}

BudgetLedger::~BudgetLedger() {
  if (fd_ >= 0) ::close(fd_);
}

Result<> BudgetLedger::replay(const std::filesystem::path& path) {
  struct stat st{};
  if (::fstat(fd_, &st) != 0) return std::unexpected(io_error("stat " + path.string()));
  std::vector<std::byte> buf(static_cast<std::size_t>(st.st_size));
  std::size_t got = 0;
  while (got < buf.size()) {
    const ssize_t n = ::pread(fd_, buf.data() + got, buf.size() - got, static_cast<off_t>(got));
    if (n < 0) {
      if (errno == EINTR) continue;
      return std::unexpected(io_error("read"));
    }
    if (n == 0) break;
    got += static_cast<std::size_t>(n);
  }
  buf.resize(got);

  std::size_t off = 0;
  while (buf.size() - off >= kRecord) {
    const std::byte* p = buf.data() + off;
    if (get_u32(p) != kPayload) break;
    const std::byte* payload = p + 8;
    if (crc32c({payload, kPayload}) != get_u32(p + 4)) break;
    const auto type = static_cast<RecordType>(std::to_integer<std::uint8_t>(payload[0]));
    const DatasetId ds = get_u64(payload + 1);
    const Budget b{get_u64(payload + 25), get_u64(payload + 33)};
    if (type == RecordType::SetTotal) {
      states_[ds].total = b;
    } else if (type == RecordType::Commit) {
      auto& s = states_[ds];
      s.spent.eps_micro += b.eps_micro;
      s.spent.delta_pico += b.delta_pico;
    } else {
      break;  // unknown type: treat as corruption
    }
    off += kRecord;
    ++recovered_;
  }

  if (off < buf.size()) {
    // Broken tail. Only a write nobody was told about can end up here, so drop it.
    truncated_ = buf.size() - off;
    if (::ftruncate(fd_, static_cast<off_t>(off)) != 0) return std::unexpected(io_error("truncate"));
    if (::fdatasync(fd_) != 0) return std::unexpected(io_error("fdatasync"));
  }
  file_size_ = off;
  return {};
}

Result<> BudgetLedger::append(RecordType type, DatasetId ds, const QueryId& q, Budget b) {
  if (poisoned_)
    return err(Code::IoError, "budget ledger is in a failed state; restart required");
  std::byte rec[kRecord];
  std::byte* payload = rec + 8;
  payload[0] = std::byte(static_cast<std::uint8_t>(type));
  put_u64(payload + 1, ds);
  std::memcpy(payload + 9, q.data(), q.size());
  put_u64(payload + 25, b.eps_micro);
  put_u64(payload + 33, b.delta_pico);
  put_u32(rec, kPayload);
  put_u32(rec + 4, crc32c({payload, kPayload}));

  std::size_t done = 0;
  while (done < kRecord) {
    const ssize_t n = ::pwrite(fd_, rec + done, kRecord - done,
                               static_cast<off_t>(file_size_ + done));
    if (n < 0) {
      if (errno == EINTR) continue;
      const Error e = io_error("write");
      // Cut the half-written record off, or a later read could take it for real data.
      if (::ftruncate(fd_, static_cast<off_t>(file_size_)) != 0) poisoned_ = true;
      return std::unexpected(e);
    }
    done += static_cast<std::size_t>(n);
  }
  if (::fdatasync(fd_) != 0) {
    // After a failed fsync nobody knows what the page cache holds (see fsyncgate). Stop here.
    poisoned_ = true;
    return std::unexpected(io_error("fdatasync"));
  }
  file_size_ += kRecord;
  return {};
}

Result<> BudgetLedger::set_total(DatasetId ds, Budget total) {
  std::lock_guard lock(mu_);
  LDB_TRY(append(RecordType::SetTotal, ds, QueryId{}, total));
  states_[ds].total = total;
  return {};
}

Result<Reservation> BudgetLedger::reserve(DatasetId ds, Budget cost) {
  std::lock_guard lock(mu_);
  auto it = states_.find(ds);
  if (it == states_.end())
    return err(Code::InvalidArgument, std::format("dataset {} has no privacy budget", ds));
  BudgetState& s = it->second;
  if (!fits(s.spent.eps_micro, s.reserved.eps_micro, cost.eps_micro, s.total.eps_micro) ||
      !fits(s.spent.delta_pico, s.reserved.delta_pico, cost.delta_pico, s.total.delta_pico)) {
    const Budget rem = s.remaining();
    return err(Code::BudgetExhausted,
               std::format("privacy budget exhausted: query needs ε={:.6f}, δ={:.3e}; remaining ε={:.6f}, δ={:.3e}",
                           cost.eps_micro / 1e6, cost.delta_pico / 1e12, rem.eps_micro / 1e6,
                           rem.delta_pico / 1e12),
               "lower laplace.epsilon or ask the data owner to raise the budget");
  }
  s.reserved.eps_micro += cost.eps_micro;
  s.reserved.delta_pico += cost.delta_pico;
  Reservation r{next_reservation_++, ds, cost};
  open_.emplace(r.id, r);
  return r;
}

Result<> BudgetLedger::commit(const Reservation& r, const QueryId& query) {
  std::lock_guard lock(mu_);
  auto it = open_.find(r.id);
  if (it == open_.end()) return err(Code::Internal, "unknown or already finished reservation");
  LDB_TRY(append(RecordType::Commit, r.dataset, query, r.cost));
  BudgetState& s = states_[r.dataset];
  s.reserved.eps_micro -= r.cost.eps_micro;
  s.reserved.delta_pico -= r.cost.delta_pico;
  s.spent.eps_micro += r.cost.eps_micro;
  s.spent.delta_pico += r.cost.delta_pico;
  open_.erase(it);
  return {};
}

void BudgetLedger::release(const Reservation& r) {
  std::lock_guard lock(mu_);
  auto it = open_.find(r.id);
  if (it == open_.end()) return;
  BudgetState& s = states_[r.dataset];
  s.reserved.eps_micro -= r.cost.eps_micro;
  s.reserved.delta_pico -= r.cost.delta_pico;
  open_.erase(it);
}

std::optional<BudgetState> BudgetLedger::state(DatasetId ds) const {
  std::lock_guard lock(mu_);
  auto it = states_.find(ds);
  if (it == states_.end()) return std::nullopt;
  return it->second;
}

}  // namespace ldb::privacy
