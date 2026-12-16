// Isolated, single-volume user-mode benchmark for the CV84X6 3cbaef2 ABI.
// Compile like trace.cpp. Use only with bench.py in a fresh process. Never
// install this library into a serving image. It observes two matching normal
// submissions per static signature and checks every byte against BMRT before
// reusing the template. Only IO_TAG tensor addresses may vary. No persistence,
// external descriptors, concurrent loads, allocation or model switching.
#include <bmlib_runtime.h>
#include <bmruntime_interface.h>
#include <dlfcn.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
template <typename T>
T next(const char* name) {
  auto f = reinterpret_cast<T>(dlsym(RTLD_NEXT, name));
  if (!f) std::abort();
  return f;
}
auto kernel() {
  static auto fn = next<decltype(&tpu_kernel_launch_from_multi_cores)>(
      "tpu_kernel_launch_from_multi_cores");
  return fn;
}
template <typename T>
T read(const uint8_t* p) {
  T result;
  std::memcpy(&result, p, sizeof(result));
  return result;
}

struct Packet {
  bm_handle_t handle{};
  tpu_kernel_function_t id{};
  int matches = 0;
  bool disabled = false;
  std::vector<uint8_t> data;

  // The per-core block consists of two vectors of (user address,
  // compiled IO tag, bytes) and an opaque command suffix. Require the
  // real model's marks, counts, sizes and all four equal block lengths.
  bool bind(const bm_tensor_t in[], int ni, bm_tensor_t out[], int no, bool verify) {
    const size_t size = data.size()/4;
    if (!size || size*4 != data.size() || size < 8+20*size_t(ni+no)) return false;
    for (int c = 0; c < 4; ++c) {
      auto* p = data.data() + size*c;
      for (int side = 0; side < 2; ++side) {
        const int count = side ? no : ni;
        if (read<int>(p) != count) return false;
        p += 4;
        for (int i = 0; i < count; ++i, p += 20) {
          const auto& t = side ? out[i] : in[i];
          const uint64_t addr = bm_mem_get_device_addr(t.device_mem);
          auto tag = (read<uint64_t>(p+8)>>40) & 31;
          if (!addr || tag < 4 || tag > 29 ||
              read<uint32_t>(p+16) > bm_mem_get_device_size(t.device_mem)) return false;
          if (verify && read<uint64_t>(p) != addr) return false;
          std::memcpy(p, &addr, sizeof(addr));
        }
      }
    }
    return true;
  }
};

struct Observation {
  int calls = 0;
  bm_handle_t h{};
  tpu_kernel_function_t id{};
  std::vector<uint8_t> bytes;
};
thread_local Observation* recording;
thread_local std::unordered_map<std::string, Packet> cache;
std::atomic<uint64_t> hits{0}, comparisons{0}, bypassed{0}, rejected{0};
std::atomic<bool> closed{false};

void key_tensors(std::string& key, const bm_tensor_t* tensors, int count) {
  for (int i = 0; i < count; ++i) {
    const auto& t = tensors[i];
    key.append(reinterpret_cast<const char*>(&t.dtype), sizeof(t.dtype));
    key.append(reinterpret_cast<const char*>(&t.st_mode), sizeof(t.st_mode));
    key.append(reinterpret_cast<const char*>(&t.shape.num_dims), sizeof(int));
    key.append(reinterpret_cast<const char*>(t.shape.dims), sizeof(int)*t.shape.num_dims);
  }
}
}  // namespace

extern "C" void bmrt_destroy(void* rt) {
  static auto fn = next<decltype(&bmrt_destroy)>("bmrt_destroy");
  if (!closed.exchange(true)) {
    std::fprintf(stderr, "prebind hits=%llu compared=%llu fallback=%llu rejected=%llu\n",
                 (unsigned long long)hits.load(), (unsigned long long)comparisons.load(),
                 (unsigned long long)bypassed.load(), (unsigned long long)rejected.load());
  }
  fn(rt);
}

extern "C" bm_status_t tpu_kernel_launch_from_multi_cores(
    bm_handle_t h, tpu_kernel_function_t id, void* args, size_t size, int groups, int cores) {
  if (recording) {
    ++recording->calls;
    if (groups == 1 && cores == 4 && args && size && size < 65536) {
      recording->h = h;
      recording->id = id;
      auto* first = static_cast<const uint8_t*>(args);
      recording->bytes.assign(first, first + size);
    }
  }
  return kernel()(h, id, args, size, groups, cores);
}

extern "C" bool bmrt_launch_tensor_ex(void* rt, const char* name, const bm_tensor_t in[],
                                       int ni, bm_tensor_t out[], int no, bool own, bool stmode) {
  static auto fn = next<decltype(&bmrt_launch_tensor_ex)>("bmrt_launch_tensor_ex");
  auto fallback = [&]() { return fn(rt, name, in, ni, out, no, own, stmode); };
  if (closed || !name || std::strncmp(name, "qwen36_", 7) || !own || !stmode ||
      !in || !out || ni <= 0 || no <= 0 || ni+no > 26 || recording) return fallback();
  std::string key(name);
  key.append(reinterpret_cast<const char*>(&rt), sizeof(rt));
  key.append(reinterpret_cast<const char*>(&ni), sizeof(ni));
  key.append(reinterpret_cast<const char*>(&no), sizeof(no));
  key_tensors(key, in, ni);
  key_tensors(key, out, no);
  auto& p = cache[key];
  if (p.disabled) {
    ++bypassed;
    return fallback();
  }
  if (p.matches >= 2) {
    if (!p.bind(in, ni, out, no, false)) {
      ++rejected;
      p.disabled = true;
      return fallback();
    }
    ++hits;
    return kernel()(p.handle, p.id, p.data.data(), p.data.size(), 1, 4) == BM_SUCCESS;
  }
  Observation obs;
  recording = &obs;
  bool ok = fallback();
  recording = nullptr;
  if (!ok || obs.calls != 1 || obs.bytes.empty()) {
    p.disabled = true;
  } else if (p.matches == 0) {
    p.data = std::move(obs.bytes);
    p.handle = obs.h;
    p.id = obs.id;
    p.disabled = !p.bind(in, ni, out, no, true);
  } else {
    p.disabled = !(p.handle == obs.h && p.id == obs.id &&
                   p.bind(in, ni, out, no, false) && p.data == obs.bytes);
    ++comparisons;
  }
  if (p.disabled) ++rejected;
  ++p.matches;
  return ok;
}
