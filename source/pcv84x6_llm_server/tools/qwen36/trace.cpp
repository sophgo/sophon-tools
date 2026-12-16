// Isolated profiling probe for the SoC runtime. No firmware profiling modes.
// g++ -std=c++17 -O2 -shared -fPIC trace.cpp -I$SDK/include -L$SDK/lib
//   -Wl,--no-as-needed -lbmrt -lbmlib -ldl -o trace.so
// Use LD_PRELOAD with bench.py. Bracket only completed, single-engine calls.
// Timings are nested: launch includes bmlib which includes the submit ioctl.
// Per-net fences perturb scheduling and must never be used to report throughput.
#include <bmlib_runtime.h>
#include <bmruntime_interface.h>
#include <dlfcn.h>
#include <time.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
using u64 = uint64_t;
u64 ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return u64(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

struct Event {
  const char* kind;
  u64 start, end;
  int arg0, arg1;
  char net[56];
};
constexpr size_t capacity = 2000000;
Event events[capacity];
std::atomic<size_t> cursor{0};
std::atomic<int> mode{0};
thread_local bm_handle_t handle;
thread_local const char* net;

void record(const char* kind, u64 start, int a = 0, int b = 0) {
  const auto end = ns();
  size_t n = cursor.fetch_add(1, std::memory_order_relaxed);
  if (n >= capacity) return;
  auto& e = events[n];
  e.kind = kind;
  e.start = start;
  e.end = end;
  e.arg0 = a;
  e.arg1 = b;
  std::snprintf(e.net, sizeof(e.net), "%s", net ? net : "-");
}

template <typename F>
F real(const char* name) {
  auto fn = reinterpret_cast<F>(dlsym(RTLD_NEXT, name));
  if (!fn) {
    std::fprintf(stderr, "missing profiling symbol %s\n", name);
    std::abort();
  }
  return fn;
}
}  // namespace

extern "C" void q36_trace_begin(int fence) {
  cursor.store(0);
  mode.store(fence ? 2 : 1);
}

extern "C" int q36_trace_end(const char* path) {
  mode.store(0);
  const size_t count = cursor.load();
  if (count > capacity) return -1;
  auto* fp = std::fopen(path, "w");
  if (!fp) return -2;
  std::fprintf(fp, "kind,net,start_ns,ns,arg0,arg1\n");
  for (size_t i = 0; i < count; ++i) {
    const auto& e = events[i];
    std::fprintf(fp, "%s,%s,%llu,%llu,%d,%d\n", e.kind, e.net,
                 (unsigned long long)e.start, (unsigned long long)(e.end - e.start),
                 e.arg0, e.arg1);
  }
  const bool error = std::ferror(fp);
  return std::fclose(fp) || error ? -3 : int(count);
}

extern "C" int platform_ioctl(bm_handle_t h, unsigned int command, void* arg) {
  static auto fn = real<decltype(&platform_ioctl)>("platform_ioctl");
  if (!mode.load()) return fn(h, command, arg);
  handle = h;
  const auto t = ns();
  const int rc = fn(h, command, arg);
  record("ioctl", t, command & 0xffff, rc);
  return rc;
}

extern "C" bm_status_t tpu_kernel_launch_from_multi_cores(
    bm_handle_t h, tpu_kernel_function_t id, void* args, size_t size, int groups, int cores) {
  static auto fn = real<decltype(&tpu_kernel_launch_from_multi_cores)>(
      "tpu_kernel_launch_from_multi_cores");
  if (!mode.load()) return fn(h, id, args, size, groups, cores);
  handle = h;
  const auto t = ns();
  const auto rc = fn(h, id, args, size, groups, cores);
  record("bmlib", t, int(size), cores);
  return rc;
}

namespace {
thread_local bool active = false;

template <typename Sync>
bm_status_t trace_sync(int core, Sync sync) {
  // Some SDKs implement the default wait in terms of the per-core wait.
  if (!mode.load() || active) return sync();
  active = true;
  const auto t = ns();
  auto rc = sync();
  record(net ? "fence" : "sync", t, int(rc), core);
  active = false;
  return rc;
}

template <typename Launch>
bool trace_launch(const char* name, const bm_tensor_t in[], int ni,
                  int first_core, Launch launch) {
  const auto tracing = mode.load();
  if (!tracing || net) return launch();
  handle = nullptr;
  net = name;
  auto dim = [&](int idx) {
    return ni > idx && in[idx].shape.num_dims > 1 ? in[idx].shape.dims[1] : -1;
  };
  const auto t = ns();
  bool ok = launch();
  record("launch", t, dim(0), dim(1));
  if (ok && tracing == 2) {
    if (!handle) std::fprintf(stderr, "no device handle for %s\n", name);
    ok = handle && (first_core < 0 ? bm_thread_sync(handle)
                                   : bm_thread_sync_from_core(handle, first_core)) == BM_SUCCESS;
  }
  net = nullptr;
  return ok;
}
}  // namespace

extern "C" bm_status_t bm_thread_sync(bm_handle_t h) {
  static auto fn = real<decltype(&bm_thread_sync)>("bm_thread_sync");
  return trace_sync(-1, [&] { return fn(h); });
}

extern "C" bm_status_t bm_thread_sync_from_core(bm_handle_t h, int core) {
  static auto fn = real<decltype(&bm_thread_sync_from_core)>("bm_thread_sync_from_core");
  return trace_sync(core, [&] { return fn(h, core); });
}

extern "C" bool bmrt_launch_tensor_ex(void* rt, const char* name,
                                       const bm_tensor_t in[], int ni, bm_tensor_t out[],
                                       int no, bool own, bool stmode) {
  static auto fn = real<decltype(&bmrt_launch_tensor_ex)>("bmrt_launch_tensor_ex");
  return trace_launch(name, in, ni, -1,
                      [&] { return fn(rt, name, in, ni, out, no, own, stmode); });
}

extern "C" bool bmrt_launch_tensor_multi_cores(
    void* rt, const char* name, const bm_tensor_t in[], int ni, bm_tensor_t out[],
    int no, bool own, bool stmode, const int* ids, int count) {
  static auto fn = real<decltype(&bmrt_launch_tensor_multi_cores)>("bmrt_launch_tensor_multi_cores");
  return trace_launch(name, in, ni, ids && count > 0 ? ids[0] : -1,
                      [&] { return fn(rt, name, in, ni, out, no, own, stmode, ids, count); });
}
