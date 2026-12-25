#include "common/cancel_watcher.h"

#include <atomic>
#include <chrono>
#include <thread>

#include <gtest/gtest.h>

using namespace std::chrono_literals;

TEST(CancelWatcher, DestructionDoesNotWaitForThePollPeriod) {
  std::stop_source target;
  const auto t0 = std::chrono::steady_clock::now();
  {
    ldb::CancelWatcher w([] { return false; }, target, 500ms);
    std::this_thread::sleep_for(5ms);
  }
  const auto took = std::chrono::steady_clock::now() - t0;
  EXPECT_LT(took, 200ms);  // a sleeping poller would hold destruction for ~500 ms
  EXPECT_FALSE(target.stop_requested());
}

TEST(CancelWatcher, RequestsStopWhenCancelled) {
  std::stop_source target;
  std::atomic<bool> cancelled{false};
  ldb::CancelWatcher w([&] { return cancelled.load(); }, target, 1ms);
  EXPECT_FALSE(target.stop_requested());
  cancelled = true;
  for (int i = 0; i < 2000 && !target.stop_requested(); ++i) std::this_thread::sleep_for(1ms);
  EXPECT_TRUE(target.stop_requested());
}
