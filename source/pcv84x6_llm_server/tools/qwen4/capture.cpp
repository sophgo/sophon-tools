// Validation only. Capture BF16 slabs after the engine's own fence, including
// for legacy runtimes which expose only top-1. Never preload for timing runs.
// g++ -O2 -std=c++17 -shared -fPIC capture.cpp -I$SDK/include -L$SDK/lib
//     -Wl,--no-as-needed -lbmrt -lbmlib -ldl -o capture.so
#include <bmlib_runtime.h>
#include <bmruntime_interface.h>
#include <dlfcn.h>

#include <cstdint>
#include <cstring>

namespace {
constexpr int kVocabulary = 248320;
constexpr char kPrefix[] = "qwen4_cb_lm_head_b";
thread_local bm_handle_t device;
thread_local bm_device_mem_t slabs[4];
thread_local int rows, shards;

bool record(bool ok, const char* name, const bm_tensor_t* out, int no, bool own) {
  if (!name || std::strncmp(name, kPrefix, sizeof(kPrefix) - 1)) return ok;
  rows = 0;
  device = nullptr;
  if (!ok || !own || !out || (no != 3 && no != 4 && no != 6)) return ok;
  shards = no - 2;  // BF16 logits followed by the ArgMax pair.
  for (int i = 0; i < shards; ++i) {
    const auto& s = out[i].shape;
    if (out[i].dtype != BM_BFLOAT16 || s.num_dims != 2 ||
        s.dims[0] != out[0].shape.dims[0] || s.dims[1] != kVocabulary / shards)
      return ok;
    slabs[i] = out[i].device_mem;
  }
  rows = out[0].shape.dims[0];
  return ok;
}

bm_status_t fence(bm_handle_t handle, bm_status_t status) {
  if (rows) device = status == BM_SUCCESS ? handle : nullptr;
  return status;
}
}  // namespace

extern "C" bool bmrt_launch_tensor_ex(void* rt, const char* name, const bm_tensor_t in[], int ni,
                                      bm_tensor_t out[], int no, bool own, bool stmode) {
  static auto fn =
      reinterpret_cast<decltype(&bmrt_launch_tensor_ex)>(dlsym(RTLD_NEXT, "bmrt_launch_tensor_ex"));
  return record(fn && fn(rt, name, in, ni, out, no, own, stmode), name, out, no, own);
}

extern "C" bool bmrt_launch_tensor_multi_cores(
    void* rt, const char* name, const bm_tensor_t in[], int ni, bm_tensor_t out[],
    int no, bool own, bool stmode, const int* ids, int count) {
  static auto fn = reinterpret_cast<decltype(&bmrt_launch_tensor_multi_cores)>(
      dlsym(RTLD_NEXT, "bmrt_launch_tensor_multi_cores"));
  return record(fn && fn(rt, name, in, ni, out, no, own, stmode, ids, count), name, out, no, own);
}

extern "C" bm_status_t bm_thread_sync(bm_handle_t h) {
  static auto fn = reinterpret_cast<decltype(&bm_thread_sync)>(dlsym(RTLD_NEXT, "bm_thread_sync"));
  return fence(h, fn ? fn(h) : BM_ERR_FAILURE);
}

extern "C" bm_status_t bm_thread_sync_from_core(bm_handle_t h, int id) {
  static auto fn = reinterpret_cast<decltype(&bm_thread_sync_from_core)>(
      dlsym(RTLD_NEXT, "bm_thread_sync_from_core"));
  return fence(h, fn ? fn(h, id) : BM_ERR_FAILURE);
}

extern "C" int q4_capture_read(int count, uint16_t* dst) {
  const int physical = rows;
  rows = 0;
  if (!device || !dst || count < 1 || count > physical || count > 16) return 0;
  const int elements = count * (kVocabulary / shards);
  for (int i = 0; i < shards; ++i) {
    if (bm_memcpy_d2s_partial(device, dst, slabs[i], elements * sizeof(*dst)) != BM_SUCCESS)
      return 0;
    dst += elements;
  }
  return physical;
}
