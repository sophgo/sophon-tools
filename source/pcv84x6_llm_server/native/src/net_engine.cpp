// The generic single-graph runner behind cv_net_*. See net_engine.h for why it
// exists and what it refuses to do.
//
// The launch discipline is the same as the other engines': bmrt_launch_tensor_ex
// over the graph's own stage-0 memories, a sync before reading anything back,
// and buffers that are the graph's (so a rebuild with different shapes needs no
// change here). What differs is that no name is looked up: a one-graph bmodel
// has exactly one network and its name is whatever the compiler chose.

#include "cv84x6_device.h"
#include "net_engine.h"
#include "embed_engine.h"
#include <algorithm>
#include <cmath>
#include <map>
#include <type_traits>

#include "aux_common.h"
#include "bmruntime_interface.h"
#include "bmlib_runtime.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace cv84x6 {

namespace {

// Same NPU heap mask the other engines use: only buffers allocated from the NPU
// heap may be handed to the driver.
constexpr int kNpuHeapMask = 3;

// One host<->device element, in whichever direction the dtype requires.
// float32 is a straight copy; the three 16-bit types go through the same
// conversions aux_common.h already uses (which include the fp16 denormal
// branch a naive bit shift gets wrong).
inline float read_element(const void* base, long long i, bm_data_type_t dtype) {
  switch (dtype) {
    case BM_FLOAT32:
      return static_cast<const float*>(base)[i];
    case BM_FLOAT16:
      return aux::fp16_to_f32(static_cast<const uint16_t*>(base)[i]);
    case BM_BFLOAT16:
      return aux::bf16_to_f32(static_cast<const uint16_t*>(base)[i]);
    default:
      return 0.0f;
  }
}

inline void write_element(void* base, long long i, float v, bm_data_type_t dtype) {
  switch (dtype) {
    case BM_FLOAT32:
      static_cast<float*>(base)[i] = v;
      break;
    case BM_FLOAT16:
      static_cast<uint16_t*>(base)[i] = aux::float_to_fp16(v);
      break;
    case BM_BFLOAT16: {
      // Truncation, matching aux::f32_to_bf16: the reference demo takes the
      // upper half rather than rounding, and a rebuild that compares against
      // that demo must not differ by a rounding step.
      //
      // memcpy rather than a reinterpret_cast of &v: type-punning a float
      // through a uint32_t pointer is undefined by the C++ aliasing rules, and
      // gcc says so at -Wall. It happens to work on this target, which is
      // exactly why it must not stay.
      uint32_t bits;
      std::memcpy(&bits, &v, sizeof(bits));
      static_cast<uint16_t*>(base)[i] = static_cast<uint16_t>(bits >> 16);
      break;
    }
    default:
      break;
  }
}

}  // namespace

struct NetEngine::Impl {
  LaunchPlan plan_;
  bm_handle_t handle = nullptr;
  void* bmrt = nullptr;
  std::mutex mu;  // one NPU: launches are serialised
  std::string last_error;

  const bm_net_info_t* net = nullptr;
  int num_stages = 1;

  //: True when the bmodel addresses its I/O by tag rather than by real memory
  //: (``ADDR_MODE_IO_TAG``/``_FUSE``, which is what tpu-mlir emits for a plain
  //: single graph). The graph's own ``input_mems``/``output_mems`` are then
  //: *placeholders* at synthetic addresses like ``0x40000000000`` that no copy
  //: can reach -- ``bm_memcpy_s2d`` rejects them with "out of range", which is
  //: exactly what the first board run of this engine hit. Such a graph needs
  //: caller-owned tensors (``bmrt_tensor_ex``), the same thing ``bmrt_test``
  //: does for every bmodel it runs. See ``load`` for where this is decided and
  //: the chat builds for the other case (they set ADDR_MODE_IO_ALONE/BASIC and
  //: *do* own their buffers).
  bool tagged_io = false;
  //: One device buffer per tensor, in tag mode only. Owned here and freed in
  //: the destructor.
  std::vector<bm_device_mem_t> input_mem;
  std::vector<bm_device_mem_t> output_mem;

  // Scratch for the d2s copy, sized at load from the largest output. Reused
  // across calls: one worker serves many requests and this is a per-image
  // buffer, not a per-graph one.
  std::vector<uint8_t> host_out;
  // Scratch for a converted input, likewise reused.
  std::vector<uint8_t> host_in;

  bool fail(const std::string& msg) {
    last_error = msg;
    return false;
  }

  static long long elements(const bm_shape_t& shape) {
    long long n = 1;
    for (int i = 0; i < shape.num_dims; i++) n *= shape.dims[i];
    return n;
  }

  int dtype_bytes(bm_data_type_t t) const {
    switch (t) {
      case BM_FLOAT32:
      case BM_INT32:
      case BM_UINT32:
        return 4;
      case BM_FLOAT16:
      case BM_BFLOAT16:
      case BM_INT16:
      case BM_UINT16:
        return 2;
      case BM_INT8:
      case BM_UINT8:
        return 1;
      default:
        return 4;
    }
  }

  // The device memory a tensor of this graph actually occupies: the graph's own
  // slot in the non-tagged case, our allocation in the tagged one.
  //
  // Only stage 0 is ever handed out. These bmodels are single-stage (a plain
  // static CNN is by construction), and a multi-stage graph would need one
  // allocation per stage rather than one per tensor -- a shape this engine does
  // not claim to serve, which `load` rejects rather than mis-sizes.
  bm_device_mem_t in_mem(int i) const {
    return tagged_io ? input_mem[static_cast<size_t>(i)]
                     : net->stages[0].input_mems[i];
  }
  bm_device_mem_t out_mem(int i) const {
    return tagged_io ? output_mem[static_cast<size_t>(i)]
                     : net->stages[0].output_mems[i];
  }

  void release() {
    if (!handle) return;
    for (auto& m : input_mem) bm_free_device(handle, m);
    for (auto& m : output_mem) bm_free_device(handle, m);
    input_mem.clear();
    output_mem.clear();
  }
};

NetEngine::NetEngine() : impl_(new Impl()) {}

NetEngine::~NetEngine() {
  if (!impl_) return;
  // Stop first, then release, then drop the handle -- the same order the chat
  // engine uses, and for the same reason: a launch still in flight on another
  // thread (a request that was being served when the worker got its SIGTERM)
  // must finish before anything it wrote to is freed. Taking the mutex is what
  // waits for it; run() holds the same mutex for the whole launch-and-sync.
  {
    std::lock_guard<std::mutex> guard(impl_->mu);
    if (impl_->handle) {
      // Not fatal if this fails: the launch may already have been abandoned by
      // the driver, and the free below still has to happen. It is reported
      // because a sync that fails here is what a wedged TPU looks like.
      if (impl_->plan_.sync(impl_->handle) != BM_SUCCESS) {
        std::fprintf(stderr,
                     "[net] bm_thread_sync failed on teardown; freeing anyway\n");
      }
    }
  }

  impl_->release();
  if (impl_->bmrt) {
    // bmrt_destroy frees the graph's own device memory through libbmrt's
    // process-wide compute pool. That pool *resizes* when the net being
    // destroyed was the largest one left (ComputeMemory::Destroy ->
    // Resize, a free followed by a fresh malloc), and BMRT_ASSERT throws a
    // std::runtime_error when that malloc fails -- observed on the board as
    // "bm_alloc_gmem failed" then "BMRT_ASSERT" on every OCR unload.
    //
    // A throw escaping a destructor calls std::terminate, which killed the
    // worker instead of just failing the unload. Catching it here is not a
    // workaround for the resize itself (closing in reverse creation order is
    // what avoids that -- see OcrBackend.close); it is what keeps a destructor
    // from being able to abort the process at all. Nothing is left to report
    // to a caller at this point, so the log line is the whole response.
    try {
      bmrt_destroy(impl_->bmrt);
    } catch (const std::exception& e) {
      std::fprintf(stderr,
                   "[net] bmrt_destroy threw on teardown: %s -- the driver "
                   "reclaims the device memory when the handle closes\n",
                   e.what());
    } catch (...) {
      std::fprintf(stderr, "[net] bmrt_destroy threw an unknown exception on "
                           "teardown\n");
    }
    impl_->bmrt = nullptr;
  }
  delete impl_;
}

std::string NetEngine::last_error() const { return impl_->last_error; }
int NetEngine::num_inputs() const {
  return impl_->net ? impl_->net->input_num : 0;
}
int NetEngine::num_outputs() const {
  return impl_->net ? impl_->net->output_num : 0;
}
int NetEngine::num_stages() const { return impl_->num_stages; }

int NetEngine::input_dims(int index, int* dims, int cap) const {
  const Impl& e = *impl_;
  if (!e.net || index < 0 || index >= e.net->input_num) return -1;
  const bm_shape_t& s = e.net->stages[0].input_shapes[index];
  for (int i = 0; i < s.num_dims && i < cap; i++) dims[i] = s.dims[i];
  return s.num_dims;
}

int NetEngine::output_dims(int index, int* dims, int cap) const {
  const Impl& e = *impl_;
  if (!e.net || index < 0 || index >= e.net->output_num) return -1;
  const bm_shape_t& s = e.net->stages[0].output_shapes[index];
  for (int i = 0; i < s.num_dims && i < cap; i++) dims[i] = s.dims[i];
  return s.num_dims;
}

long long NetEngine::input_elements(int index) const {
  const Impl& e = *impl_;
  if (!e.net || index < 0 || index >= e.net->input_num) return -1;
  return Impl::elements(e.net->stages[0].input_shapes[index]);
}

long long NetEngine::output_elements(int index) const {
  const Impl& e = *impl_;
  if (!e.net || index < 0 || index >= e.net->output_num) return -1;
  return Impl::elements(e.net->stages[0].output_shapes[index]);
}

int NetEngine::input_dtype(int index) const {
  const Impl& e = *impl_;
  if (!e.net || index < 0 || index >= e.net->input_num) return -1;
  return static_cast<int>(e.net->input_dtypes[index]);
}

int NetEngine::output_dtype(int index) const {
  const Impl& e = *impl_;
  if (!e.net || index < 0 || index >= e.net->output_num) return -1;
  return static_cast<int>(e.net->output_dtypes[index]);
}

bool NetEngine::load(const std::string& model_path, int dev_id) {
  return load_with_cores(model_path, dev_id, {});
}

bool NetEngine::load_with_cores(const std::string& model_path, int dev_id, CoreOptions cores) {
  Impl& e = *impl_;
  e.handle = cv84x6::open_device(dev_id, e.plan_, cores);
  if (!e.handle)
    return e.fail("cannot open device with requested core_list");
  e.bmrt = bmrt_create(e.handle);
  if (!e.bmrt) return e.fail("bmrt_create failed");
  bmrt_set_flags(e.bmrt, BM_RUNTIME_SHARE_MEM);
  if (!bmrt_load_bmodel(e.bmrt, model_path.c_str())) {
    return e.fail("bmrt_load_bmodel failed (wrong chip or corrupt file?): " + model_path);
  }
  if (!e.plan_.inspect(e.bmrt)) return e.fail("inconsistent BModel core count");

  const int count = bmrt_get_network_number(e.bmrt);
  if (count < 1) return e.fail("bmodel contains no graph");
  if (count > 1) {
    // Refused rather than "run the first one": a multi-graph file is a
    // pipeline whose order and wiring this class cannot know, and silently
    // picking one graph would answer a different question than the caller
    // asked. The OCR builds are one graph each; a future multi-graph build
    // needs its own engine, not a guess.
    return e.fail("bmodel contains " + std::to_string(count) +
                  " graphs; this engine runs exactly one");
  }
  const char** names = nullptr;
  bmrt_get_network_names(e.bmrt, &names);
  e.net = bmrt_get_network_info(e.bmrt, names[0]);
  free(names);
  if (!e.net) return e.fail("cannot read the graph's tensor info");

  if (e.net->input_num < 1 || e.net->output_num < 1) {
    return e.fail("graph has no input or no output");
  }
  e.num_stages = e.net->stage_num > 0 ? e.net->stage_num : 1;
  if (e.num_stages != 1) {
    // Refused for the reason in `in_mem`: one allocation per tensor is correct
    // only when there is one stage. Every shipped OCR build is single-stage, so
    // this refuses a build this engine was never tested against rather than
    // sizing its buffers wrongly.
    return e.fail("graph has " + std::to_string(e.num_stages) +
                  " stages; this engine runs single-stage graphs");
  }

  // Decide who owns the I/O memory, once, from the bmodel itself. The two modes
  // are not interchangeable: in tag mode the graph's own mems are synthetic and
  // every copy to them fails, so this is the difference between an engine that
  // runs and one that returns "copying input 0 to the device failed" for a
  // perfectly good bmodel (measured on .151).
  e.tagged_io = e.net->addr_mode == ADDR_MODE_IO_TAG ||
                e.net->addr_mode == ADDR_MODE_IO_TAG_FUSE;
  if (e.tagged_io) {
    // One buffer per tensor, sized in the graph's own dtype. `bmrt_tensor_ex`
    // would do this too, but it also wants an `bm_tensor_t` per call, and this
    // engine passes raw pointers -- so the allocation is explicit and the
    // tensor wrappers are built in `run` from these memories.
    e.input_mem.resize(static_cast<size_t>(e.net->input_num));
    e.output_mem.resize(static_cast<size_t>(e.net->output_num));
    for (int i = 0; i < e.net->input_num; i++) {
      const unsigned int bytes = static_cast<unsigned int>(
          Impl::elements(e.net->stages[0].input_shapes[i]) *
          e.dtype_bytes(e.net->input_dtypes[i]));
      if (bm_malloc_device_byte_heap_mask(e.handle, &e.input_mem[i], kNpuHeapMask,
                                          bytes) != BM_SUCCESS) {
        e.release();
        return e.fail("NPU heap exhausted allocating input " + std::to_string(i) +
                      " (" + std::to_string(bytes) + " bytes)");
      }
    }
    for (int i = 0; i < e.net->output_num; i++) {
      const unsigned int bytes = static_cast<unsigned int>(
          Impl::elements(e.net->stages[0].output_shapes[i]) *
          e.dtype_bytes(e.net->output_dtypes[i]));
      if (bm_malloc_device_byte_heap_mask(e.handle, &e.output_mem[i], kNpuHeapMask,
                                          bytes) != BM_SUCCESS) {
        e.release();
        return e.fail("NPU heap exhausted allocating output " + std::to_string(i) +
                      " (" + std::to_string(bytes) + " bytes)");
      }
    }
  }

  // One host buffer for the largest output. Sized in the graph's own dtype and
  // reused; the conversions to float happen per element on the way out.
  long long largest = 0;
  for (int i = 0; i < e.net->output_num; i++) {
    const long long bytes = Impl::elements(e.net->stages[0].output_shapes[i]) *
                            e.dtype_bytes(e.net->output_dtypes[i]);
    if (bytes > largest) largest = bytes;
  }
  e.host_out.assign(static_cast<size_t>(largest), 0);
  return true;
}

bool NetEngine::run(int stage, const float* const* in, float* const* out) {
  Impl& e = *impl_;
  std::lock_guard<std::mutex> guard(e.mu);
  if (!e.net) return e.fail("network engine is not loaded");
  if (stage < 0 || stage >= e.num_stages) {
    return e.fail("stage " + std::to_string(stage) + " out of range");
  }

  std::vector<bm_tensor_t> tin(static_cast<size_t>(e.net->input_num));
  std::vector<bm_tensor_t> tout(static_cast<size_t>(e.net->output_num));
  for (int i = 0; i < e.net->input_num; i++) {
    bmrt_tensor_with_device(&tin[static_cast<size_t>(i)], e.in_mem(i),
                            e.net->input_dtypes[i],
                            e.net->stages[stage].input_shapes[i]);
  }
  for (int i = 0; i < e.net->output_num; i++) {
    bmrt_tensor_with_device(&tout[static_cast<size_t>(i)], e.out_mem(i),
                            e.net->output_dtypes[i],
                            e.net->stages[stage].output_shapes[i]);
  }

  // Upload. A float32 input is the graph's own layout and goes straight across;
  // anything else is converted element by element into the graph's width, on
  // the host, because the driver copies bytes and would otherwise reinterpret
  // a float as two halves.
  for (int i = 0; i < e.net->input_num; i++) {
    if (!in || !in[i]) {
      return e.fail("run: null input pointer for input " + std::to_string(i));
    }
    const bm_device_mem_t mem = e.in_mem(i);
    const long long n = Impl::elements(e.net->stages[stage].input_shapes[i]);
    const bm_data_type_t dt = e.net->input_dtypes[i];
    // BMRT may align a device slot beyond the host tensor's byte length.
    const int width = e.dtype_bytes(dt);
    if (n <= 0 || n > bm_mem_get_device_size(mem) / width)
      return e.fail("tensor exceeds its device allocation");
    const auto bytes = static_cast<unsigned>(n * width);
    if (dt == BM_FLOAT32) {
      if (bm_memcpy_s2d_partial(e.handle, mem, const_cast<float*>(in[i]), bytes) != BM_SUCCESS) {
        return e.fail("copying input " + std::to_string(i) + " to the device failed");
      }
      continue;
    }
    if (e.host_in.size() < bytes) e.host_in.resize(bytes);
    for (long long k = 0; k < n; k++) {
      write_element(e.host_in.data(), k, in[i][k], dt);
    }
    if (bm_memcpy_s2d_partial(e.handle, mem, e.host_in.data(), bytes) != BM_SUCCESS) {
      return e.fail("copying converted input " + std::to_string(i) + " failed");
    }
  }

  if (!e.plan_.launch(e.bmrt, e.net->name, tin.data(), e.net->input_num,
                             tout.data(), e.net->output_num, true, false)) {
    return e.fail(std::string("launch failed: ") + e.net->name);
  }
  if (e.plan_.sync(e.handle) != BM_SUCCESS) return e.fail("bm_thread_sync failed");

  for (int i = 0; i < e.net->output_num; i++) {
    if (!out || !out[i]) {
      return e.fail("run: null output pointer for output " + std::to_string(i));
    }
    const bm_device_mem_t mem = e.out_mem(i);
    const long long n = Impl::elements(e.net->stages[stage].output_shapes[i]);
    const bm_data_type_t dt = e.net->output_dtypes[i];
    // BMRT may align a device slot beyond the host tensor's byte length.
    const int width = e.dtype_bytes(dt);
    if (n <= 0 || n > bm_mem_get_device_size(mem) / width)
      return e.fail("tensor exceeds its device allocation");
    const auto bytes = static_cast<unsigned>(n * width);
    if (dt == BM_FLOAT32) {
      if (bm_memcpy_d2s_partial(e.handle, out[i], mem, bytes) != BM_SUCCESS) {
        return e.fail("copying output " + std::to_string(i) + " back failed");
      }
      continue;
    }
    if (e.host_out.size() < bytes) e.host_out.resize(bytes);
    if (bm_memcpy_d2s_partial(e.handle, e.host_out.data(), mem, bytes) != BM_SUCCESS) {
      return e.fail("copying output " + std::to_string(i) + " back failed");
    }
    for (long long k = 0; k < n; k++) {
      out[i][k] = read_element(e.host_out.data(), k, dt);
    }
  }
  return true;
}

}  // namespace cv84x6

namespace cv84x6::aux {
namespace {
constexpr int kHidden = 1024;
constexpr int kLimit = 2048;
constexpr uint16_t kMasked = 0xc61c;  // BF16 -9984, same as rounded -10000

void require(bool ok, const char* reason) {
  if (!ok) throw std::invalid_argument(reason);
}

void device(bool ok, const char* reason) {
  if (!ok) throw std::runtime_error(reason);
}

int bucket(int n, int minimum) {
  require(n > 0 && n <= kLimit, "sequence length outside 1..2048");
  while (minimum < n) minimum *= 2;
  return minimum;
}

uint16_t bf16(float x) {
  uint32_t u;
  std::memcpy(&u, &x, 4);
  return static_cast<uint16_t>((u + 0x7fff + ((u >> 16) & 1)) >> 16);
}

struct Spec {
  bm_data_type_t type;
  std::vector<int> dims;
  bool matches(bm_data_type_t dtype, const bm_shape_t& shape) const {
    return type == dtype && shape.num_dims == static_cast<int>(dims.size()) &&
           std::equal(dims.begin(), dims.end(), shape.dims);
  }
};

// Resolve each graph's stages by shape. Their order in a combined file need
// not match the compile order, or even the order in the next group.
struct Graph {
  const bm_net_info_t* net;
  int stage;

  void launch(const LaunchPlan& plan_, void* rt, std::initializer_list<bm_device_mem_t> inputs,
              bm_device_mem_t output) const {
    bm_tensor_t in[10]{}, out{};
    const auto& st = net->stages[stage];
    require(static_cast<int>(inputs.size()) == net->input_num, "unexpected input count");
    for (int i = 0; i < net->input_num; ++i)
      bmrt_tensor_with_device(&in[i], inputs.begin()[i], net->input_dtypes[i], st.input_shapes[i]);
    bmrt_tensor_with_device(&out, output, net->output_dtypes[0], st.output_shapes[0]);
    device(plan_.launch(rt, net->name, in, net->input_num, &out, 1, true, false),
           "fused graph launch failed");
  }
};

Graph resolve(void* rt, const std::string& name, const std::vector<Spec>& inputs, Spec output) {
  const auto* net = bmrt_get_network_info(rt, name.c_str());
  if (net && net->addr_mode == ADDR_MODE_IO_TAG && !net->is_dynamic && net->output_num == 1 &&
      net->input_num == static_cast<int>(inputs.size()) && net->input_num <= 10) {
    for (int s = 0; s < net->stage_num; ++s) {
      const auto& st = net->stages[s];
      if (!output.matches(net->output_dtypes[0], st.output_shapes[0])) continue;
      int i = 0;
      while (i < net->input_num && inputs[i].matches(net->input_dtypes[i], st.input_shapes[i])) ++i;
      if (i == net->input_num) return {net, s};
    }
  }
  throw std::runtime_error("missing or incompatible fused stage: " + name);
}

struct Buffer {
  bm_handle_t h = nullptr;
  bm_device_mem_t mem{};
  Buffer() = default;
  Buffer(const Buffer&) = delete;
  Buffer& operator=(const Buffer&) = delete;
  ~Buffer() { if (h) bm_free_device(h, mem); }

  void allocate(bm_handle_t handle, unsigned bytes) {
    device(bm_malloc_device_byte_heap_mask(handle, &mem, 3, bytes) == BM_SUCCESS,
           "fused I/O allocation failed");
    h = handle;
  }
  void upload(const void* src, unsigned bytes) const {
    require(src && bytes <= bm_mem_get_device_size(mem), "invalid upload");
    device(bm_memcpy_s2d_partial(h, mem, const_cast<void*>(src), bytes) == BM_SUCCESS,
           "fused input copy failed");
  }
  template<class T> void put(const std::vector<T>& data) const {
    upload(data.data(), data.size() * sizeof(T));
  }
  bm_device_mem_t slice(unsigned offset, unsigned bytes) const {
    const unsigned capacity = bm_mem_get_device_size(mem);
    require(offset <= capacity && bytes <= capacity - offset, "invalid device slice");
    return bm_mem_from_device(bm_mem_get_device_addr(mem) + offset, bytes);
  }
};

using Key = std::pair<int, int>;

struct Pipeline {
  LaunchPlan plan_;
  bm_handle_t handle;
  void* rt;
  Graph lookup;
  std::map<Key, std::vector<Graph>> stages;
  Buffer ids, hidden[2], cos_mem, sin_mem, mask;
  std::vector<int32_t> input;
  std::vector<uint16_t> cos_table, sin_table;

  bm_data_type_t valen_mask_dt = BM_FLOAT32;

  Pipeline(bm_handle_t h, void* runtime, bool valen, const LaunchPlan& plan)
      : plan_(plan), handle(h), rt(runtime),
        lookup(resolve(rt, valen ? "valen_tokens" : "embed_tokens", {{BM_INT32, {1, kLimit}}},
                       {BM_BFLOAT16, {1, kLimit, kHidden}})),
        input(kLimit), cos_table(kLimit * 128), sin_table(kLimit * 128) {
    if (valen) {
      const auto* g0 = bmrt_get_network_info(rt, "valen_group_0");
      if (g0 && g0->input_num == 10 && g0->input_dtypes[7] == BM_BFLOAT16)
        valen_mask_dt = BM_BFLOAT16;
    }
    for (int b : {1, 4, 8}) {
      if (valen && b > 1) continue;
      for (int n = valen ? 64 : 32; n <= (b == 1 ? kLimit : 128); n *= 2) {
        Spec x{BM_BFLOAT16, {b, n, kHidden}};
        Spec rope{BM_BFLOAT16, {1, b*n, 1, valen ? 64 : 128}};
        Spec visibility{BM_BFLOAT16, {b, 1, n, n}};
        std::vector<Spec> in{x, rope, rope, visibility};
        if (valen)
          in = {x, {BM_BFLOAT16, {1, 4, 6144}}, {BM_BFLOAT16, {1, 16, 128, 128}},
                rope, rope, visibility, {BM_BFLOAT16, {32, 32}}, {valen_mask_dt, {1, 1, 32, 32}},
                {BM_BFLOAT16, {4, 1, 32, 32}}, {valen_mask_dt, {1, 1, 32, 32}}};
        const std::string prefix = valen ? "valen_group_" : "embed_b" + std::to_string(b) + "_";
        for (int i = 0; i < (valen ? 6 : 4); ++i)
          stages[{b,n}].push_back(resolve(rt, prefix + std::to_string(i), in, x));
      }
    }
    ids.allocate(h, kLimit*4);
    for (auto& buf : hidden) buf.allocate(h, kLimit*kHidden*2);
    cos_mem.allocate(h, kLimit*128*2);
    sin_mem.allocate(h, kLimit*128*2);
    mask.allocate(h, kLimit*kLimit*2);
    const int half = valen ? 32 : 64;
    for (int i = 0; i < half; ++i) {
      const float freq = 1.0 / std::pow(valen ? 1e7 : 1e6, double(i) / half);
      for (int n = 0; n < kLimit; ++n) {
        const int k = n * half * 2 + i;
        cos_table[k] = cos_table[k+half] = bf16(std::cos(n * freq));
        sin_table[k] = sin_table[k+half] = bf16(std::sin(n * freq));
      }
    }
  }
  ~Pipeline() { plan_.sync(handle); }

  void gather() {
    ids.put(input);
    lookup.launch(plan_, rt, {ids.mem}, hidden[0].mem);
    // A graph group reuses both the BMRT workspace and hardware message
    // slots. Retire it before launching another group on the same cores.
    sync();
  }
  void sync() { device(plan_.sync(handle) == BM_SUCCESS, "fused graph sync failed"); }
};
}  // namespace

std::vector<Batch> plan_batches(const std::vector<int>& lengths) {
  std::map<int, std::vector<int>> groups;
  for (size_t i = 0; i < lengths.size(); ++i) groups[bucket(lengths[i], 32)].push_back(i);
  std::vector<Batch> result;
  for (const auto& [length, rows] : groups) {
    for (auto it = rows.begin(); it != rows.end();) {
      int n = 1;
      if (length <= 128) n = rows.end()-it >= 8 ? 8 : rows.end()-it >= 4 ? 4 : 1;
      result.push_back({length, {it, it+n}});
      it += n;
    }
  }
  return result;
}

std::vector<uint16_t> pad_visibility(const uint8_t* visible, int n, int length) {
  require(visible && n > 0 && n <= length && length <= kLimit, "invalid attention mask");
  std::vector<uint16_t> out(length * length, kMasked);
  for (int i = 0; i < n; ++i)
    for (int j = 0; j < n; ++j)
      if (visible[i*n+j]) out[i*length+j] = 0;
  for (int i = n; i < length; ++i) out[i*length] = 0;
  return out;
}

int rope_axis(int i) { return i % 3; }

struct FusedEmbed::Impl : Pipeline {
  Key cached{};
  Impl(bm_handle_t h, void* rt, const LaunchPlan& plan) : Pipeline(h, rt, false, plan) {}

  void prepare(int b, int n) {
    if (cached == Key{b,n}) return;
    cached = {};
    std::vector<uint16_t> m(b*n*n, kMasked), co(b*n*128), si(b*n*128);
    for (int i = 0; i < b; ++i) {
      std::copy_n(cos_table.begin(), n*128, co.begin()+i*n*128);
      std::copy_n(sin_table.begin(), n*128, si.begin()+i*n*128);
      for (int r = 0; r < n; ++r)
        std::fill_n(m.begin()+(i*n+r)*n, r+1, 0);
    }
    cos_mem.put(co);
    sin_mem.put(si);
    mask.put(m);
    cached = {b,n};
  }
};

FusedEmbed::FusedEmbed(bm_handle_t h, void* rt) : FusedEmbed(h, rt, LaunchPlan{}) {}
FusedEmbed::FusedEmbed(bm_handle_t h, void* rt, const LaunchPlan& plan) : impl_(new Impl(h, rt, plan)) {}
FusedEmbed::~FusedEmbed() = default;

// Cost-optimal batching for Qwen3-Embedding-0.6B with padded tail packing.
// Measured per-group EVB costs (ms, 4 groups total):
//   n=32:  b1=2.72, b4=4.67, b8=7.18  -> b=2,3,4 use cap=4; b=5..8 use cap=8
//   n=64:  b1=3.36, b4=7.23, b8=11.65 -> b=3,4 use cap=4; b=5..8 use cap=8
//   n=128: b1=4.66, b4=11.79, b8=17.68 -> b=3,4 use cap=4; b=5..8 use cap=8
// Padded slots receive valid token 0 and are isolated by per-row causal masks.
struct PaddedBatch {
  int capacity;
  int length;
  std::vector<int> indices;
};

static std::vector<PaddedBatch> plan_embed_padded(const std::vector<int>& lengths) {
  std::map<int, std::vector<int>> groups;
  for (size_t i = 0; i < lengths.size(); ++i) groups[bucket(lengths[i], 32)].push_back(static_cast<int>(i));
  auto stage_cost = [](int n, int cap) -> double {
    if (n == 32) return cap == 1 ? 2.72 : cap == 4 ? 4.67 : 7.18;
    if (n == 64) return cap == 1 ? 3.36 : cap == 4 ? 7.23 : 11.65;
    if (n == 128) return cap == 1 ? 4.66 : cap == 4 ? 11.79 : 17.68;
    return 100.0;
  };
  std::vector<PaddedBatch> result;
  for (const auto& [length, rows] : groups) {
    if (length > 128) {
      for (int idx : rows) result.push_back({1, length, {idx}});
      continue;
    }
    const int m = static_cast<int>(rows.size());
    std::vector<double> dp(m + 1, 1e18);
    std::vector<int> prev(m + 1, -1), choice(m + 1, 1);
    dp[0] = 0.0;
    for (int i = 0; i < m; ++i) {
      for (int cap : {1, 4, 8}) {
        const int take = std::min(cap, m - i);
        const double cand = dp[i] + stage_cost(length, cap);
        if (cand + 1e-9 < dp[i + take]) {
          dp[i + take] = cand;
          prev[i + take] = i;
          choice[i + take] = cap;
        }
      }
    }
    std::vector<std::pair<int, int>> segs;
    for (int cur = m; cur > 0; cur = prev[cur]) segs.push_back({prev[cur], choice[cur]});
    std::reverse(segs.begin(), segs.end());
    for (auto [start, cap] : segs) {
      const int take = std::min(cap, m - start);
      result.push_back({cap, length, {rows.begin() + start, rows.begin() + start + take}});
    }
  }
  return result;
}

void FusedEmbed::forward(const int32_t* const* tokens, const int* lengths, int count,
                         int dim, float* output) {
  auto& p = *impl_;
  require(tokens && lengths && output && count > 0 && count <= 65536 &&
          dim > 0 && dim <= kHidden, "invalid embedding batch");
  auto plan = plan_embed_padded({lengths, lengths+count});
  for (int i = 0; i < count; ++i) {
    require(tokens[i], "null token row");
    for (int j = 0; j < lengths[i]; ++j)
      require(tokens[i][j] >= 0 && tokens[i][j] < 151669, "token outside embedding vocabulary");
  }
  for (const auto& batch : plan) {
    const int n = batch.length, cap = batch.capacity, valid = static_cast<int>(batch.indices.size());
    p.prepare(cap, n);
    std::fill(p.input.begin(), p.input.end(), 0);
    for (int i = 0; i < valid; ++i) {
      int row = batch.indices[i];
      std::copy_n(tokens[row], lengths[row], p.input.begin()+i*n);
    }
    p.gather();
    int src = 0;
    for (const Graph& g : p.stages.at({cap, n})) {
      g.launch(p.plan_, p.rt, {p.hidden[src].mem, p.cos_mem.mem, p.sin_mem.mem, p.mask.mem},
               p.hidden[src^1].mem);
      p.sync();
      src ^= 1;
    }
    for (int i = 0; i < valid; ++i) {
      int row = batch.indices[i];
      auto last = p.hidden[src].slice((i*n+lengths[row]-1)*kHidden*2, dim*2);
      uint16_t data[kHidden];
      device(bm_memcpy_d2s_partial(p.handle, data, last, dim*2) == BM_SUCCESS,
             "last-token read failed");
      for (int k = 0; k < dim; ++k) output[row*dim+k] = bf16_to_f32(data[k]);
    }
  }
}

namespace {
struct Valen : Pipeline {
  Buffer conv, rec, tri, lower, blocks, eye;
  Buffer pixels, positions, indices, weights, padding;
  std::map<int, Graph> vision;

  Valen(bm_handle_t h, void* runtime, const LaunchPlan& plan) : Pipeline(h, runtime, true, plan) {
    for (int n : {256, 512, 1024, 1536, 2304}) {
      vision.emplace(n, resolve(rt, "vit", {{BM_FLOAT32, {n, 1536}}, {BM_INT32, {n, 2}},
                                            {BM_INT32, {n, 4}}, {BM_FLOAT32, {n, 4, 1}},
                                            {BM_FLOAT32, {1, 1, n, n}}},
                                {BM_BFLOAT16, {n/4, kHidden}}));
    }
    // Read-only initial state, including all tail rows, is defined even if
    // this allocation reuses a page filled with NaNs by a previous process.
    auto init = [h](Buffer& buf, const auto& data) {
      buf.allocate(h, data.size() * sizeof(data[0]));
      buf.put(data);
    };
    init(conv, std::vector<uint16_t>(4*6144));
    init(rec, std::vector<uint16_t>(16*128*128));
    std::vector<uint16_t> upper(1024), schur(4096);
    std::vector<float> l(1024), identity(1024);
    for (int r = 0; r < 32; ++r) {
      identity[r*32+r] = 1;
      for (int c = 0; c <= r; ++c) {
        l[r*32+c] = 1;
        upper[c*32+r] = bf16(1);
        for (int s = 0; s < 4; ++s)
          if (((r >> s) & 1) && (c >> s) == (r >> s)-1)
            schur[s*1024+r*32+c] = bf16(1);
      }
    }
    init(tri, upper);
    init(blocks, schur);
    if (valen_mask_dt == BM_BFLOAT16) {
      std::vector<uint16_t> l16(1024), id16(1024);
      for (int i = 0; i < 1024; ++i) {
        l16[i] = bf16(l[i]);
        id16[i] = bf16(identity[i]);
      }
      init(lower, l16);
      init(eye, id16);
    } else {
      init(lower, l);
      init(eye, identity);
    }
    pixels.allocate(h, 2304 * 1536 * 4);
    positions.allocate(h, 2304 * 2 * 4);
    indices.allocate(h, 2304 * 4 * 4);
    weights.allocate(h, 2304 * 4 * 4);
    padding.allocate(h, 2304 * 2304 * 4);
  }

  void image(const CvFusedImage& im) {
    auto it = vision.lower_bound(im.patches);
    const int n = it->first;
    // Native staging also avoids the SDK's rejection of large non-contiguous
    // user pages. The valid patches alone participate in self-attention.
    auto upload = [n, &im](Buffer& buf, const auto* src, int stride) {
      using T = std::remove_cv_t<std::remove_reference_t<decltype(*src)>>;
      if (im.patches == n) {
        buf.upload(src, n * stride * sizeof(T));
        return;
      }
      std::vector<T> tmp(n * stride);
      std::copy_n(src, im.patches * stride, tmp.begin());
      buf.put(tmp);
    };
    upload(pixels, im.pixels, 1536);
    upload(positions, im.positions, 2);
    upload(indices, im.indices, 4);
    upload(weights, im.weights, 4);
    std::vector<float> pad(n*n);
    if (n != im.patches)
      for (int i = 0; i < n; ++i)
        std::fill(pad.begin()+i*n+im.patches, pad.begin()+(i+1)*n, -10000.0f);
    padding.put(pad);
    it->second.launch(plan_, rt, {pixels.mem, positions.mem, indices.mem, weights.mem, padding.mem},
                      hidden[1].mem);
    sync();
    // Never write the padded ViT output across following text or the next image.
    device(bm_memcpy_d2d_byte(handle, hidden[0].mem, im.offset*kHidden*2,
                              hidden[1].mem, 0, im.patches/4*kHidden*2) == BM_SUCCESS,
           "visual row copy failed");
    sync();
  }

  void decide(const int32_t* tokens, int n, const int32_t* pos, const uint8_t* visible,
              const CvFusedImage* images, int count, uint16_t* rows) {
    const int length = bucket(n, 64);
    require(tokens && pos && visible && rows && count >= 0 && count <= n &&
            (!count || images), "invalid decision inputs");
    int end = 0;
    for (int i = 0; i < count; ++i) {
      const auto& im = images[i];
      require(im.patches > 0 && im.patches <= 2304 && im.patches%4 == 0 &&
              im.offset >= end && im.offset <= n-im.patches/4 &&
              im.pixels && im.positions && im.indices && im.weights, "invalid image span");
      end = im.offset + im.patches/4;
      for (int j = im.offset; j < end; ++j)
        require(tokens[j] == 248056, "image does not cover image pad rows");
      for (int j = 0; j < im.patches*4; ++j)
        require(im.indices[j] >= 0 && im.indices[j] < 2304, "invalid vision index");
      for (int j = 0; j < im.patches*2; ++j)
        require(im.positions[j] >= 0 && im.positions[j] < 2304, "invalid vision position");
    }
    std::fill(input.begin(), input.end(), 0);
    std::vector<uint16_t> co(length*64), si(length*64);
    for (int i = 0; i < n; ++i) {
      require(tokens[i] >= 0 && tokens[i] < 248320, "invalid decision token");
      input[i] = tokens[i];
      for (int j = 0; j < 32; ++j) {
        const int position = pos[rope_axis(j)*n+i];
        require(position >= 0 && position < kLimit, "invalid M-RoPE position");
        co[i*64+j] = co[i*64+j+32] = cos_table[position*64+j];
        si[i*64+j] = si[i*64+j+32] = sin_table[position*64+j];
      }
    }
    cos_mem.put(co);
    sin_mem.put(si);
    mask.put(pad_visibility(visible, n, length));
    gather();
    for (int i = 0; i < count; ++i) image(images[i]);
    int src = 0;
    for (const Graph& g : stages.at({1,length})) {
      g.launch(plan_, rt, {hidden[src].mem, conv.mem, rec.mem, cos_mem.mem, sin_mem.mem,
                    mask.mem, tri.mem, lower.mem, blocks.mem, eye.mem}, hidden[src^1].mem);
      sync();
      src ^= 1;
    }
    device(bm_memcpy_d2s_partial(handle, rows, hidden[src].mem, n*kHidden*2) == BM_SUCCESS,
           "decision read failed");
  }
};

struct Session {
  LaunchPlan plan_;
  bm_handle_t h = nullptr;
  void* rt = nullptr;
  bool fault = false;
  std::unique_ptr<FusedEmbed> embed;
  std::unique_ptr<Valen> valen;
  ~Session() {
    if (h) plan_.sync(h);
    embed.reset();
    valen.reset();
    if (rt) {
      try { bmrt_destroy(rt); }
      catch (...) { std::fprintf(stderr, "fused BMRT teardown failed\n"); }
    }
  }
};

void set_message(const char** error, const char* msg) {
  if (!error) return;
  thread_local char buffer[512];
  std::snprintf(buffer, sizeof(buffer), "%s", msg);
  *error = buffer;
}

template<class Fn>
int invoke(void* handle, const char** error, Fn fn) {
  auto* session = static_cast<Session*>(handle);
  try {
    require(session && !session->fault, "invalid or faulted fused session");
    fn(*session);
    return 0;
  } catch (const std::invalid_argument& ex) {
    set_message(error, ex.what());
    return -1;
  } catch (const std::exception& ex) {
    set_message(error, ex.what());
  } catch (...) {
    set_message(error, "unknown fused inference failure");
  }
  if (session) session->fault = true;
  return -1;
}
}  // namespace
}  // namespace cv84x6::aux

extern "C" void* cv_fused_open_with_cores(const char* path, int dev_id, int valen, const char** error,
                                          const int* ids, int count, int declared) {
  using namespace cv84x6::aux;
  try {
    require(path && *path, "missing model path");
    auto session = std::make_unique<Session>();
    session->h = cv84x6::open_device(dev_id, session->plan_, {ids, count, declared});
    device(session->h, "cannot open device with requested fused core_list");
    session->rt = bmrt_create(session->h);
    device(session->rt, "cannot create BMRT");
    bmrt_set_flags(session->rt, BM_RUNTIME_SHARE_MEM);
    device(bmrt_load_bmodel(session->rt, path), "cannot load fused model");
    device(session->plan_.inspect(session->rt), "inconsistent fused core count");
    if (valen) session->valen = std::make_unique<Valen>(session->h, session->rt, session->plan_);
    else session->embed = std::make_unique<FusedEmbed>(session->h, session->rt, session->plan_);
    return session.release();
  } catch (const std::exception& ex) {
    set_message(error, ex.what());
  } catch (...) {
    set_message(error, "fused load failed");
  }
  return nullptr;
}

extern "C" void* cv_fused_open(const char* path, int dev_id, int valen, const char** error) {
  return cv_fused_open_with_cores(path, dev_id, valen, error, nullptr, 0, 0);
}

extern "C" void cv_fused_close(void* handle) {
  delete static_cast<cv84x6::aux::Session*>(handle);
}

extern "C" int cv_fused_fault(void* handle) {
  return !handle || static_cast<cv84x6::aux::Session*>(handle)->fault;
}

extern "C" int cv_fused_embed(void* handle, const int32_t* const* ids, const int* lengths,
                               int count, int dim, float* output, const char** error) {
  using namespace cv84x6::aux;
  return invoke(handle, error, [&](Session& session) {
    require(session.embed != nullptr, "expected embedding model");
    session.embed->forward(ids, lengths, count, dim, output);
  });
}

extern "C" int cv_fused_decide(void* handle, const int32_t* ids, int n, const int32_t* pos,
                                const uint8_t* visible, const CvFusedImage* images, int count,
                                uint16_t* rows, const char** error) {
  using namespace cv84x6::aux;
  return invoke(handle, error, [&](Session& session) {
    require(session.valen != nullptr, "expected Valen model");
    session.valen->decide(ids, n, pos, visible, images, count, rows);
  });
}

extern "C" void cv_valen_gelu_f32(float* dst, const float* src, int n) {
  if (!dst || !src || n <= 0) return;
  constexpr double kInvSqrt2 = 0.707106781186547524400844362104849039;
  for (int i = 0; i < n; ++i) {
    const double x = static_cast<double>(src[i]);
    dst[i] = static_cast<float>(0.5 * x * (1.0 + std::erf(x * kInvSqrt2)));
  }
}
