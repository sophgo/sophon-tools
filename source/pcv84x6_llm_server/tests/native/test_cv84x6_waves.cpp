#include "cv84x6_waves.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <numeric>
#include <thread>
#include <vector>

namespace {
using cv84x6::experts::WaveWorker;

enum class Fail { None, Gather, Launch, Sync, Reduce, Finish };

// Each slot may be overwritten only after its result has been consumed.
// The SDK's completion queue belongs to the submitting thread.
void exercise(WaveWorker& worker, bool async, int count, Fail failure, int at) {
  const auto caller = std::this_thread::get_id();
  std::vector<int> waves(count);
  std::iota(waves.begin(), waves.end(), 0);
  std::array<int, 2> slots{-1, -1};
  std::atomic<int> inflight{-1};
  std::thread::id submitter;
  int next = 0, launches = 0, waits = 0, finishes = 0;
  auto gather = [&](int row, int bank) {
    assert(caller == std::this_thread::get_id());
    assert(bank == row % 2 && slots[bank] == -1);
    slots[bank] = row;
    return failure != Fail::Gather || at != row;
  };
  auto launch = [&](int row, int bank) {
    assert(slots[bank] == row && inflight == -1);
    submitter = std::this_thread::get_id();
    assert(async == (submitter != caller));
    assert(launches == row);
    ++launches;
    // Even a failed submission may follow a successful gather on the TPU.
    inflight = row;
    return failure != Fail::Launch || at != row;
  };
  auto sync = [&](bool offloaded) {
    assert(offloaded == async && std::this_thread::get_id() == submitter);
    int row = inflight.exchange(-1);
    assert(row == waits);
    ++waits;
    return failure != Fail::Sync || at != row;
  };
  auto reduce = [&](int row, int bank) {
    assert(caller == std::this_thread::get_id());
    assert(row == next && inflight != row && slots[bank] == row);
    ++next;
    slots[bank] = -1;
    return failure != Fail::Reduce || at != row;
  };
  auto finish = [&] {
    assert(inflight == -1 && next == count);
    ++finishes;
    return failure != Fail::Finish;
  };
  double a = 0, b = 0, c = 0, d = 0;
  cv84x6::experts::WaveProfile profile{a, b, c, d};
  const bool ok = worker.run(waves, gather, launch, sync, reduce, finish, count % 2 ? nullptr : &profile);
  assert(ok == (failure == Fail::None));
  assert(inflight == -1 && waits == launches);
  assert(finishes == (ok || failure == Fail::Finish));
  if (ok) assert(launches == count && next == count);
  if (failure == Fail::Sync || failure == Fail::Launch) {
    // An inline launch failure returns before the previous reduction.
    const bool early = failure == Fail::Launch && !async && at > 0;
    assert(next == at - int(early) && launches == at + 1);
  }
  if (failure == Fail::Reduce) assert(launches == std::min(count, at + 2));
  if (failure == Fail::Gather) assert(launches == at);
}
}  // namespace

int main() {
  WaveWorker worker;
  for (bool async : {false, true, false, true}) {
    if (async) worker.init();
    for (int n : {0, 1, 2, 3, 8, 21}) {
      exercise(worker, async, n, Fail::None, 0);
      for (int i = 0; i < n; ++i) {
        for (Fail f : {Fail::Gather, Fail::Launch, Fail::Sync, Fail::Reduce}) {
          exercise(worker, async, n, f, i);
        }
      }
      exercise(worker, async, n, Fail::Finish, 0);
    }
    worker.shutdown();
  }
  std::puts("test_cv84x6_waves: passed");
}
