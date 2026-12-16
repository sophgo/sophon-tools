// Static retrieval graphs share an IO_TAG contract. BMRT's stage addresses
// are placeholders in this mode. Supply independent, fully initialized I/O.
#pragma once

#include "cv84x6_launch.h"

#include "aux_common.h"

#include <algorithm>
#include <cmath>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <cstring>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace cv84x6::retrieval {

inline void require(bool ok, const char* why) {
  if (!ok) throw std::invalid_argument(why);
}

inline void device(bool ok, const char* why) {
  if (!ok) throw std::runtime_error(why);
}

struct Table {
  const int vocab, width;
  const size_t bytes;
  const uint16_t* data;
  Table(const std::string& model, int v, int h)
      : vocab(v), width(h), bytes(size_t(v)*h*2) {
    const auto path = model.substr(0, model.find_last_of('/') + 1) + "tokens.bf16";
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) throw std::runtime_error("cannot open tokens.bf16 beside bmodel");
    struct stat info{};
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || size_t(info.st_size) != bytes) {
      close(fd);
      throw std::runtime_error("incorrect tokens.bf16 size or file type");
    }
    void* ptr = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) throw std::runtime_error("cannot map tokens.bf16");
    madvise(ptr, bytes, MADV_RANDOM);
    data = static_cast<const uint16_t*>(ptr);
  }
  Table(const Table&) = delete;
  Table& operator=(const Table&) = delete;
  ~Table() { munmap(const_cast<uint16_t*>(data), bytes); }

  void lookup(const int32_t* ids, int n, int length, uint16_t* dst) const {
    require(ids && dst && n > 0 && n <= length, "invalid token row");
    for (int i = 0; i < n; ++i) {
      require(ids[i] >= 0 && ids[i] < vocab, "invalid retrieval token id");
      std::copy_n(data + size_t(ids[i])*width, width, dst + i*width);
    }
    std::fill(dst+n*width, dst+length*width, 0);
  }
};

struct Tensor {
  bm_data_type_t type;
  std::vector<int> dims;
  bool matches(bm_data_type_t dt, const bm_shape_t& shape) const {
    return dt == type && shape.num_dims == int(dims.size()) &&
           std::equal(dims.begin(), dims.end(), shape.dims);
  }
};

struct Graph {
  const bm_net_info_t* net;
  int stage;

  void launch_async(const LaunchPlan& plan_, void* rt, std::initializer_list<bm_device_mem_t> inputs,
                    bm_device_mem_t output) const {
    const auto& st = net->stages[stage];
    bm_tensor_t in[10]{}, out{};
    require(int(inputs.size()) == net->input_num && inputs.size() <= 10, "bad graph arity");
    for (int i = 0; i < net->input_num; ++i)
      bmrt_tensor_with_device(&in[i], inputs.begin()[i], net->input_dtypes[i], st.input_shapes[i]);
    bmrt_tensor_with_device(&out, output, net->output_dtypes[0], st.output_shapes[0]);
    device(plan_.launch(rt, net->name, in, net->input_num, &out, 1, true, false),
           "retrieval graph launch failed");
  }

  void run(const LaunchPlan& plan_, bm_handle_t h, void* rt, std::initializer_list<bm_device_mem_t> inputs,
           bm_device_mem_t output) const {
    launch_async(plan_, rt, inputs, output);
    device(plan_.sync(h) == BM_SUCCESS, "retrieval graph sync failed");
  }
};

inline Graph resolve(void* rt, const std::string& name, const std::vector<Tensor>& inputs,
                     const Tensor& output) {
  const auto* net = bmrt_get_network_info(rt, name.c_str());
  if (net && !net->is_dynamic && net->addr_mode == ADDR_MODE_IO_TAG &&
      net->input_num == int(inputs.size()) && net->output_num == 1) {
    for (int s = 0; s < net->stage_num; ++s) {
      const auto& st = net->stages[s];
      if (!output.matches(net->output_dtypes[0], st.output_shapes[0])) continue;
      int i = 0;
      while (i < net->input_num && inputs[i].matches(net->input_dtypes[i], st.input_shapes[i])) ++i;
      if (i == net->input_num) return {net, s};
    }
  }
  throw std::runtime_error("missing or invalid static retrieval stage: " + name);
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
           "retrieval I/O allocation failed");
    h = handle;
  }

  template<class T> void put(const std::vector<T>& data) {
    size_t bytes = data.size() * sizeof(T);
    require(bytes && bytes <= bm_mem_get_device_size(mem), "invalid input size");
    device(bm_memcpy_s2d_partial(h, mem, const_cast<T*>(data.data()), bytes) == BM_SUCCESS,
           "retrieval upload failed");
  }

  template<class T> void init(bm_handle_t handle, const std::vector<T>& data) {
    allocate(handle, data.size()*sizeof(T));
    put(data);
  }
};

inline uint16_t rounded(float x) {
  uint32_t u;
  std::memcpy(&u, &x, sizeof(u));
  return (u + 0x7fff + ((u >> 16) & 1)) >> 16;
}

inline uint16_t encode16(float x, bm_data_type_t type) {
  if (type == BM_FLOAT16) return aux::float_to_fp16(x);
  require(type == BM_BFLOAT16, "invalid retrieval activation type");
  return rounded(x);
}

inline int bucket(int n, int first, int limit) {
  require(n > 0 && n <= limit, "retrieval sequence length out of range");
  while (first < n) first *= 2;
  return first;
}

struct Inputs {
  Table table;
  Buffer hidden[2], cosine, sine, mask;
  const int rotary;
  const bm_data_type_t type;
  std::vector<uint16_t> cos_table, sin_table;
  int cached_n = 0, cached_batch = 0;

  Inputs(bm_handle_t h, const std::string& model, int vocab, int width, int limit, int dim, double theta,
         bm_data_type_t dtype = BM_BFLOAT16)
      : table(model, vocab, width), rotary(dim), type(dtype), cos_table(limit*dim), sin_table(limit*dim) {
    for (auto& buf : hidden) buf.allocate(h, limit*width*2);
    cosine.allocate(h, limit*dim*2);
    sine.allocate(h, limit*dim*2);
    mask.allocate(h, limit*limit*2);
    for (int j = 0; j < dim/2; ++j) {
      float freq = 1.0 / std::pow(theta, 2.0*j/dim);
      for (int i = 0; i < limit; ++i) {
        int k = i*dim+j;
        cos_table[k] = cos_table[k+dim/2] = encode16(std::cos(i*freq), type);
        sin_table[k] = sin_table[k+dim/2] = encode16(std::sin(i*freq), type);
      }
    }
  }

  // Right padding is already invisible under the causal mask. For images
  // the M-RoPE indices differ per request, including at the same length.
  void prepare(int b, int n, const int32_t* positions = nullptr) {
    bool changed = b != cached_batch || n != cached_n;
    if (changed) {
      std::vector<uint16_t> vis(b*n*n, encode16(-10000.f, type));
      for (int i = 0; i < b*n; ++i) std::fill_n(vis.begin()+i*n, i%n+1, 0);
      mask.put(vis);
      cached_batch = b;
      cached_n = n;
    }
    if (!changed && !positions) return;
    std::vector<uint16_t> co(b*n*rotary), si(b*n*rotary);
    for (int i = 0; i < b*n; ++i) {
      for (int j = 0; j < rotary; ++j) {
        int pos = positions ? positions[(j%(rotary/2)%3)*n+i] : i%n;
        require(pos >= 0 && pos < n, "invalid M-RoPE index");
        co[i*rotary+j] = cos_table[pos*rotary+j];
        si[i*rotary+j] = sin_table[pos*rotary+j];
      }
    }
    cosine.put(co);
    sine.put(si);
  }
};

struct Batch {
  int length;
  std::vector<int> rows;
  std::vector<int32_t> last(const int* sizes) const {
    std::vector<int32_t> result;
    for (int i = 0; i < int(rows.size()); ++i) result.push_back(i*length+sizes[rows[i]]-1);
    return result;
  }
};

inline std::vector<Batch> plan(const int* lengths, int count) {
  require(lengths && count > 0 && count <= 256, "invalid rerank count");
  std::map<int, std::vector<int>> buckets;
  for (int i = 0; i < count; ++i) buckets[bucket(lengths[i], 128, 4096)].push_back(i);
  std::vector<Batch> result;
  for (const auto& [n, rows] : buckets) {
    for (auto it = rows.begin(); it != rows.end();) {
      int b = n > 512 ? 1 : rows.end()-it >= 8 ? 8 : rows.end()-it >= 4 ? 4 : 1;
      result.push_back({n, {it, it+b}});
      it += b;
    }
  }
  return result;
}

struct PaddedBatch {
  int capacity;
  int length;
  std::vector<int> rows;
  std::vector<int32_t> last(const int* sizes) const {
    std::vector<int32_t> result(capacity, 0);
    for (int i = 0; i < int(rows.size()); ++i) result[i] = i*length + sizes[rows[i]] - 1;
    for (int i = int(rows.size()); i < capacity; ++i) result[i] = i*length;
    return result;
  }
};

// Cost-optimal DP batch planner for Qwen3-Reranker-0.6B with padded tail packing.
// Measured EVB per-group costs (ms, 4 groups total):
//   n=128: b1=4.68, b4=11.83, b8=17.68 -> b=3->4, b=5..8->8
//   n=256: b1=7.41, b4=19.01, b8=37.52 -> b=3->4, b=5..7->4+... (b8 ~= 2*b4)
//   n=512: b1=13.08, b4=40.15, b8=97.70 -> NEVER pick b8 (2*b4=80.3 < 97.7)!
inline std::vector<PaddedBatch> plan_padded(const int* lengths, int count) {
  require(lengths && count > 0 && count <= 256, "invalid rerank count");
  std::map<int, std::vector<int>> buckets;
  for (int i = 0; i < count; ++i) buckets[bucket(lengths[i], 128, 4096)].push_back(i);
  auto stage_cost = [](int n, int cap) -> double {
    if (n == 128) return cap == 1 ? 4.68 : cap == 4 ? 11.83 : 17.68;
    if (n == 256) return cap == 1 ? 7.41 : cap == 4 ? 19.01 : 37.52;
    if (n == 512) return cap == 1 ? 13.08 : cap == 4 ? 40.15 : 97.70;
    return 1000.0;
  };
  std::vector<PaddedBatch> result;
  for (const auto& [n, rows] : buckets) {
    if (n > 512) {
      for (int idx : rows) result.push_back({1, n, {idx}});
      continue;
    }
    const int m = static_cast<int>(rows.size());
    std::vector<double> dp(m + 1, 1e18);
    std::vector<int> prev(m + 1, -1), choice(m + 1, 1);
    dp[0] = 0.0;
    for (int i = 0; i < m; ++i) {
      for (int cap : {1, 4, 8}) {
        const int take = std::min(cap, m - i);
        const double cand = dp[i] + stage_cost(n, cap);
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
      result.push_back({cap, n, {rows.begin() + start, rows.begin() + start + take}});
    }
  }
  return result;
}

inline float margin(uint16_t no, uint16_t yes) {
  float result = aux::bf16_to_f32(yes) - aux::bf16_to_f32(no);
  device(std::isfinite(result), "non-finite rerank logits");
  return result;
}

}  // namespace cv84x6::retrieval
