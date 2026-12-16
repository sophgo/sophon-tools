#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace cv84x6::experts {

struct WaveProfile {
  double& first_gather;
  double& sync;
  double& cpu;
  double& last_scatter;
};

// One submitting thread per engine, at most one outstanding wave. The SDK
// waits on the submitting thread's completion sequence. Keep launch and
// fence together even when only part of a wave reached the device.
class WaveWorker {
 public:
  void init() {
    if (thread_.joinable()) return;
    stop_ = false;
    thread_ = std::thread([this] {
      for (;;) {
        std::unique_lock<std::mutex> lock(mu_);
        request_.wait(lock, [&] { return stop_ || busy_; });
        if (stop_ && !busy_) return;
        auto job = std::move(job_);
        lock.unlock();
        const bool ok = job();
        lock.lock();
        ok_ = ok;
        busy_ = false;
        lock.unlock();
        done_.notify_one();
      }
    });
  }

  void shutdown() {
    if (!thread_.joinable()) return;
    {
      std::lock_guard<std::mutex> lock(mu_);
      stop_ = true;
    }
    request_.notify_one();
    thread_.join();
  }

  ~WaveWorker() { shutdown(); }

  // Gather the next bank while the device runs. Submit it before reducing
  // the previous bank, then reuse that previous bank only after reduction.
  // Finish owns the model-specific zeroing and final cache flush.
  template <class Waves, class Gather, class Launch, class Sync, class Reduce, class Finish>
  bool run(const Waves& waves, Gather gather, Launch launch, Sync sync, Reduce reduce,
           Finish finish, WaveProfile* profile = nullptr) {
    if (waves.empty()) return finish();
    const bool async = thread_.joinable();
    auto fence = [&]() noexcept {
      try {
        return sync(async);
      } catch (...) {
        return false;
      }
    };
    auto issue = [&](size_t i) noexcept {
      try {
        return launch(waves[i], int(i & 1u));
      } catch (...) {
        return false;
      }
    };
    auto work = [&](size_t i) {
      const bool ok = issue(i);
      return fence() && ok;
    };
    auto submit = [&](size_t i) {
      if (!async) return issue(i);
      enqueue([&work, i] { return work(i); });
      return true;
    };
    auto wait = [&] { return async ? join_job() : fence(); };
    struct Pending {
      decltype(wait)& drain;
      bool active = false;
      ~Pending() { if (active) drain(); }
      bool complete() {
        active = false;
        return drain();
      }
    } pending{wait};

    auto now = [] {
      using clock = std::chrono::steady_clock;
      return std::chrono::duration<double, std::micro>(clock::now().time_since_epoch()).count();
    };
    double start = profile ? now() : 0;
    if (!gather(waves[0], 0)) return false;
    pending.active = true;
    if (!submit(0)) return false;
    if (profile) profile->first_gather += now() - start;
    if (waves.size() > 1) {
      if (profile) start = now();
      if (!gather(waves[1], 1)) return false;
      if (profile) profile->cpu += now() - start;
    }
    for (size_t i = 1; i < waves.size(); ++i) {
      const int previous = int((i - 1) & 1u);
      if (profile) start = now();
      if (!pending.complete()) return false;
      pending.active = true;
      if (!submit(i)) return false;
      const double split = profile ? now() : 0;
      if (!reduce(waves[i - 1], previous)) return false;
      if (i + 1 < waves.size() && !gather(waves[i + 1], previous)) return false;
      if (profile) {
        profile->sync += split - start;
        profile->cpu += now() - split;
      }
    }
    if (profile) start = now();
    if (!pending.complete()) return false;
    const double split = profile ? now() : 0;
    if (!reduce(waves.back(), int((waves.size() - 1) & 1u)) || !finish()) return false;
    if (profile) {
      profile->sync += split - start;
      profile->last_scatter += now() - split;
    }
    return true;
  }

 private:
  void enqueue(std::function<bool()> job) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      job_ = std::move(job);
      busy_ = true;
    }
    request_.notify_one();
  }

  bool join_job() {
    std::unique_lock<std::mutex> lock(mu_);
    done_.wait(lock, [&] { return !busy_; });
    return ok_;
  }

  std::thread thread_;
  std::mutex mu_;
  std::condition_variable request_, done_;
  std::function<bool()> job_;
  bool stop_ = false;
  bool busy_ = false;
  bool ok_ = true;
};

}  // namespace cv84x6::experts
