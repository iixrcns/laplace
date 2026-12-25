#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

namespace ldb {

// Asks `cancelled` every `period` from a background thread and stops `target` once it says
// yes, e.g. when the client dropped a gRPC call.
// It waits on a condition variable and not in a plain sleep for a reason: the sleeping version
// held every finished call for up to 50 ms, and that capped throughput at about 73 queries/s.
class CancelWatcher {
 public:
  CancelWatcher(std::function<bool()> cancelled, std::stop_source target,
                std::chrono::milliseconds period = std::chrono::milliseconds(50))
      : thread_([this, cancelled = std::move(cancelled), target, period](std::stop_token done) mutable {
          std::mutex m;
          std::unique_lock lk(m);
          for (;;) {
            cv_.wait_for(lk, done, period, [] { return false; });
            if (done.stop_requested()) return;
            if (cancelled()) {
              target.request_stop();
              return;
            }
          }
        }) {}

  CancelWatcher(const CancelWatcher&) = delete;
  CancelWatcher& operator=(const CancelWatcher&) = delete;

 private:
  std::condition_variable_any cv_;  // declared before thread_: constructed first, destroyed last
  std::jthread thread_;
};

}  // namespace ldb
