// The fake libbmrt/libbmlib themselves. See fake_bm.h for what each knob means.
//
// Launches are queued: the graph's output is written by "execute()" only when a
// sync happens, exactly like the real non-blocking bmrt_launch_tensor_ex. That
// is what makes the deferred-sync optimisation testable -- if the engine read
// an output before syncing, it would read stale bytes and the value-based
// assertions below would fail.

#include "fake_bm.h"

#include <cstring>
#include <stdexcept>

namespace {

// What the fake graphs compute. Left trivial on purpose: the point is to give
// every stage a distinguishable value that a missing sync would corrupt.
inline int32_t fake_token(unsigned long long output_addr) {
  // Deterministic "argmax": derived from where the graph wrote, so a token id
  // is stable across runs of the same build.
  return static_cast<int32_t>((output_addr >> 8) % 30000);
}

inline int32_t read_u32(const void* p) {
  int32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

// f16 <-> f32 for the single-graph echo. Deliberately the naive form: this fake
// is only ever fed values that are exact in f16 (see the test), so a rounding
// difference cannot masquerade as an engine bug.
inline float f16_to_f32_bits(uint16_t h) {
  const uint32_t sign = (h >> 15) & 1u;
  const uint32_t exp = (h >> 10) & 0x1fu;
  const uint32_t mant = h & 0x3ffu;
  uint32_t f;
  if (exp == 0) {
    f = sign << 31;
  } else if (exp == 31) {
    f = (sign << 31) | 0x7f800000u | (mant << 13);
  } else {
    f = (sign << 31) | ((exp + 127 - 15) << 23) | (mant << 13);
  }
  float out;
  std::memcpy(&out, &f, sizeof(out));
  return out;
}

inline uint16_t f32_to_f16_bits(float v) {
  uint32_t f;
  std::memcpy(&f, &v, sizeof(f));
  const uint32_t sign = (f >> 16) & 0x8000u;
  const uint32_t exp = (f >> 23) & 0xffu;
  const uint32_t mant = f & 0x7fffffu;
  if (exp == 0xffu) return static_cast<uint16_t>(sign | 0x7c00u);
  const int32_t e = static_cast<int32_t>(exp) - 127 + 15;
  if (e >= 0x1f) return static_cast<uint16_t>(sign | 0x7c00u);
  if (e <= 0) return static_cast<uint16_t>(sign);
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(e) << 10) | (mant >> 13));
}

}  // namespace

// ---- bmlib ----------------------------------------------------------------
extern "C" {

bm_status_t bm_dev_request(bm_handle_t* handle, int devid) {
  (void)devid;
  static int dummy = 0;
  *handle = reinterpret_cast<bm_handle_t>(&dummy);
  return BM_SUCCESS;
}

void bm_dev_free(bm_handle_t) { ++fake_bm::device_releases; }

bm_status_t bm_malloc_device_byte_heap_mask(bm_handle_t handle, bm_device_mem_t* pmem,
                                            int heap_id_mask, unsigned int size) {
  (void)handle;
  (void)heap_id_mask;
  if (fake_bm::next_addr + size >= 0x10000000 + fake_bm::kHeapBytes) return BM_ERR_NOMEM;
  pmem->u.device.device_addr = fake_bm::alloc_addr(size);
  pmem->size = size;
  fake_bm::active_allocs[pmem->u.device.device_addr] = size;
  if (fake_bm::poison_alloc_u16 != 0 && size > 0) {
    auto* p = static_cast<unsigned char*>(fake_bm::host_ptr(pmem->u.device.device_addr));
    if (p) {
      const unsigned char lo = static_cast<unsigned char>(fake_bm::poison_alloc_u16 & 0xFFu);
      const unsigned char hi = static_cast<unsigned char>((fake_bm::poison_alloc_u16 >> 8) & 0xFFu);
      for (unsigned int i = 0; i + 1 < size; i += 2) {
        p[i] = lo;
        p[i + 1] = hi;
      }
      if (size & 1u) p[size - 1] = lo;
    }
  }
  return BM_SUCCESS;
}

bm_status_t bm_malloc_device_byte(bm_handle_t handle, bm_device_mem_t* pmem, unsigned int size) {
  return bm_malloc_device_byte_heap_mask(handle, pmem, 7, size);
}

void bm_free_device(bm_handle_t handle, bm_device_mem_t mem) {
  (void)handle;
  if (fake_bm::active_mmaps.count(mem.u.device.device_addr)) {
    fake_bm::free_while_mapped_errors++;
  }
  fake_bm::active_allocs.erase(mem.u.device.device_addr);
}

static bm_status_t fake_mmap_impl(bm_device_mem_t* dmem, unsigned long long* vmem, bool cached) {
  if (!dmem || !vmem) return BM_ERR_PARAM;
  if (fake_bm::fail_next_mmap) {
    fake_bm::fail_next_mmap = false;
    return BM_ERR_FAILURE;
  }
  if ((dmem->u.device.device_addr & 0xFFFull) != 0 || (dmem->size & 0xFFFu) != 0) {
    fake_bm::unaligned_mmap_errors++;
    return BM_ERR_PARAM;
  }
  void* p = fake_bm::host_ptr(dmem->u.device.device_addr);
  if (!p) return BM_ERR_PARAM;
  if (cached) fake_bm::mmap_cached_calls++;
  else fake_bm::mmap_nocache_calls++;
  fake_bm::active_mmaps[dmem->u.device.device_addr] = dmem->size;
  fake_bm::vaddr_to_dev[p] = dmem->u.device.device_addr;
  *vmem = reinterpret_cast<unsigned long long>(p);
  return BM_SUCCESS;
}

bm_status_t bm_mem_mmap_device_mem(bm_handle_t handle, bm_device_mem_t* dmem, unsigned long long* vmem) {
  (void)handle;
  return fake_mmap_impl(dmem, vmem, true);
}

bm_status_t bm_mem_mmap_device_mem_no_cache(bm_handle_t handle, bm_device_mem_t* dmem, unsigned long long* vmem) {
  (void)handle;
  return fake_mmap_impl(dmem, vmem, false);
}

bm_status_t bm_mem_unmap_device_mem(bm_handle_t handle, void* vmem, int size) {
  (void)handle;
  (void)size;
  auto it = fake_bm::vaddr_to_dev.find(vmem);
  if (it == fake_bm::vaddr_to_dev.end()) return BM_ERR_PARAM;
  fake_bm::active_mmaps.erase(it->second);
  fake_bm::vaddr_to_dev.erase(it);
  fake_bm::unmap_calls++;
  return BM_SUCCESS;
}

bm_status_t bm_mem_flush_partial_device_mem(bm_handle_t handle, bm_device_mem_t* dmem,
                                            unsigned int offset, unsigned int size) {
  (void)handle;
  if (!dmem || offset + size > dmem->size) return BM_ERR_PARAM;
  fake_bm::flush_partial_calls.fetch_add(1, std::memory_order_relaxed);
  return BM_SUCCESS;
}

bm_status_t bm_mem_invalidate_partial_device_mem(bm_handle_t handle, bm_device_mem_t* dmem,
                                                 unsigned int offset, unsigned int size) {
  (void)handle;
  if (!dmem || offset + size > dmem->size) return BM_ERR_PARAM;
  fake_bm::invalidate_partial_calls.fetch_add(1, std::memory_order_relaxed);
  return BM_SUCCESS;
}

bm_device_mem_t bm_mem_from_device(unsigned long long device_addr, unsigned int len) {
  bm_device_mem_t m{};
  m.u.device.device_addr = device_addr;
  m.size = len;
  return m;
}

unsigned long long bm_mem_get_device_addr(struct bm_mem_desc mem) {
  return mem.u.device.device_addr;
}

unsigned int bm_mem_get_device_size(struct bm_mem_desc mem) { return mem.size; }

bm_status_t bm_memset_device_ext(bm_handle_t handle, void* value, int mode,
                                 bm_device_mem_t mem) {
  (void)handle;
  (void)mode;
  if (fake_bm::fail_memset) {
    fake_bm::fail_memset = false;
    return BM_ERR_FAILURE;
  }
  if (fake_bm::fail_memset_after == 0) {
    fake_bm::fail_memset_after = -1;
    return BM_ERR_FAILURE;
  }
  if (fake_bm::fail_memset_after > 0) fake_bm::fail_memset_after--;
  fake_bm::memsets.push_back(
      {mem.u.device.device_addr, static_cast<unsigned int>(mem.size)});
  auto* p = static_cast<unsigned char*>(fake_bm::host_ptr(mem.u.device.device_addr));
  if (!p) return BM_ERR_PARAM;
  std::vector<unsigned char> filled(mem.size, *static_cast<unsigned char*>(value));
  if (!fake_bm::device_write(mem.u.device.device_addr, filled.data(), filled.size()))
    return BM_ERR_PARAM;
  return BM_SUCCESS;
}

bm_status_t bm_memcpy_s2d_partial(bm_handle_t handle, bm_device_mem_t dst, void* src,
                                  unsigned int size) {
  (void)handle;
  fake_bm::s2d_partial_calls++;
  auto* p = static_cast<unsigned char*>(fake_bm::host_ptr(dst.u.device.device_addr));
  if (!p || size > dst.size) return BM_ERR_PARAM;
  std::memcpy(p, src, size);
  return BM_SUCCESS;
}

// The whole-buffer copies. The engines mostly use the _partial forms (they copy
// n tokens into a SEQLEN buffer), but the generic network runner copies one
// tensor at a time, so these must exist and mean the same thing over the
// memory's full size.
bm_status_t bm_memcpy_s2d(bm_handle_t handle, bm_device_mem_t dst, void* src) {
  return bm_memcpy_s2d_partial(handle, dst, src, dst.size);
}

bm_status_t bm_memcpy_d2s(bm_handle_t handle, void* dst, bm_device_mem_t src) {
  (void)handle;
  if (!fake_bm::host_ptr(src.u.device.device_addr)) return BM_ERR_PARAM;
  // Returns whether the read had to fall back to pre-write bytes; the read
  // itself still produces the committed contents, as the hardware would.
  fake_bm::committed_read(src.u.device.device_addr,
                          static_cast<unsigned char*>(dst), src.size);
  return BM_SUCCESS;
}

bm_status_t bm_memcpy_d2s_partial(bm_handle_t handle, void* dst, bm_device_mem_t src,
                                  unsigned int size) {
  (void)handle;
  fake_bm::d2s_partial_calls++;
  if (!fake_bm::host_ptr(src.u.device.device_addr) || size > src.size) return BM_ERR_PARAM;
  fake_bm::committed_read(src.u.device.device_addr,
                          static_cast<unsigned char*>(dst), size);
  return BM_SUCCESS;
}

bm_status_t bm_memcpy_d2d_byte(bm_handle_t handle, bm_device_mem_t dst,
                               size_t dst_offset, bm_device_mem_t src,
                               size_t src_offset, size_t size) {
  (void)handle;
  if (fake_bm::fail_d2d) {
    fake_bm::fail_d2d = false;
    return BM_ERR_FAILURE;
  }
  fake_bm::d2d_counts[{src.u.device.device_addr + src_offset,
                       dst.u.device.device_addr + dst_offset}]++;
  fake_bm::d2d_ops.push_back(fake_bm::D2dOp{
      src.u.device.device_addr + src_offset,
      dst.u.device.device_addr + dst_offset,
      size});
  auto* d = static_cast<unsigned char*>(fake_bm::host_ptr(dst.u.device.device_addr));
  if (!d || !fake_bm::host_ptr(src.u.device.device_addr)) return BM_ERR_PARAM;
  // The copy kernel READS its source as a device consumer would: with writes
  // deferred (the field-SDK behaviour, see fake_bm.h), a source whose earlier
  // copy has not been synced still yields its pre-write bytes. That is the
  // whole defect -- a chained copy reads a buffer nobody has filled yet.
  std::vector<unsigned char> staged(size);
  fake_bm::committed_read(src.u.device.device_addr + src_offset, staged.data(), size);
  if (!fake_bm::device_write(dst.u.device.device_addr + dst_offset, staged.data(), size))
    return BM_ERR_PARAM;
  return BM_SUCCESS;
}

bm_status_t bm_set_core_affinity(bm_handle_t, int start, int size) {
  fake_bm::affinity.emplace_back(start, size);
  return fake_bm::reject_affinity ? BM_ERR_FAILURE : BM_SUCCESS;
}

bm_status_t bm_thread_sync_from_core(bm_handle_t handle, int core) {
  fake_bm::sync_cores.push_back(core);
  return bm_thread_sync(handle);
}

bool bmrt_launch_tensor_multi_cores(void* rt, const char* name, const bm_tensor_t in[], int ni,
                                    bm_tensor_t out[], int no, bool user_mem, bool user_stmode,
                                    const int* ids, int count) {
  fake_bm::core_lists.emplace_back(ids, ids + count);
  return bmrt_launch_tensor_ex(rt, name, in, ni, out, no, user_mem, user_stmode);
}

bm_status_t bm_thread_sync(bm_handle_t handle) {
  (void)handle;
  fake_bm::syncs++;
  fake_bm::pending = 0;
  // Everything launched or submitted so far retires at this boundary. This is
  // the only point at which a deferred device write becomes visible.
  fake_bm::commit_pending();
  fake_bm::sync_points.push_back(fake_bm::launches.size());
  if (fake_bm::fail_sync) {
    fake_bm::fail_sync = false;
    return BM_ERR_TIMEOUT;
  }
  return BM_SUCCESS;
}

// ---- bmrt -----------------------------------------------------------------
struct FakeRuntime {
  int unused;
};

void* bmrt_create(bm_handle_t bm_handle) {
  (void)bm_handle;
  static FakeRuntime rt;
  return &rt;
}

// Non-null stand-in for the borrowed device handle of a live runtime.
void* bmrt_get_bm_handle(void* p_bmrt) { return p_bmrt; }

void bmrt_destroy(void* p_bmrt) {
  (void)p_bmrt;
  fake_bm::bmrt_destroys++;
  // The board's behaviour: libbmrt's compute pool resizes down as nets are
  // destroyed, that resize is a free + malloc, and on the 84x6 the malloc fails
  // and BMRT_ASSERT throws. Reproduced here on request so a host test can check
  // that the engine's destructor does not let it escape.
  if (fake_bm::bmrt_destroy_throws) {
    throw std::runtime_error("BMRuntime internal error.");
  }
}

void bmrt_set_flags(void* p_bmrt, uint32_t flags) {
  (void)p_bmrt;
  (void)flags;
}

bool bmrt_load_bmodel(void* p_bmrt, const char* bmodel_path) {
  (void)p_bmrt;
  (void)bmodel_path;
  return !fake_bm::nets.empty();
}

int bmrt_get_network_number(void* p_bmrt) {
  (void)p_bmrt;
  return static_cast<int>(fake_bm::nets.size());
}

const char* bmrt_get_network_name(void* p_bmrt, int index) {
  (void)p_bmrt;
  if (index < 0 || static_cast<size_t>(index) >= fake_bm::nets.size()) return nullptr;
  return fake_bm::nets[static_cast<size_t>(index)]->name.c_str();
}

bool bmrt_launch_data(void* p_bmrt, const char* net_name, void* const input_datas[],
                      const bm_shape_t input_shapes[], int input_num, void* output_datas[],
                      bm_shape_t output_shapes[], int output_num, bool user_cpu_mem) {
  (void)p_bmrt; (void)input_datas; (void)input_shapes; (void)input_num;
  (void)output_datas; (void)output_shapes; (void)output_num; (void)user_cpu_mem;
  fake_bm::Launch l;
  l.net = net_name ? net_name : "";
  fake_bm::launches.push_back(l);
  return true;
}

bool bmrt_launch_data_multi_cores(void* rt, const char* name, void* const in[],
                                  const bm_shape_t si[], int ni, void* out[],
                                  bm_shape_t so[], int no, bool user_mem,
                                  const int* ids, int count) {
  fake_bm::core_lists.emplace_back(ids, ids + count);
  return bmrt_launch_data(rt, name, in, si, ni, out, so, no, user_mem);
}

void bmrt_get_network_names(void* p_bmrt, const char*** network_names) {
  (void)p_bmrt;
  // The engine frees this array, so hand out a malloc'd, NULL-terminated copy.
  auto** names = static_cast<const char**>(
      std::malloc(sizeof(const char*) * (fake_bm::nets.size() + 1)));
  for (size_t i = 0; i < fake_bm::nets.size(); i++)
    names[i] = fake_bm::nets[i]->name.c_str();
  names[fake_bm::nets.size()] = nullptr;
  *network_names = names;
}

const bm_net_info_t* bmrt_get_network_info(void* p_bmrt, const char* net_name) {
  (void)p_bmrt;
  for (auto* n : fake_bm::nets)
    if (n->name == net_name) return &n->info;
  ++fake_bm::missing_net_info_queries;
  return nullptr;
}

size_t bmrt_data_type_size(bm_data_type_t dtype) {
  switch (dtype) {
    case BM_FLOAT32:
      return 4;
    case BM_FLOAT16:
    case BM_BFLOAT16:
      return 2;
    case BM_INT32:
      return 4;
    default:
      return 1;
  }
}

void bmrt_tensor_with_device(bm_tensor_t* tensor, bm_device_mem_t device_mem,
                             bm_data_type_t dtype, bm_shape_t shape) {
  tensor->device_mem = device_mem;
  tensor->dtype = dtype;
  tensor->shape = shape;
  tensor->st_mode = BM_STORE_1N;
}

bool bmrt_launch_tensor_ex(void* p_bmrt, const char* net_name,
                           const bm_tensor_t input_tensors[], int input_num,
                           bm_tensor_t output_tensors[], int output_num,
                           bool user_mem, bool user_stmode) {
  (void)p_bmrt;
  (void)output_num;
  (void)user_mem;
  (void)user_stmode;
  if (fake_bm::fail_launch) {
    fake_bm::fail_launch = false;
    return false;
  }
  if (fake_bm::pending > 0) fake_bm::overlap_launches++;
  fake_bm::pending++;

  fake_bm::Launch l;
  l.net = net_name;
  // Capture inputs before outputs are written: the fake allocator may reuse an
  // input address for a later output allocation.
  for (int i = 0; i < input_num; i++) {
    l.in_addrs.push_back(input_tensors[i].device_mem.u.device.device_addr);
    auto* p = static_cast<unsigned char*>(
        fake_bm::host_ptr(input_tensors[i].device_mem.u.device.device_addr));
    // A word-wide int input is a token id (embedding / embedding_cache) or a
    // position triple; record its first element either way.
    l.int_inputs.push_back(input_tensors[i].dtype == BM_INT32 && p
                               ? read_u32(p)
                               : 0);
    std::vector<int> dims;
    for (int d = 0; d < input_tensors[i].shape.num_dims; d++)
      dims.push_back(input_tensors[i].shape.dims[d]);
    l.in_dims.push_back(std::move(dims));
  }
  // The attention mask, for the FA graphs that take one. An FA graph is the
  // one whose input 1 is the int32 position triple -- exactly how the engine
  // tells an FA layer from a linear one (a linear layer's inputs are all
  // bf16 state). A linear layer's 16x16 recurrent state is also a 4-d bf16
  // input at index 2, so the dtype of input 0's neighbour is what separates
  // the two, not the shape.
  const bool fa_graph = input_num >= 2 && input_tensors[1].dtype == BM_INT32;
  const bool q4_pf_fa = (std::strcmp(net_name, "qwen4_pf_fa") == 0 && input_num >= 4);
  if ((fa_graph && input_num > 2) || q4_pf_fa) {
    const bm_tensor_t& mt = q4_pf_fa ? input_tensors[3] : input_tensors[2];
    const bool is_mask_16 =
        mt.dtype == BM_BFLOAT16 || mt.dtype == BM_FLOAT16;
    const bool is_mask_f32 = (q4_pf_fa && mt.dtype == BM_FLOAT32);
    if ((is_mask_16 || is_mask_f32) && mt.shape.num_dims == 4) {
      const void* mp_raw = fake_bm::host_ptr(mt.device_mem.u.device.device_addr);
      if (mp_raw) {
        l.has_mask = true;
        for (int d = 0; d < mt.shape.num_dims; d++) l.mask_dims.push_back(mt.shape.dims[d]);
        long long lanes = 1;
        for (int d = 0; d < mt.shape.num_dims; d++) lanes *= mt.shape.dims[d];
        const int rows = mt.shape.dims[2];
        const int cols = mt.shape.dims[3];
        l.mask_visible.assign(static_cast<size_t>(rows),
                              std::vector<unsigned char>(static_cast<size_t>(cols), 0));
        if (is_mask_16) {
          const auto* mp = static_cast<const uint16_t*>(mp_raw);
          l.mask.assign(mp, mp + lanes);
          for (int r = 0; r < rows; r++)
            for (int c = 0; c < cols; c++)
              l.mask_visible[static_cast<size_t>(r)][static_cast<size_t>(c)] =
                  l.mask[static_cast<size_t>(r) * cols + c] == 0 ? 1 : 0;
        } else {
          const auto* fp = static_cast<const float*>(mp_raw);
          for (int r = 0; r < rows; r++)
            for (int c = 0; c < cols; c++)
              l.mask_visible[static_cast<size_t>(r)][static_cast<size_t>(c)] =
                  fp[static_cast<size_t>(r) * cols + c] == 0.0f ? 1 : 0;
        }
      }
    }
  }
  if (input_num > 0 && input_tensors[0].dtype == BM_INT32) l.first_input = l.int_inputs[0];
  // A token id the embedding table cannot hold. Record it rather than fail: the
  // engine must reject such a prompt before launching anything, and a fixture
  // that fails the launch instead would let a missing check look like a
  // handled error (and would set the engine's fatal `fault`).
  if (fake_bm::vocab > 0 && input_tensors[0].dtype == BM_INT32 &&
      input_tensors[0].device_mem.size == 4) {
    const int32_t id = l.first_input;
    if (id < 0 || id >= fake_bm::vocab) fake_bm::out_of_range_id_launches++;
  }
  // A value keyed on the output address alone would be a constant, and a stale
  // read of a chained copy would then be indistinguishable from a fresh one.
  // `chain_hidden` makes output[0] a verbatim copy of the graph's input[0]
  // instead, so a value planted at the head of the chain only reaches the
  // pooled row when every copy that carried it was ordered.
  if (fake_bm::chain_hidden && input_num > 0 && output_num > 0 &&
      input_tensors[0].dtype == output_tensors[0].dtype) {
    const unsigned int in_size = input_tensors[0].device_mem.size;
    const unsigned int out_size = output_tensors[0].device_mem.size;
    const unsigned int size = std::min(in_size, out_size);
    std::vector<unsigned char> staged(size);
    if (fake_bm::committed_read(input_tensors[0].device_mem.u.device.device_addr,
                                staged.data(), size))
      fake_bm::stale_input_launches++;
    if (!fake_bm::device_write(output_tensors[0].device_mem.u.device.device_addr,
                               staged.data(), size))
      return false;
    fake_bm::launches.push_back(l);
    return true;
  }
  for (int i = 0; i < output_num; i++) {
    l.out_addrs.push_back(output_tensors[i].device_mem.u.device.device_addr);
    l.out_sizes.push_back(output_tensors[i].device_mem.size);
    if (fake_bm::single_graph_echo && input_num > 0) {
      // Echo the input into the output, element for element, in each tensor's
      // own width. A test can then tell "the engine uploaded my array" and
      // "the engine converted the result back" from a single call.
      auto* src = static_cast<const unsigned char*>(
          fake_bm::host_ptr(input_tensors[0].device_mem.u.device.device_addr));
      auto* dst = static_cast<unsigned char*>(
          fake_bm::host_ptr(output_tensors[i].device_mem.u.device.device_addr));
      if (src && dst) {
        const long long in_n = fake_bm::elements_of(input_tensors[0].shape);
        const long long out_n = fake_bm::elements_of(output_tensors[i].shape);
        if (in_n > 0 && out_n > 0) {
          for (long long k = 0; k < out_n; k++) {
            float v = input_tensors[0].dtype == BM_FLOAT16
                          ? f16_to_f32_bits(
                                reinterpret_cast<const uint16_t*>(src)[k % in_n])
                          : reinterpret_cast<const float*>(src)[k % in_n];
            if (output_tensors[i].dtype == BM_FLOAT16) {
              reinterpret_cast<uint16_t*>(dst)[k] = f32_to_f16_bits(v);
            } else {
              reinterpret_cast<float*>(dst)[k] = v;
            }
          }
        }
      }
      fake_bm::launches.push_back(l);
      continue;
    }
    // Pretend the graph ran: write a value that depends on the launch order, so
    // an output read before the sync yields a different number. The write is a
    // device write, so it obeys the same retirement rule as a copy kernel. Only
    // the first word is written -- fixtures seed the pooled row further in, and
    // a whole-buffer clear here would erase that seed rather than model a graph.
    if (output_tensors[i].device_mem.size >= sizeof(int32_t)) {
      const int32_t v = fake_token(output_tensors[i].device_mem.u.device.device_addr) +
                        static_cast<int32_t>(fake_bm::launches.size());
      std::vector<unsigned char> staged(sizeof(v));
      std::memcpy(staged.data(), &v, sizeof(v));
      if (!fake_bm::device_write(output_tensors[i].device_mem.u.device.device_addr,
                                 staged.data(), staged.size()))
        return false;
    }
  }
  if (fake_bm::on_launch) {
    fake_bm::on_launch(net_name, input_tensors, input_num, output_tensors, output_num);
  }
  fake_bm::launches.push_back(l);
  return true;
}

const bm_coeff_info_t* bmrt_get_coeff_info(void* p_bmrt, const char* net_name,
                                           int stage, int* coeff_num) {
  (void)p_bmrt;
  (void)stage;
  if (!net_name || !coeff_num) return nullptr;
  auto it = fake_bm::coeff_infos.find(net_name);
  if (it == fake_bm::coeff_infos.end() || it->second.empty()) {
    *coeff_num = 0;
    return nullptr;
  }
  *coeff_num = static_cast<int>(it->second.size());
  return it->second.data();
}

}  // extern "C"
