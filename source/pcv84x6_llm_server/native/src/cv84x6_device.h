#pragma once

#include "cv84x6_launch.h"
#include <map>
#include <mutex>
#include <utility>

namespace cv84x6 {

// CV84X6 MemoryManager::Instance(bm_handle_t) retains the first borrowed
// handle per device via call_once. Every engine must participate: freeing
// that handle leaves even an unrelated model's next CoeffMemory::Register
// with a dangling pointer. Models still release all tensors and their BMRT.
// Never rebind a live handle. Each device has at most nine placements.
inline bm_handle_t resident_handle(int device, const LaunchPlan& plan) {
  static std::mutex mu;
  struct Owner {
    bm_handle_t handle = nullptr;
    ~Owner() { if (handle) bm_dev_free(handle); }
  };
  static std::map<std::pair<int, int>, Owner> handles;
  std::lock_guard<std::mutex> lock(mu);
  const auto key = std::make_pair(device, plan.mask());
  const auto it = handles.find(key);
  if (it != handles.end()) return it->second.handle;
  bm_handle_t h = nullptr;
  if (bm_dev_request(&h, device) != BM_SUCCESS || !h) return nullptr;
  if (!plan.bind(h)) {
    bm_dev_free(h);
    return nullptr;
  }
  handles[key].handle = h;
  return h;
}

// The caller borrows this handle until the runtime is destroyed.
inline bm_handle_t open_device(int device, LaunchPlan& plan, CoreOptions options) {
  return plan.configure(options) ? resident_handle(device, plan) : nullptr;
}

}  // namespace cv84x6
