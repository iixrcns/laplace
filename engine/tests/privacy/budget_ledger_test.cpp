#include "privacy/budget_ledger.h"

#include <gtest/gtest.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>

namespace ldb::privacy {
namespace {

namespace fs = std::filesystem;

class LedgerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = fs::temp_directory_path() /
           ("ldb-ledger-" + std::to_string(::getpid()) + "-" +
            ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(dir_);
    fs::create_directories(dir_);
    path_ = dir_ / "ledger.wal";
  }
  void TearDown() override { fs::remove_all(dir_); }

  fs::path dir_, path_;
};

QueryId qid(std::uint8_t n) {
  QueryId q{};
  q[0] = n;
  return q;
}

TEST_F(LedgerTest, ReserveCommitPersists) {
  {
    auto l = BudgetLedger::open(path_).value();
    ASSERT_TRUE(l->set_total(7, {1'000'000, 1000}));
    auto r = l->reserve(7, {300'000, 10}).value();
    EXPECT_EQ(l->state(7)->reserved.eps_micro, 300'000u);
    ASSERT_TRUE(l->commit(r, qid(1)));
    EXPECT_EQ(l->state(7)->spent.eps_micro, 300'000u);
    EXPECT_EQ(l->state(7)->reserved.eps_micro, 0u);
  }
  auto l = BudgetLedger::open(path_).value();
  EXPECT_EQ(l->recovered_records(), 2u);
  auto s = l->state(7).value();
  EXPECT_EQ(s.total, (Budget{1'000'000, 1000}));
  EXPECT_EQ(s.spent, (Budget{300'000, 10}));
  EXPECT_EQ(s.remaining(), (Budget{700'000, 990}));
}

TEST_F(LedgerTest, RejectsOverBudgetIncludingReservations) {
  auto l = BudgetLedger::open(path_).value();
  ASSERT_TRUE(l->set_total(1, {1'000'000, 0}));
  auto a = l->reserve(1, {600'000, 0});
  ASSERT_TRUE(a);
  auto b = l->reserve(1, {600'000, 0});  // would exceed with in-flight a
  ASSERT_FALSE(b);
  EXPECT_EQ(b.error().code, Code::BudgetExhausted);
  l->release(*a);
  EXPECT_TRUE(l->reserve(1, {600'000, 0}));
  // δ is checked independently.
  EXPECT_EQ(l->reserve(1, {1, 1}).error().code, Code::BudgetExhausted);
}

TEST_F(LedgerTest, UnknownDatasetAndDoubleCommit) {
  auto l = BudgetLedger::open(path_).value();
  EXPECT_EQ(l->reserve(99, {1, 0}).error().code, Code::InvalidArgument);
  ASSERT_TRUE(l->set_total(1, {10, 0}));
  auto r = l->reserve(1, {5, 0}).value();
  ASSERT_TRUE(l->commit(r, qid(1)));
  EXPECT_FALSE(l->commit(r, qid(1)));  // a reservation books exactly once
  EXPECT_EQ(l->state(1)->spent.eps_micro, 5u);
}

TEST_F(LedgerTest, ReleasedReservationIsNotDurable) {
  {
    auto l = BudgetLedger::open(path_).value();
    ASSERT_TRUE(l->set_total(1, {10, 0}));
    auto r = l->reserve(1, {5, 0}).value();
    l->release(r);
  }
  auto l = BudgetLedger::open(path_).value();
  EXPECT_EQ(l->state(1)->spent.eps_micro, 0u);
}

TEST_F(LedgerTest, TornTailIsTruncated) {
  {
    auto l = BudgetLedger::open(path_).value();
    ASSERT_TRUE(l->set_total(1, {100, 0}));
    auto r = l->reserve(1, {5, 0}).value();
    ASSERT_TRUE(l->commit(r, qid(1)));
  }
  const auto good = fs::file_size(path_);
  {
    std::ofstream f(path_, std::ios::binary | std::ios::app);
    f.write("\x29\x00\x00\x00garbage", 11);  // plausible length, torn body
  }
  auto l = BudgetLedger::open(path_).value();
  EXPECT_EQ(l->truncated_bytes(), 11u);
  EXPECT_EQ(fs::file_size(path_), good);
  EXPECT_EQ(l->state(1)->spent.eps_micro, 5u);
  // And appending after recovery works.
  auto r = l->reserve(1, {5, 0}).value();
  ASSERT_TRUE(l->commit(r, qid(2)));
  EXPECT_EQ(BudgetLedger::open(path_).value()->state(1)->spent.eps_micro, 10u);
}

TEST_F(LedgerTest, CorruptRecordStopsReplay) {
  {
    auto l = BudgetLedger::open(path_).value();
    ASSERT_TRUE(l->set_total(1, {100, 0}));
    for (std::uint8_t i = 0; i < 3; ++i) {
      auto r = l->reserve(1, {1, 0}).value();
      ASSERT_TRUE(l->commit(r, qid(i)));
    }
  }
  {
    // Flip a byte inside the 3rd record's payload → CRC mismatch.
    std::fstream f(path_, std::ios::binary | std::ios::in | std::ios::out);
    f.seekp(49 * 2 + 30);
    f.put('\x7f');
  }
  auto l = BudgetLedger::open(path_).value();
  EXPECT_EQ(l->recovered_records(), 2u);
  EXPECT_EQ(l->state(1)->spent.eps_micro, 1u);
}

// Crash test (SPEC §7.7): a child commits in a loop and reports each commit
// acknowledged to "the client" through a pipe; the parent SIGKILLs it at a random
// moment. After recovery, spent must cover every acknowledged commit, and may
// exceed it by at most the one commit that was durable but not yet acknowledged.
TEST_F(LedgerTest, SurvivesSigkill) {
  std::mt19937 gen(12345);
  for (int round = 0; round < 15; ++round) {
    fs::remove(path_);
    {
      auto l = BudgetLedger::open(path_).value();
      ASSERT_TRUE(l->set_total(1, {1'000'000'000, 0}));
    }
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
      ::close(fds[0]);
      auto l = BudgetLedger::open(path_).value();
      for (;;) {
        auto r = l->reserve(1, {1, 0});
        if (!r || !l->commit(*r, qid(1))) ::_exit(2);
        const char ack = 'a';
        if (::write(fds[1], &ack, 1) != 1) ::_exit(3);
      }
    }
    ::close(fds[1]);
    ::usleep(std::uniform_int_distribution<int>(2'000, 40'000)(gen));
    ::kill(pid, SIGKILL);
    int status = 0;
    ::waitpid(pid, &status, 0);
    std::uint64_t acked = 0;
    char buf[4096];
    for (ssize_t n; (n = ::read(fds[0], buf, sizeof buf)) > 0;) acked += std::uint64_t(n);
    ::close(fds[0]);

    auto l = BudgetLedger::open(path_).value();
    const std::uint64_t spent = l->state(1)->spent.eps_micro;
    EXPECT_GE(spent, acked) << "round " << round << ": lost an acknowledged commit";
    EXPECT_LE(spent, acked + 1) << "round " << round;
  }
}

}  // namespace
}  // namespace ldb::privacy
