// Native CV84X6 FireRedASR2-AED engine (multi-bucket static 4-core Conformer
// Encoder + one-shot Cross-KV + fused static 4-core Transformer Decoder + ION
// mmap zero-copy I/O).

#include "firered_asr2_engine.h"

#include "aux_common.h"
#include "bmlib_runtime.h"
#include "bmruntime_interface.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <numeric>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cv84x6 {

namespace {

constexpr size_t kPageSize = 4096u;
constexpr size_t kCacheLine = 64u;
constexpr int kConvSubsamplingContextMinus1 = 6;  // Conv2dSubsampling.context - 1
constexpr float kMaskNegValue = -10000.0f;
constexpr int kMaxBeamSize = 8;

inline size_t align_4k(size_t n) {
  return (n == 0) ? kPageSize : ((n + kPageSize - 1u) & ~(kPageSize - 1u));
}

inline size_t align_down_64(size_t n) {
  return n & ~(kCacheLine - 1u);
}

inline size_t align_up_64(size_t n) {
  return (n + kCacheLine - 1u) & ~(kCacheLine - 1u);
}

inline void cpu_dsb_sy() {
#if defined(__aarch64__)
  asm volatile("dsb sy" ::: "memory");
#else
  std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

inline double now_ms() {
  using clk = std::chrono::steady_clock;
  return std::chrono::duration<double, std::milli>(clk::now().time_since_epoch()).count();
}

inline uint16_t f32_to_bf16_rne(float v) {
  uint32_t u = 0;
  std::memcpy(&u, &v, sizeof(u));
  if ((u & 0x7F800000u) == 0x7F800000u && (u & 0x007FFFFFu) != 0) {
    return static_cast<uint16_t>((u >> 16) | 0x0040u);  // quiet NaN
  }
  const uint32_t lsb = (u >> 16) & 1u;
  u += 0x7FFFu + lsb;
  return static_cast<uint16_t>(u >> 16);
}

inline size_t dtype_bytes(bm_data_type_t dt) {
  switch (dt) {
    case BM_FLOAT32:
    case BM_INT32:
    case BM_UINT32:
      return 4u;
    case BM_FLOAT16:
    case BM_BFLOAT16:
    case BM_INT16:
    case BM_UINT16:
      return 2u;
    case BM_INT8:
    case BM_UINT8:
      return 1u;
    default:
      return 4u;
  }
}

inline void convert_from_f32(const float* src, void* dst, size_t count, bm_data_type_t dt) {
  if (dt == BM_FLOAT32) {
    std::memcpy(dst, src, count * sizeof(float));
  } else if (dt == BM_BFLOAT16) {
    auto* out = static_cast<uint16_t*>(dst);
    for (size_t i = 0; i < count; ++i) out[i] = f32_to_bf16_rne(src[i]);
  } else if (dt == BM_FLOAT16) {
    auto* out = static_cast<uint16_t*>(dst);
    for (size_t i = 0; i < count; ++i) out[i] = aux::float_to_fp16(src[i]);
  }
}

inline void fill_scalar_as_dtype(float val, void* dst, size_t count, bm_data_type_t dt) {
  if (dt == BM_FLOAT32) {
    auto* out = static_cast<float*>(dst);
    std::fill(out, out + count, val);
  } else if (dt == BM_BFLOAT16) {
    const uint16_t raw = f32_to_bf16_rne(val);
    auto* out = static_cast<uint16_t*>(dst);
    std::fill(out, out + count, raw);
  } else if (dt == BM_FLOAT16) {
    const uint16_t raw = aux::float_to_fp16(val);
    auto* out = static_cast<uint16_t*>(dst);
    std::fill(out, out + count, raw);
  }
}

inline void convert_to_f32(const void* src, float* dst, size_t count, bm_data_type_t dt) {
  if (dt == BM_FLOAT32) {
    std::memcpy(dst, src, count * sizeof(float));
  } else if (dt == BM_BFLOAT16) {
    const auto* in = static_cast<const uint16_t*>(src);
    for (size_t i = 0; i < count; ++i) dst[i] = aux::bf16_to_f32(in[i]);
  } else if (dt == BM_FLOAT16) {
    const auto* in = static_cast<const uint16_t*>(src);
    for (size_t i = 0; i < count; ++i) dst[i] = aux::fp16_to_f32(in[i]);
  }
}

inline bm_device_mem_t view_mem(const bm_device_mem_t& base, size_t offset, size_t size) {
  return bm_mem_from_device(base.u.device.device_addr + offset,
                            static_cast<unsigned int>(size));
}

inline bm_tensor_t make_tensor(const bm_device_mem_t& mem, bm_data_type_t dt,
                               const bm_shape_t& shape) {
  bm_tensor_t t{};
  bmrt_tensor_with_device(&t, mem, dt, shape);
  t.st_mode = BM_STORE_1N;
  return t;
}

inline long long shape_elements(const bm_shape_t& s) {
  if (s.num_dims <= 0) return 0;
  long long n = 1;
  for (int i = 0; i < s.num_dims; ++i) n *= s.dims[i];
  return n;
}

// Process-lifetime bm_handle_t cache per dev_id (matches qwen4_fast_engine.cpp):
// libbmrt's MemoryManager::Instance(bm_handle_t) permanently caches the first
// handle passed to bmrt_create() via std::call_once; keeping the handle alive
// avoids UAF on repeated load/destroy cycles within the same process.
bm_handle_t acquire_shared_bm_handle(int dev_id) {
  static std::mutex mu;
  static std::unordered_map<int, bm_handle_t> handles;
  std::lock_guard<std::mutex> lk(mu);
  auto it = handles.find(dev_id);
  if (it != handles.end() && it->second != nullptr) return it->second;
  bm_handle_t h = nullptr;
  if (bm_dev_request(&h, dev_id) != BM_SUCCESS || !h) return nullptr;
  handles[dev_id] = h;
  return h;
}

struct DevBuf {
  bm_device_mem_t mem{};
  void* vaddr = nullptr;
  size_t req_bytes = 0;
  size_t alloc_bytes = 0;
  bool cached = false;
  bool mapped = false;
  bool allocated = false;
};

struct StageInfo {
  int t_in = 0;
  int t_enc = 0;
  int pos_len = 0;  // 2 * t_enc - 1
};

}  // namespace

struct FireRedAsr2Engine::Impl {
  bm_handle_t dev = nullptr;
  void* bmrt = nullptr;
  std::mutex mu;
  std::string last_error;
  bool is_loaded = false;
  bool hw_fault = false;

  // Discovered networks
  std::vector<const bm_net_info_t*> net_encoders;  // ["encoder"] or ["encoder_0", "encoder_1", ...]
  const bm_net_info_t* net_cross_kv = nullptr;
  const bm_net_info_t* net_decoder = nullptr;

  // Model geometry derived from bm_net_info_t
  int feat_dim = 0;
  int d_model = 0;
  int num_dec_layers = 0;
  int num_heads = 0;
  int head_dim = 0;
  int max_dec_len = 0;
  int vocab_size = 0;
  bool has_logits = false;
  bool use_ion_mmap = false;

  // Decoder output slot indices (supports both 4-output [argmax,logits,k,v] and 3-output [argmax,k,v])
  int dec_out_argmax = 0;
  int dec_out_logits = -1;
  int dec_out_new_k = 2;
  int dec_out_new_v = 3;

  // Tensor dtypes
  bm_data_type_t enc_feat_dt = BM_BFLOAT16;
  bm_data_type_t enc_pos_dt = BM_BFLOAT16;
  bm_data_type_t enc_mask_dt = BM_BFLOAT16;
  bm_data_type_t enc_out_dt = BM_BFLOAT16;
  bm_data_type_t kv_dt = BM_BFLOAT16;
  bm_data_type_t dec_pos_dt = BM_BFLOAT16;
  bm_data_type_t dec_mask_dt = BM_BFLOAT16;
  bm_data_type_t dec_logits_dt = BM_FLOAT32;

  std::vector<StageInfo> stages;
  std::vector<int> bucket_t_in;
  std::vector<int> bucket_t_enc;

  // Owned ION buffers (unmapped before freed in release())
  std::vector<DevBuf*> owned_bufs;

  // Precomputed per-stage Encoder relative positional encodings in ION
  std::vector<DevBuf> enc_pos_bufs;

  // Reusable request ION buffers sized to the largest bucket
  DevBuf enc_feat_buf;
  DevBuf enc_pad_mask_buf;
  DevBuf enc_attn_bias_buf;  // reused directly as decoder cross_mask!
  DevBuf enc_out_buf[2];     // ping-pong for multi-segment encoder
  DevBuf cross_k_buf;
  DevBuf cross_v_buf;

  DevBuf dec_tok_buf;
  DevBuf dec_pos_buf;
  DevBuf dec_self_mask_buf;
  DevBuf dec_past_k_buf;
  DevBuf dec_past_v_buf;
  DevBuf dec_argmax_buf;
  DevBuf dec_logits_buf;
  DevBuf dec_new_k_buf;
  DevBuf dec_new_v_buf;

  // Host precomputed decoder positional encoding table [max_dec_len, d_model] in dec_pos_dt
  std::vector<uint8_t> dec_pe_table;
  size_t dec_pe_row_bytes = 0;

  // Scratch host buffers (only used when !mapped fallback or beam_size > 1)
  std::vector<uint8_t> host_feat_scratch;
  std::vector<uint8_t> host_pad_scratch;
  std::vector<uint8_t> host_bias_scratch;
  std::vector<uint8_t> host_self_mask_scratch;
  std::vector<uint8_t> host_past_k_shadow;
  std::vector<uint8_t> host_past_v_shadow;
  std::vector<uint8_t> host_new_k_scratch;
  std::vector<uint8_t> host_new_v_scratch;
  std::vector<uint8_t> host_logits_raw;
  std::vector<float> host_logits_f32;
  std::vector<float> host_log_probs;

  FireRedAsr2Timings last_tm{};

  bool fail(const std::string& msg) {
    last_error = msg;
    return false;
  }

  bool alloc_buf(DevBuf& b, size_t req_bytes, bool want_mmap, bool cached) {
    b = DevBuf{};
    const size_t sz = align_4k(req_bytes);
    if (sz == 0 || sz > 0x7FFFF000ull) {
      return fail("ION allocation size out of bounds: " + std::to_string(sz));
    }
    if (bm_malloc_device_byte(dev, &b.mem, static_cast<unsigned int>(sz)) != BM_SUCCESS) {
      return fail("bm_malloc_device_byte failed (" + std::to_string(sz) + " bytes)");
    }
    b.req_bytes = req_bytes;
    b.alloc_bytes = sz;
    b.cached = cached;
    b.allocated = true;
    owned_bufs.push_back(&b);

    if (want_mmap && (b.mem.u.device.device_addr & (kPageSize - 1u)) == 0) {
      unsigned long long va = 0;
      const bm_status_t st = cached ? bm_mem_mmap_device_mem(dev, &b.mem, &va)
                                    : bm_mem_mmap_device_mem_no_cache(dev, &b.mem, &va);
      if (st == BM_SUCCESS && va != 0) {
        b.vaddr = reinterpret_cast<void*>(va);
        b.mapped = true;
      }
    }
    return true;
  }

  bool write_buf(DevBuf& b, const void* src, size_t bytes, size_t offset = 0) {
    if (bytes == 0) return true;
    if (offset + bytes > b.alloc_bytes) return fail("write_buf out of bounds");
    if (b.mapped) {
      std::memcpy(static_cast<uint8_t*>(b.vaddr) + offset, src, bytes);
      if (b.cached) {
        const size_t a0 = align_down_64(offset);
        const size_t a1 = std::min(b.alloc_bytes, align_up_64(offset + bytes));
        if (bm_mem_flush_partial_device_mem(dev, &b.mem, static_cast<unsigned int>(a0),
                                            static_cast<unsigned int>(a1 - a0)) != BM_SUCCESS) {
          return fail("bm_mem_flush_partial_device_mem failed");
        }
      }
      return true;
    }
    bm_device_mem_t sub = view_mem(b.mem, offset, bytes);
    if (bm_memcpy_s2d_partial(dev, sub, const_cast<void*>(src),
                              static_cast<unsigned int>(bytes)) != BM_SUCCESS) {
      return fail("bm_memcpy_s2d_partial failed");
    }
    return true;
  }

  bool invalidate_buf(DevBuf& b, size_t bytes, size_t offset = 0) {
    if (!b.mapped || !b.cached || bytes == 0) return true;
    const size_t a0 = align_down_64(offset);
    const size_t a1 = std::min(b.alloc_bytes, align_up_64(offset + bytes));
    if (bm_mem_invalidate_partial_device_mem(dev, &b.mem, static_cast<unsigned int>(a0),
                                             static_cast<unsigned int>(a1 - a0)) != BM_SUCCESS) {
      return fail("bm_mem_invalidate_partial_device_mem failed");
    }
    return true;
  }

  bool read_buf(DevBuf& b, void* dst, size_t bytes, size_t offset = 0) {
    if (bytes == 0) return true;
    if (offset + bytes > b.alloc_bytes) return fail("read_buf out of bounds");
    if (b.mapped) {
      if (b.cached && !invalidate_buf(b, bytes, offset)) return false;
      std::memcpy(dst, static_cast<const uint8_t*>(b.vaddr) + offset, bytes);
      return true;
    }
    bm_device_mem_t sub = view_mem(b.mem, offset, bytes);
    if (bm_memcpy_d2s_partial(dev, dst, sub, static_cast<unsigned int>(bytes)) != BM_SUCCESS) {
      return fail("bm_memcpy_d2s_partial failed");
    }
    return true;
  }

  bool zero_buf(DevBuf& b) {
    if (!b.allocated) return true;
    if (b.mapped) {
      std::memset(b.vaddr, 0, b.alloc_bytes);
      if (b.cached) {
        if (bm_mem_flush_partial_device_mem(dev, &b.mem, 0u,
                                            static_cast<unsigned int>(b.alloc_bytes)) !=
            BM_SUCCESS) {
          return fail("flush after zero_buf failed");
        }
      } else {
        cpu_dsb_sy();
      }
      return true;
    }
    if (bm_memset_device_ext(dev, &aux::kZero, 1, b.mem) != BM_SUCCESS) {
      return fail("bm_memset_device_ext failed");
    }
    if (bm_thread_sync(dev) != BM_SUCCESS) {
      hw_fault = true;
      return fail("bm_thread_sync failed after zero_buf");
    }
    return true;
  }

  void release() {
    // Unmap all mapped ION buffers strictly before bm_free_device.
    for (auto it = owned_bufs.rbegin(); it != owned_bufs.rend(); ++it) {
      DevBuf* b = *it;
      if (!b) continue;
      if (b->mapped && b->vaddr && dev) {
        bm_mem_unmap_device_mem(dev, b->vaddr, static_cast<int>(b->alloc_bytes));
        b->vaddr = nullptr;
        b->mapped = false;
      }
      if (b->allocated && dev) {
        bm_free_device(dev, b->mem);
        b->allocated = false;
      }
    }
    owned_bufs.clear();
    enc_pos_bufs.clear();

    if (bmrt) {
      try {
        bmrt_destroy(bmrt);
      } catch (const std::exception& ex) {
        std::fprintf(stderr, "[firered_asr2] bmrt_destroy threw (absorbed): %s\n", ex.what());
      }
      bmrt = nullptr;
    }
    dev = nullptr;
    net_encoders.clear();
    net_cross_kv = nullptr;
    net_decoder = nullptr;
    stages.clear();
    bucket_t_in.clear();
    bucket_t_enc.clear();
    dec_pe_table.clear();
    is_loaded = false;
    use_ion_mmap = false;
  }

  bool build_pos_encodings() {
    if (d_model <= 0 || (d_model % 2) != 0) {
      return fail("invalid d_model for positional encoding: " + std::to_string(d_model));
    }
    const int half = d_model / 2;
    std::vector<double> div_term(static_cast<size_t>(half));
    const double log_scale = -std::log(10000.0) / static_cast<double>(d_model);
    for (int k = 0; k < half; ++k) {
      div_term[static_cast<size_t>(k)] = std::exp(static_cast<double>(2 * k) * log_scale);
    }

    // 1. Per-stage Encoder RelPositionalEncoding in ION:
    //    For stage T_enc, length = 2*T_enc - 1, signed position at index i is (T_enc - 1) - i.
    enc_pos_bufs.resize(stages.size());
    const size_t enc_elem_b = dtype_bytes(enc_pos_dt);
    for (size_t s = 0; s < stages.size(); ++s) {
      const int t_enc = stages[s].t_enc;
      const int plen = stages[s].pos_len;
      std::vector<float> pe_f32(static_cast<size_t>(plen) * static_cast<size_t>(d_model));
      for (int i = 0; i < plen; ++i) {
        const double pos = static_cast<double>(t_enc - 1 - i);
        float* row = pe_f32.data() + static_cast<size_t>(i) * static_cast<size_t>(d_model);
        for (int k = 0; k < half; ++k) {
          const double ang = pos * div_term[static_cast<size_t>(k)];
          row[2 * k] = static_cast<float>(std::sin(ang));
          row[2 * k + 1] = static_cast<float>(std::cos(ang));
        }
      }
      const size_t nbytes = static_cast<size_t>(plen) * static_cast<size_t>(d_model) * enc_elem_b;
      if (!alloc_buf(enc_pos_bufs[s], nbytes, /*want_mmap=*/false, /*cached=*/false)) {
        return false;
      }
      std::vector<uint8_t> raw(nbytes);
      convert_from_f32(pe_f32.data(), raw.data(), pe_f32.size(), enc_pos_dt);
      if (!write_buf(enc_pos_bufs[s], raw.data(), nbytes, 0)) return false;
    }

    // 2. Host precomputed Decoder sinusoidal PositionalEncoding table [max_dec_len, d_model]
    dec_pe_row_bytes = static_cast<size_t>(d_model) * dtype_bytes(dec_pos_dt);
    dec_pe_table.resize(static_cast<size_t>(max_dec_len) * dec_pe_row_bytes);
    std::vector<float> row_f32(static_cast<size_t>(d_model));
    for (int pos = 0; pos < max_dec_len; ++pos) {
      for (int k = 0; k < half; ++k) {
        const double ang = static_cast<double>(pos) * div_term[static_cast<size_t>(k)];
        row_f32[static_cast<size_t>(2 * k)] = static_cast<float>(std::sin(ang));
        row_f32[static_cast<size_t>(2 * k + 1)] = static_cast<float>(std::cos(ang));
      }
      convert_from_f32(row_f32.data(),
                       dec_pe_table.data() + static_cast<size_t>(pos) * dec_pe_row_bytes,
                       static_cast<size_t>(d_model), dec_pos_dt);
    }
    return true;
  }

  bool launch_and_sync(const bm_net_info_t* net, const bm_tensor_t* ins, bm_tensor_t* outs) {
    if (!bmrt_launch_tensor_ex(bmrt, net->name, ins, net->input_num, outs, net->output_num,
                               /*user_mem=*/true, /*user_stmode=*/true)) {
      hw_fault = true;
      return fail(std::string("bmrt_launch_tensor_ex failed for ") + net->name);
    }
    if (bm_thread_sync(dev) != BM_SUCCESS) {
      hw_fault = true;
      return fail(std::string("bm_thread_sync failed after ") + net->name);
    }
    return true;
  }

  bool launch_no_sync(const bm_net_info_t* net, const bm_tensor_t* ins, bm_tensor_t* outs) {
    if (!bmrt_launch_tensor_ex(bmrt, net->name, ins, net->input_num, outs, net->output_num,
                               /*user_mem=*/true, /*user_stmode=*/true)) {
      hw_fault = true;
      return fail(std::string("bmrt_launch_tensor_ex failed for ") + net->name);
    }
    return true;
  }

  bool sync_dev(const char* where) {
    if (bm_thread_sync(dev) != BM_SUCCESS) {
      hw_fault = true;
      return fail(std::string("bm_thread_sync failed at ") + where);
    }
    return true;
  }

  bool run_decoder_step(int stage_idx, int32_t token_id, int step, bool need_logits,
                        int32_t* out_argmax) {
    const bm_stage_info_t& st = net_decoder->stages[stage_idx];
    const size_t mask_elem_b = dtype_bytes(dec_mask_dt);
    const size_t kv_elem_b = dtype_bytes(kv_dt);
    const size_t pos_b = dec_pe_row_bytes;
    const size_t self_mask_b = static_cast<size_t>(max_dec_len + 1) * mask_elem_b;
    const size_t cross_mask_b = static_cast<size_t>(stages[stage_idx].t_enc) * mask_elem_b;
    const size_t past_kv_b = static_cast<size_t>(num_dec_layers) * static_cast<size_t>(num_heads) *
                             static_cast<size_t>(max_dec_len) * static_cast<size_t>(head_dim) *
                             kv_elem_b;
    const size_t cross_kv_b = static_cast<size_t>(num_dec_layers) * static_cast<size_t>(num_heads) *
                              static_cast<size_t>(stages[stage_idx].t_enc) *
                              static_cast<size_t>(head_dim) * kv_elem_b;
    const size_t new_kv_b = static_cast<size_t>(num_dec_layers) * static_cast<size_t>(num_heads) *
                            static_cast<size_t>(head_dim) * kv_elem_b;

    // 1. Write token_id (4 B) and dec_pos_emb (d_model * 2 B)
    if (!write_buf(dec_tok_buf, &token_id, sizeof(int32_t), 0)) return false;
    if (!write_buf(dec_pos_buf, dec_pe_table.data() + static_cast<size_t>(step) * pos_b, pos_b, 0))
      return false;

    // 2. Ensure WC writes are globally visible to TPU before launch
    if (use_ion_mmap) cpu_dsb_sy();

    bm_tensor_t ins[8]{};
    ins[0] = make_tensor(view_mem(dec_tok_buf.mem, 0, sizeof(int32_t)),
                         net_decoder->input_dtypes[0], st.input_shapes[0]);
    ins[1] = make_tensor(view_mem(dec_pos_buf.mem, 0, pos_b), net_decoder->input_dtypes[1],
                         st.input_shapes[1]);
    ins[2] = make_tensor(view_mem(dec_self_mask_buf.mem, 0, self_mask_b),
                         net_decoder->input_dtypes[2], st.input_shapes[2]);
    ins[3] = make_tensor(view_mem(enc_attn_bias_buf.mem, 0, cross_mask_b),
                         net_decoder->input_dtypes[3], st.input_shapes[3]);
    ins[4] = make_tensor(view_mem(dec_past_k_buf.mem, 0, past_kv_b), net_decoder->input_dtypes[4],
                         st.input_shapes[4]);
    ins[5] = make_tensor(view_mem(dec_past_v_buf.mem, 0, past_kv_b), net_decoder->input_dtypes[5],
                         st.input_shapes[5]);
    ins[6] = make_tensor(view_mem(cross_k_buf.mem, 0, cross_kv_b), net_decoder->input_dtypes[6],
                         st.input_shapes[6]);
    ins[7] = make_tensor(view_mem(cross_v_buf.mem, 0, cross_kv_b), net_decoder->input_dtypes[7],
                         st.input_shapes[7]);

    bm_tensor_t outs[4]{};
    outs[dec_out_argmax] = make_tensor(view_mem(dec_argmax_buf.mem, 0, sizeof(int32_t)),
                                       net_decoder->output_dtypes[dec_out_argmax],
                                       st.output_shapes[dec_out_argmax]);
    if (has_logits && dec_out_logits >= 0) {
      const size_t logits_b = static_cast<size_t>(vocab_size) * dtype_bytes(dec_logits_dt);
      outs[dec_out_logits] = make_tensor(view_mem(dec_logits_buf.mem, 0, logits_b),
                                         net_decoder->output_dtypes[dec_out_logits],
                                         st.output_shapes[dec_out_logits]);
    }
    outs[dec_out_new_k] = make_tensor(view_mem(dec_new_k_buf.mem, 0, new_kv_b),
                                      net_decoder->output_dtypes[dec_out_new_k],
                                      st.output_shapes[dec_out_new_k]);
    outs[dec_out_new_v] = make_tensor(view_mem(dec_new_v_buf.mem, 0, new_kv_b),
                                      net_decoder->output_dtypes[dec_out_new_v],
                                      st.output_shapes[dec_out_new_v]);

    if (!launch_and_sync(net_decoder, ins, outs)) return false;

    int32_t tok = 0;
    if (!read_buf(dec_argmax_buf, &tok, sizeof(int32_t), 0)) return false;
    if (out_argmax) *out_argmax = tok;

    if (need_logits) {
      if (!has_logits || dec_out_logits < 0) {
        return fail("beam search requires logits output, but loaded BModel is greedy-only");
      }
      const size_t logits_b = static_cast<size_t>(vocab_size) * dtype_bytes(dec_logits_dt);
      if (dec_logits_dt == BM_FLOAT32) {
        if (!read_buf(dec_logits_buf, host_logits_f32.data(), logits_b, 0)) return false;
      } else {
        if (!read_buf(dec_logits_buf, host_logits_raw.data(), logits_b, 0)) return false;
        convert_to_f32(host_logits_raw.data(), host_logits_f32.data(),
                       static_cast<size_t>(vocab_size), dec_logits_dt);
      }
    }
    return true;
  }

  // Scatter new_k/new_v [L*H, d_k] into past_k/past_v [L*H, max_dec_len, d_k] at slot `step`.
  bool append_new_kv_to_past(int step) {
    const size_t kv_elem_b = dtype_bytes(kv_dt);
    const size_t row_b = static_cast<size_t>(head_dim) * kv_elem_b;
    const size_t total_lh = static_cast<size_t>(num_dec_layers) * static_cast<size_t>(num_heads);
    const size_t new_kv_b = total_lh * row_b;
    const size_t head_stride_b = static_cast<size_t>(max_dec_len) * row_b;
    const size_t step_off_b = static_cast<size_t>(step) * row_b;

    if (dec_new_k_buf.mapped && dec_new_v_buf.mapped && dec_past_k_buf.mapped &&
        dec_past_v_buf.mapped) {
      if (!invalidate_buf(dec_new_k_buf, new_kv_b, 0)) return false;
      if (!invalidate_buf(dec_new_v_buf, new_kv_b, 0)) return false;
      const auto* sk = static_cast<const uint8_t*>(dec_new_k_buf.vaddr);
      const auto* sv = static_cast<const uint8_t*>(dec_new_v_buf.vaddr);
      auto* dk = static_cast<uint8_t*>(dec_past_k_buf.vaddr);
      auto* dv = static_cast<uint8_t*>(dec_past_v_buf.vaddr);
      for (size_t lh = 0; lh < total_lh; ++lh) {
        const size_t dst = lh * head_stride_b + step_off_b;
        const size_t src = lh * row_b;
        std::memcpy(dk + dst, sk + src, row_b);
        std::memcpy(dv + dst, sv + src, row_b);
      }
      return true;
    }

    // Fallback when ION mmap is unavailable
    if (!read_buf(dec_new_k_buf, host_new_k_scratch.data(), new_kv_b, 0)) return false;
    if (!read_buf(dec_new_v_buf, host_new_v_scratch.data(), new_kv_b, 0)) return false;
    for (size_t lh = 0; lh < total_lh; ++lh) {
      const size_t dst = lh * head_stride_b + step_off_b;
      const size_t src = lh * row_b;
      std::memcpy(host_past_k_shadow.data() + dst, host_new_k_scratch.data() + src, row_b);
      std::memcpy(host_past_v_shadow.data() + dst, host_new_v_scratch.data() + src, row_b);
      if (!write_buf(dec_past_k_buf, host_new_k_scratch.data() + src, row_b, dst)) return false;
      if (!write_buf(dec_past_v_buf, host_new_v_scratch.data() + src, row_b, dst)) return false;
    }
    return true;
  }

  bool set_self_mask_for_step(int step) {
    const size_t mask_elem_b = dtype_bytes(dec_mask_dt);
    const size_t total = static_cast<size_t>(max_dec_len + 1);
    if (dec_self_mask_buf.mapped) {
      if (step == 0) {
        fill_scalar_as_dtype(kMaskNegValue, dec_self_mask_buf.vaddr, total, dec_mask_dt);
        fill_scalar_as_dtype(0.0f,
                             static_cast<uint8_t*>(dec_self_mask_buf.vaddr) +
                                 static_cast<size_t>(max_dec_len) * mask_elem_b,
                             1u, dec_mask_dt);
      } else {
        // Unmask slot `step - 1` incrementally (2 bytes!)
        fill_scalar_as_dtype(0.0f,
                             static_cast<uint8_t*>(dec_self_mask_buf.vaddr) +
                                 static_cast<size_t>(step - 1) * mask_elem_b,
                             1u, dec_mask_dt);
      }
      return true;
    }
    if (step == 0) {
      fill_scalar_as_dtype(kMaskNegValue, host_self_mask_scratch.data(), total, dec_mask_dt);
      fill_scalar_as_dtype(0.0f,
                           host_self_mask_scratch.data() +
                               static_cast<size_t>(max_dec_len) * mask_elem_b,
                           1u, dec_mask_dt);
    } else {
      fill_scalar_as_dtype(0.0f,
                           host_self_mask_scratch.data() +
                               static_cast<size_t>(step - 1) * mask_elem_b,
                           1u, dec_mask_dt);
    }
    return write_buf(dec_self_mask_buf, host_self_mask_scratch.data(), total * mask_elem_b, 0);
  }

  bool write_full_self_mask(int past_valid) {
    const size_t mask_elem_b = dtype_bytes(dec_mask_dt);
    const size_t total = static_cast<size_t>(max_dec_len + 1);
    void* dst = dec_self_mask_buf.mapped ? dec_self_mask_buf.vaddr
                                         : static_cast<void*>(host_self_mask_scratch.data());
    fill_scalar_as_dtype(kMaskNegValue, dst, total, dec_mask_dt);
    if (past_valid > 0) {
      fill_scalar_as_dtype(0.0f, dst, static_cast<size_t>(past_valid), dec_mask_dt);
    }
    fill_scalar_as_dtype(0.0f,
                         static_cast<uint8_t*>(dst) +
                             static_cast<size_t>(max_dec_len) * mask_elem_b,
                         1u, dec_mask_dt);
    if (!dec_self_mask_buf.mapped) {
      return write_buf(dec_self_mask_buf, host_self_mask_scratch.data(), total * mask_elem_b, 0);
    }
    return true;
  }

  bool run_greedy_decode(int stage_idx, const FireRedAsr2DecodeOpts& opts, int step_limit,
                         std::vector<int32_t>* out_tokens, int* out_steps) {
    out_tokens->clear();
    int32_t cur_tok = static_cast<int32_t>(opts.sos_id);
    int steps_done = 0;

    for (int step = 0; step < step_limit; ++step) {
      if (!set_self_mask_for_step(step)) return false;
      int32_t next_tok = 0;
      if (!run_decoder_step(stage_idx, cur_tok, step, /*need_logits=*/false, &next_tok)) {
        return false;
      }
      steps_done = step + 1;
      if (next_tok == opts.eos_id) break;
      out_tokens->push_back(next_tok);
      if (step + 1 < step_limit) {
        if (!append_new_kv_to_past(step)) return false;
      }
      cur_tok = next_tok;
    }
    *out_steps = steps_done;
    return true;
  }

  bool run_beam_decode(int stage_idx, const FireRedAsr2DecodeOpts& opts, int step_limit,
                       std::vector<int32_t>* out_tokens, int* out_steps) {
    if (!has_logits || dec_out_logits < 0) {
      return fail("beam_size > 1 requires a BModel with logits output");
    }
    const int B = std::max(1, std::min(kMaxBeamSize, opts.beam_size));
    const float smooth = (opts.softmax_smoothing > 0.0f) ? opts.softmax_smoothing : 1.0f;
    const float eos_pen = (opts.eos_penalty > 0.0f) ? opts.eos_penalty : 1.0f;
    const float len_pen = opts.length_penalty;

    const size_t kv_elem_b = dtype_bytes(kv_dt);
    const size_t total_lh = static_cast<size_t>(num_dec_layers) * static_cast<size_t>(num_heads);
    const size_t row_b = static_cast<size_t>(head_dim) * kv_elem_b;
    const size_t step_kv_b = total_lh * row_b;  // 1 token's K (or V) across all L*H
    const size_t head_stride_b = static_cast<size_t>(max_dec_len) * row_b;

    // Each beam stores its own compact step-major KV history: [step, L*H, d_k]
    struct Beam {
      std::vector<int32_t> yseq;
      float score = 0.0f;
      bool finished = false;
      std::vector<uint8_t> hist_k;
      std::vector<uint8_t> hist_v;
    };

    std::vector<Beam> beams(static_cast<size_t>(B));
    for (int b = 0; b < B; ++b) {
      beams[static_cast<size_t>(b)].yseq.reserve(static_cast<size_t>(step_limit + 1));
      beams[static_cast<size_t>(b)].yseq.push_back(static_cast<int32_t>(opts.sos_id));
      beams[static_cast<size_t>(b)].score = (b == 0) ? 0.0f : -1e10f;
      beams[static_cast<size_t>(b)].finished = false;
    }

    auto compute_log_softmax = [&](const float* logits, float* logp) {
      float mx = -std::numeric_limits<float>::infinity();
      for (int v = 0; v < vocab_size; ++v) {
        const float s = logits[v] / smooth;
        logp[v] = s;
        if (s > mx) mx = s;
      }
      double sum_exp = 0.0;
      for (int v = 0; v < vocab_size; ++v) {
        sum_exp += std::exp(static_cast<double>(logp[v] - mx));
      }
      const float lse = mx + static_cast<float>(std::log(sum_exp));
      for (int v = 0; v < vocab_size; ++v) logp[v] -= lse;
      if (eos_pen != 1.0f && opts.eos_id >= 0 && opts.eos_id < vocab_size) {
        logp[opts.eos_id] *= eos_pen;
      }
    };

    auto load_beam_kv_to_ion = [&](const Beam& bm, int past_len) -> bool {
      if (past_len <= 0) return true;
      if (dec_past_k_buf.mapped && dec_past_v_buf.mapped) {
        auto* dk = static_cast<uint8_t*>(dec_past_k_buf.vaddr);
        auto* dv = static_cast<uint8_t*>(dec_past_v_buf.vaddr);
        for (int t = 0; t < past_len; ++t) {
          const uint8_t* sk = bm.hist_k.data() + static_cast<size_t>(t) * step_kv_b;
          const uint8_t* sv = bm.hist_v.data() + static_cast<size_t>(t) * step_kv_b;
          const size_t t_off = static_cast<size_t>(t) * row_b;
          for (size_t lh = 0; lh < total_lh; ++lh) {
            const size_t dst = lh * head_stride_b + t_off;
            std::memcpy(dk + dst, sk + lh * row_b, row_b);
            std::memcpy(dv + dst, sv + lh * row_b, row_b);
          }
        }
        return true;
      }
      for (int t = 0; t < past_len; ++t) {
        const uint8_t* sk = bm.hist_k.data() + static_cast<size_t>(t) * step_kv_b;
        const uint8_t* sv = bm.hist_v.data() + static_cast<size_t>(t) * step_kv_b;
        const size_t t_off = static_cast<size_t>(t) * row_b;
        for (size_t lh = 0; lh < total_lh; ++lh) {
          const size_t dst = lh * head_stride_b + t_off;
          if (!write_buf(dec_past_k_buf, sk + lh * row_b, row_b, dst)) return false;
          if (!write_buf(dec_past_v_buf, sv + lh * row_b, row_b, dst)) return false;
        }
      }
      return true;
    };

    struct Cand {
      int parent = 0;
      int32_t tok = 0;
      float score = -1e20f;
      bool finished = false;
    };

    std::vector<uint8_t> step_new_k(static_cast<size_t>(B) * step_kv_b);
    std::vector<uint8_t> step_new_v(static_cast<size_t>(B) * step_kv_b);
    int total_launches = 0;

    for (int step = 0; step < step_limit; ++step) {
      if (!write_full_self_mask(step)) return false;
      std::vector<Cand> cands;
      cands.reserve(static_cast<size_t>(B * B));

      const int active_beams = (step == 0) ? 1 : B;
      for (int b = 0; b < active_beams; ++b) {
        const Beam& bm = beams[static_cast<size_t>(b)];
        if (bm.finished) {
          // Finished beam carries over with 0 delta score and EOS token.
          cands.push_back(Cand{b, static_cast<int32_t>(opts.eos_id), bm.score, true});
          continue;
        }
        if (step > 0) {
          if (!load_beam_kv_to_ion(bm, step)) return false;
        }
        const int32_t cur_tok = bm.yseq.back();
        if (!run_decoder_step(stage_idx, cur_tok, step, /*need_logits=*/true, nullptr)) {
          return false;
        }
        ++total_launches;

        // Read this beam's new_k / new_v
        if (!read_buf(dec_new_k_buf, step_new_k.data() + static_cast<size_t>(b) * step_kv_b,
                      step_kv_b, 0)) {
          return false;
        }
        if (!read_buf(dec_new_v_buf, step_new_v.data() + static_cast<size_t>(b) * step_kv_b,
                      step_kv_b, 0)) {
          return false;
        }

        compute_log_softmax(host_logits_f32.data(), host_log_probs.data());

        // Find top-B tokens for this beam
        int top_idx[kMaxBeamSize];
        float top_val[kMaxBeamSize];
        for (int k = 0; k < B; ++k) {
          top_idx[k] = 0;
          top_val[k] = -1e30f;
        }
        for (int v = 0; v < vocab_size; ++v) {
          const float lp = host_log_probs[static_cast<size_t>(v)];
          if (lp > top_val[B - 1]) {
            int pos = B - 1;
            while (pos > 0 && lp > top_val[pos - 1]) {
              top_val[pos] = top_val[pos - 1];
              top_idx[pos] = top_idx[pos - 1];
              --pos;
            }
            top_val[pos] = lp;
            top_idx[pos] = v;
          }
        }
        for (int k = 0; k < B; ++k) {
          cands.push_back(Cand{b, static_cast<int32_t>(top_idx[k]), bm.score + top_val[k],
                               top_idx[k] == opts.eos_id});
        }
      }

      std::partial_sort(
          cands.begin(),
          cands.begin() + std::min<size_t>(static_cast<size_t>(B), cands.size()), cands.end(),
          [](const Cand& a, const Cand& b) { return a.score > b.score; });

      std::vector<Beam> next_beams(static_cast<size_t>(B));
      int n_finished = 0;
      for (int b = 0; b < B; ++b) {
        const Cand& c = cands[static_cast<size_t>(std::min<size_t>(b, cands.size() - 1))];
        const Beam& par = beams[static_cast<size_t>(c.parent)];
        Beam& dst = next_beams[static_cast<size_t>(b)];
        dst.yseq = par.yseq;
        dst.yseq.push_back(c.tok);
        dst.score = c.score;
        dst.finished = c.finished;
        if (dst.finished) ++n_finished;

        // Extend KV history unless already finished before this step or all beams done
        if (step + 1 < step_limit && !par.finished) {
          dst.hist_k.resize(static_cast<size_t>(step + 1) * step_kv_b);
          dst.hist_v.resize(static_cast<size_t>(step + 1) * step_kv_b);
          if (step > 0) {
            std::memcpy(dst.hist_k.data(), par.hist_k.data(),
                        static_cast<size_t>(step) * step_kv_b);
            std::memcpy(dst.hist_v.data(), par.hist_v.data(),
                        static_cast<size_t>(step) * step_kv_b);
          }
          std::memcpy(dst.hist_k.data() + static_cast<size_t>(step) * step_kv_b,
                      step_new_k.data() + static_cast<size_t>(c.parent) * step_kv_b, step_kv_b);
          std::memcpy(dst.hist_v.data() + static_cast<size_t>(step) * step_kv_b,
                      step_new_v.data() + static_cast<size_t>(c.parent) * step_kv_b, step_kv_b);
        } else if (step + 1 < step_limit) {
          dst.hist_k = par.hist_k;
          dst.hist_v = par.hist_v;
        }
      }
      beams.swap(next_beams);
      if (n_finished == B) break;
    }

    // GNMT length penalty selection (matches FireRedASR2S transformer_decoder.py:145-150)
    int best_b = 0;
    float best_score = -1e30f;
    for (int b = 0; b < B; ++b) {
      const Beam& bm = beams[static_cast<size_t>(b)];
      int ys_len = 0;
      for (int32_t tid : bm.yseq) {
        if (tid != opts.eos_id) ++ys_len;
      }
      float s = bm.score;
      if (len_pen > 0.0f) {
        const float penalty = std::pow((5.0f + static_cast<float>(ys_len)) / 6.0f, len_pen);
        s /= penalty;
      }
      if (s > best_score) {
        best_score = s;
        best_b = b;
      }
    }

    out_tokens->clear();
    const Beam& best = beams[static_cast<size_t>(best_b)];
    // Skip leading <sos> at index 0 and stop at first <eos>
    for (size_t i = 1; i < best.yseq.size(); ++i) {
      if (best.yseq[i] == opts.eos_id) break;
      out_tokens->push_back(best.yseq[i]);
    }
    *out_steps = total_launches;
    return true;
  }
};

FireRedAsr2Engine::FireRedAsr2Engine() : impl_(new Impl()) {}
FireRedAsr2Engine::~FireRedAsr2Engine() {
  if (impl_) {
    close();
    delete impl_;
    impl_ = nullptr;
  }
}

void FireRedAsr2Engine::close() {
  if (!impl_) return;
  std::lock_guard<std::mutex> lk(impl_->mu);
  impl_->release();
}

bool FireRedAsr2Engine::load(const std::string& model_path, int dev_id) {
  Impl& e = *impl_;
  std::lock_guard<std::mutex> lk(e.mu);
  e.release();
  e.hw_fault = false;

  if (model_path.empty()) return e.fail("empty model_path");
  e.dev = acquire_shared_bm_handle(dev_id);
  if (!e.dev) return e.fail("bm_dev_request failed on device " + std::to_string(dev_id));

  e.bmrt = bmrt_create(e.dev);
  if (!e.bmrt) {
    e.dev = nullptr;
    return e.fail("bmrt_create failed");
  }
  bmrt_set_flags(e.bmrt, BM_RUNTIME_SHARE_MEM);
  if (!bmrt_load_bmodel(e.bmrt, model_path.c_str())) {
    e.release();
    return e.fail("bmrt_load_bmodel failed: " + model_path);
  }

  // Discover encoder (single "encoder" or segmented "encoder_0", "encoder_1", ...),
  // "cross_kv", and "decoder".
  const bm_net_info_t* single_enc = bmrt_get_network_info(e.bmrt, "encoder");
  if (single_enc) {
    e.net_encoders.push_back(single_enc);
  } else {
    for (int idx = 0; idx < 32; ++idx) {
      const std::string name = "encoder_" + std::to_string(idx);
      const bm_net_info_t* seg = bmrt_get_network_info(e.bmrt, name.c_str());
      if (!seg) break;
      e.net_encoders.push_back(seg);
    }
  }
  e.net_cross_kv = bmrt_get_network_info(e.bmrt, "cross_kv");
  e.net_decoder = bmrt_get_network_info(e.bmrt, "decoder");

  if (e.net_encoders.empty() || !e.net_cross_kv || !e.net_decoder) {
    e.release();
    return e.fail(
        "FireRedASR2 BModel missing required networks (expected encoder[_0..], cross_kv, decoder)");
  }

  // Validate stage counts and geometry across all networks
  const bm_net_info_t* enc0 = e.net_encoders[0];
  const int n_stages = enc0->stage_num;
  if (n_stages <= 0) {
    e.release();
    return e.fail("encoder has 0 stages");
  }
  for (const bm_net_info_t* net : e.net_encoders) {
    if (net->input_num != 4 || net->output_num != 1 || net->stage_num != n_stages) {
      e.release();
      return e.fail(std::string("unexpected encoder IO/stages on ") + net->name);
    }
  }
  if (e.net_cross_kv->input_num != 1 || e.net_cross_kv->output_num != 2 ||
      e.net_cross_kv->stage_num != n_stages) {
    e.release();
    return e.fail("unexpected cross_kv IO/stages (expected 1 in, 2 out, matching stages)");
  }
  if (e.net_decoder->input_num != 8 ||
      (e.net_decoder->output_num != 3 && e.net_decoder->output_num != 4) ||
      e.net_decoder->stage_num != n_stages) {
    e.release();
    return e.fail("unexpected decoder IO/stages (expected 8 in, 3 or 4 out, matching stages)");
  }

  e.enc_feat_dt = enc0->input_dtypes[0];
  e.enc_pos_dt = enc0->input_dtypes[1];
  e.enc_mask_dt = enc0->input_dtypes[2];
  e.enc_out_dt = enc0->output_dtypes[0];
  e.kv_dt = e.net_cross_kv->output_dtypes[0];
  e.dec_pos_dt = e.net_decoder->input_dtypes[1];
  e.dec_mask_dt = e.net_decoder->input_dtypes[2];

  // Validate stage shapes and record bucket dimensions
  const bm_stage_info_t& enc_st0 = enc0->stages[0];
  const bm_stage_info_t& ckv_st0 = e.net_cross_kv->stages[0];
  const bm_stage_info_t& dec_st0 = e.net_decoder->stages[0];

  if (enc_st0.input_shapes[0].num_dims != 3 || enc_st0.output_shapes[0].num_dims != 3 ||
      ckv_st0.output_shapes[0].num_dims != 4 || ckv_st0.output_shapes[1].num_dims != 4 ||
      dec_st0.input_shapes[4].num_dims != 4) {
    e.release();
    return e.fail("unexpected tensor rank in FireRedASR2 BModel");
  }

  e.feat_dim = enc_st0.input_shapes[0].dims[2];
  e.d_model = enc_st0.output_shapes[0].dims[2];
  e.num_dec_layers = ckv_st0.output_shapes[0].dims[0];
  e.num_heads = ckv_st0.output_shapes[0].dims[1];
  e.head_dim = ckv_st0.output_shapes[0].dims[2];
  e.max_dec_len = dec_st0.input_shapes[4].dims[2];

  if (e.net_decoder->output_num == 4) {
    e.dec_out_argmax = 0;
    e.dec_out_logits = 1;
    e.dec_out_new_k = 2;
    e.dec_out_new_v = 3;
    e.has_logits = true;
    e.dec_logits_dt = e.net_decoder->output_dtypes[1];
    e.vocab_size = static_cast<int>(shape_elements(dec_st0.output_shapes[1]));
  } else {
    e.dec_out_argmax = 0;
    e.dec_out_logits = -1;
    e.dec_out_new_k = 1;
    e.dec_out_new_v = 2;
    e.has_logits = false;
    e.vocab_size = 0;
  }

  if (e.feat_dim <= 0 || e.d_model <= 0 || e.num_dec_layers <= 0 || e.num_heads <= 0 ||
      e.head_dim <= 0 || e.max_dec_len <= 0 || e.num_heads * e.head_dim != e.d_model) {
    e.release();
    return e.fail("inconsistent FireRedASR2 BModel dimensions");
  }

  e.stages.resize(static_cast<size_t>(n_stages));
  e.bucket_t_in.resize(static_cast<size_t>(n_stages));
  e.bucket_t_enc.resize(static_cast<size_t>(n_stages));

  int max_t_in = 0;
  int max_t_enc = 0;
  for (int s = 0; s < n_stages; ++s) {
    const int t_in = enc0->stages[s].input_shapes[0].dims[1];
    const int t_enc = enc0->stages[s].output_shapes[0].dims[1];
    const int pos_len = enc0->stages[s].input_shapes[1].dims[1];
    const int ckv_t_enc = e.net_cross_kv->stages[s].output_shapes[0].dims[3];
    const int dec_t_enc = e.net_decoder->stages[s].input_shapes[3].dims[3];
    if (t_in <= kConvSubsamplingContextMinus1 || t_enc <= 0 || pos_len != 2 * t_enc - 1 ||
        ckv_t_enc != t_enc || dec_t_enc != t_enc) {
      e.release();
      return e.fail("stage " + std::to_string(s) + " bucket geometry mismatch");
    }
    e.stages[static_cast<size_t>(s)] = StageInfo{t_in, t_enc, pos_len};
    e.bucket_t_in[static_cast<size_t>(s)] = t_in;
    e.bucket_t_enc[static_cast<size_t>(s)] = t_enc;
    max_t_in = std::max(max_t_in, t_in);
    max_t_enc = std::max(max_t_enc, t_enc);
  }

  // Precompute sinusoidal positional encodings (Encoder in ION, Decoder on host)
  if (!e.build_pos_encodings()) {
    e.release();
    return false;
  }

  // Allocate reusable ION buffers (WC mmap for CPU-written inputs, device-only for
  // internal intermediates, Cached mmap for CPU-read outputs).
  const size_t feat_bytes =
      static_cast<size_t>(max_t_in) * static_cast<size_t>(e.feat_dim) * dtype_bytes(e.enc_feat_dt);
  const size_t enc_mask_bytes = static_cast<size_t>(max_t_enc) * dtype_bytes(e.enc_mask_dt);
  const size_t enc_out_bytes =
      static_cast<size_t>(max_t_enc) * static_cast<size_t>(e.d_model) * dtype_bytes(e.enc_out_dt);
  const size_t kv_elem_b = dtype_bytes(e.kv_dt);
  const size_t cross_kv_bytes = static_cast<size_t>(e.num_dec_layers) *
                                static_cast<size_t>(e.num_heads) * static_cast<size_t>(max_t_enc) *
                                static_cast<size_t>(e.head_dim) * kv_elem_b;
  const size_t past_kv_bytes = static_cast<size_t>(e.num_dec_layers) *
                               static_cast<size_t>(e.num_heads) *
                               static_cast<size_t>(e.max_dec_len) *
                               static_cast<size_t>(e.head_dim) * kv_elem_b;
  const size_t new_kv_bytes = static_cast<size_t>(e.num_dec_layers) *
                              static_cast<size_t>(e.num_heads) * static_cast<size_t>(e.head_dim) *
                              kv_elem_b;
  const size_t self_mask_bytes =
      static_cast<size_t>(e.max_dec_len + 1) * dtype_bytes(e.dec_mask_dt);

  bool ok = true;
  ok &= e.alloc_buf(e.enc_feat_buf, feat_bytes, /*want_mmap=*/true, /*cached=*/false);
  ok &= e.alloc_buf(e.enc_pad_mask_buf, enc_mask_bytes, /*want_mmap=*/true, /*cached=*/false);
  ok &= e.alloc_buf(e.enc_attn_bias_buf, enc_mask_bytes, /*want_mmap=*/true, /*cached=*/false);
  ok &= e.alloc_buf(e.enc_out_buf[0], enc_out_bytes, /*want_mmap=*/false, /*cached=*/false);
  if (e.net_encoders.size() > 1) {
    ok &= e.alloc_buf(e.enc_out_buf[1], enc_out_bytes, /*want_mmap=*/false, /*cached=*/false);
  }
  ok &= e.alloc_buf(e.cross_k_buf, cross_kv_bytes, /*want_mmap=*/false, /*cached=*/false);
  ok &= e.alloc_buf(e.cross_v_buf, cross_kv_bytes, /*want_mmap=*/false, /*cached=*/false);

  ok &= e.alloc_buf(e.dec_tok_buf, sizeof(int32_t), /*want_mmap=*/true, /*cached=*/false);
  ok &= e.alloc_buf(e.dec_pos_buf, e.dec_pe_row_bytes, /*want_mmap=*/true, /*cached=*/false);
  ok &= e.alloc_buf(e.dec_self_mask_buf, self_mask_bytes, /*want_mmap=*/true, /*cached=*/false);
  ok &= e.alloc_buf(e.dec_past_k_buf, past_kv_bytes, /*want_mmap=*/true, /*cached=*/false);
  ok &= e.alloc_buf(e.dec_past_v_buf, past_kv_bytes, /*want_mmap=*/true, /*cached=*/false);
  ok &= e.alloc_buf(e.dec_argmax_buf, sizeof(int32_t), /*want_mmap=*/true, /*cached=*/true);
  ok &= e.alloc_buf(e.dec_new_k_buf, new_kv_bytes, /*want_mmap=*/true, /*cached=*/true);
  ok &= e.alloc_buf(e.dec_new_v_buf, new_kv_bytes, /*want_mmap=*/true, /*cached=*/true);
  if (e.has_logits && e.vocab_size > 0) {
    const size_t logits_b = static_cast<size_t>(e.vocab_size) * dtype_bytes(e.dec_logits_dt);
    ok &= e.alloc_buf(e.dec_logits_buf, logits_b, /*want_mmap=*/true, /*cached=*/true);
    e.host_logits_raw.resize(logits_b);
    e.host_logits_f32.resize(static_cast<size_t>(e.vocab_size));
    e.host_log_probs.resize(static_cast<size_t>(e.vocab_size));
  }
  if (!ok) {
    e.release();
    return false;
  }

  e.use_ion_mmap = e.enc_feat_buf.mapped && e.dec_tok_buf.mapped && e.dec_past_k_buf.mapped &&
                   e.dec_past_v_buf.mapped && e.dec_argmax_buf.mapped && e.dec_new_k_buf.mapped &&
                   e.dec_new_v_buf.mapped;

  // CRITICAL: Zero past_k and past_v ONCE at load so recycled CV84X6 ION pages
  // containing BF16 NaN (0x7FC0) can never produce 0.0 * NaN = NaN in masked softmax!
  if (!e.zero_buf(e.dec_past_k_buf) || !e.zero_buf(e.dec_past_v_buf)) {
    e.release();
    return false;
  }

  // Allocate fallback host scratch buffers only when mmap is unavailable.
  if (!e.enc_feat_buf.mapped) e.host_feat_scratch.resize(feat_bytes);
  if (!e.enc_pad_mask_buf.mapped) e.host_pad_scratch.resize(enc_mask_bytes);
  if (!e.enc_attn_bias_buf.mapped) e.host_bias_scratch.resize(enc_mask_bytes);
  if (!e.dec_self_mask_buf.mapped) e.host_self_mask_scratch.resize(self_mask_bytes);
  if (!e.dec_past_k_buf.mapped) e.host_past_k_shadow.assign(past_kv_bytes, 0);
  if (!e.dec_past_v_buf.mapped) e.host_past_v_shadow.assign(past_kv_bytes, 0);
  if (!e.dec_new_k_buf.mapped) e.host_new_k_scratch.resize(new_kv_bytes);
  if (!e.dec_new_v_buf.mapped) e.host_new_v_scratch.resize(new_kv_bytes);

  e.is_loaded = true;
  e.last_error.clear();
  return true;
}

bool FireRedAsr2Engine::transcribe(const float* feats, int n_frames, int feat_dim,
                                   const FireRedAsr2DecodeOpts& opts,
                                   std::vector<int32_t>* out_tokens) {
  Impl& e = *impl_;
  std::lock_guard<std::mutex> lk(e.mu);

  if (!e.is_loaded) return e.fail("FireRedAsr2Engine is not loaded");
  if (e.hw_fault) return e.fail("NPU fault earlier in this process; reload required");
  if (!feats || !out_tokens) return e.fail("null feats or out_tokens pointer");
  if (n_frames <= 0) return e.fail("n_frames must be positive");
  if (feat_dim != e.feat_dim) {
    return e.fail("feat_dim mismatch: got " + std::to_string(feat_dim) + ", expected " +
                  std::to_string(e.feat_dim));
  }

  const double t_total0 = now_ms();

  // 1. Select smallest bucket with t_in >= n_frames + 6 (Conv2dSubsampling right pad = 6).
  //    Stages may appear in any order, so pick the smallest t_in that fits (or largest overall).
  int stage_idx = -1;
  int best_fit_tin = std::numeric_limits<int>::max();
  int largest_idx = 0;
  for (size_t s = 0; s < e.stages.size(); ++s) {
    if (e.stages[s].t_in > e.stages[static_cast<size_t>(largest_idx)].t_in) {
      largest_idx = static_cast<int>(s);
    }
    if (e.stages[s].t_in >= n_frames + kConvSubsamplingContextMinus1 &&
        e.stages[s].t_in < best_fit_tin) {
      best_fit_tin = e.stages[s].t_in;
      stage_idx = static_cast<int>(s);
    }
  }
  if (stage_idx < 0) stage_idx = largest_idx;

  const StageInfo& st = e.stages[static_cast<size_t>(stage_idx)];
  const int valid_frames = std::min(n_frames, st.t_in - kConvSubsamplingContextMinus1);
  // Matches Conv2dSubsampling: mask = x_mask[:, :, :-2:2][:, :, :-2:2] -> ceil(valid_frames / 4)
  const int enc_valid_len = std::max(1, std::min(st.t_enc, (valid_frames + 3) / 4));

  // 2. Populate Encoder inputs directly in WC-mapped ION (zero-padded to bucket t_in)
  const size_t feat_elem_b = dtype_bytes(e.enc_feat_dt);
  const size_t mask_elem_b = dtype_bytes(e.enc_mask_dt);
  const size_t valid_elems = static_cast<size_t>(valid_frames) * static_cast<size_t>(e.feat_dim);
  const size_t total_elems = static_cast<size_t>(st.t_in) * static_cast<size_t>(e.feat_dim);
  const size_t pad_bytes = (total_elems - valid_elems) * feat_elem_b;

  if (e.enc_feat_buf.mapped) {
    convert_from_f32(feats, e.enc_feat_buf.vaddr, valid_elems, e.enc_feat_dt);
    if (pad_bytes > 0) {
      std::memset(static_cast<uint8_t*>(e.enc_feat_buf.vaddr) + valid_elems * feat_elem_b, 0,
                  pad_bytes);
    }
  } else {
    convert_from_f32(feats, e.host_feat_scratch.data(), valid_elems, e.enc_feat_dt);
    if (pad_bytes > 0) {
      std::memset(e.host_feat_scratch.data() + valid_elems * feat_elem_b, 0, pad_bytes);
    }
    if (!e.write_buf(e.enc_feat_buf, e.host_feat_scratch.data(), total_elems * feat_elem_b, 0))
      return false;
  }

  // pad_mask: 1.0 for [0, enc_valid_len), 0.0 for [enc_valid_len, t_enc)
  {
    void* dst = e.enc_pad_mask_buf.mapped ? e.enc_pad_mask_buf.vaddr
                                          : static_cast<void*>(e.host_pad_scratch.data());
    fill_scalar_as_dtype(1.0f, dst, static_cast<size_t>(enc_valid_len), e.enc_mask_dt);
    if (st.t_enc > enc_valid_len) {
      fill_scalar_as_dtype(0.0f,
                           static_cast<uint8_t*>(dst) +
                               static_cast<size_t>(enc_valid_len) * mask_elem_b,
                           static_cast<size_t>(st.t_enc - enc_valid_len), e.enc_mask_dt);
    }
    if (!e.enc_pad_mask_buf.mapped &&
        !e.write_buf(e.enc_pad_mask_buf, e.host_pad_scratch.data(),
                     static_cast<size_t>(st.t_enc) * mask_elem_b, 0)) {
      return false;
    }
  }

  // attn_bias: 0.0 for [0, enc_valid_len), -10000.0 for [enc_valid_len, t_enc)
  // Reused zero-copy by BOTH Encoder MHSA and Decoder Cross-Attention!
  {
    void* dst = e.enc_attn_bias_buf.mapped ? e.enc_attn_bias_buf.vaddr
                                           : static_cast<void*>(e.host_bias_scratch.data());
    fill_scalar_as_dtype(0.0f, dst, static_cast<size_t>(enc_valid_len), e.enc_mask_dt);
    if (st.t_enc > enc_valid_len) {
      fill_scalar_as_dtype(kMaskNegValue,
                           static_cast<uint8_t*>(dst) +
                               static_cast<size_t>(enc_valid_len) * mask_elem_b,
                           static_cast<size_t>(st.t_enc - enc_valid_len), e.enc_mask_dt);
    }
    if (!e.enc_attn_bias_buf.mapped &&
        !e.write_buf(e.enc_attn_bias_buf, e.host_bias_scratch.data(),
                     static_cast<size_t>(st.t_enc) * mask_elem_b, 0)) {
      return false;
    }
  }

  if (e.enc_feat_buf.mapped || e.enc_pad_mask_buf.mapped || e.enc_attn_bias_buf.mapped) {
    cpu_dsb_sy();
  }

  // 3. Run static 4-core Conformer Encoder (single or chained multi-segment)
  const double t_enc0 = now_ms();
  const size_t pos_bytes =
      static_cast<size_t>(st.pos_len) * static_cast<size_t>(e.d_model) * dtype_bytes(e.enc_pos_dt);
  const size_t mask_bytes = static_cast<size_t>(st.t_enc) * mask_elem_b;
  const size_t enc_out_bytes =
      static_cast<size_t>(st.t_enc) * static_cast<size_t>(e.d_model) * dtype_bytes(e.enc_out_dt);

  int cur_out_slot = 0;
  for (size_t seg = 0; seg < e.net_encoders.size(); ++seg) {
    const bm_net_info_t* net = e.net_encoders[seg];
    const bm_stage_info_t& nst = net->stages[stage_idx];
    const int dst_slot = static_cast<int>(seg & 1u);
    bm_tensor_t ins[4]{};
    if (seg == 0) {
      ins[0] = make_tensor(view_mem(e.enc_feat_buf.mem, 0, total_elems * feat_elem_b),
                           net->input_dtypes[0], nst.input_shapes[0]);
    } else {
      ins[0] = make_tensor(view_mem(e.enc_out_buf[cur_out_slot].mem, 0, enc_out_bytes),
                           net->input_dtypes[0], nst.input_shapes[0]);
    }
    ins[1] = make_tensor(view_mem(e.enc_pos_bufs[static_cast<size_t>(stage_idx)].mem, 0, pos_bytes),
                         net->input_dtypes[1], nst.input_shapes[1]);
    ins[2] = make_tensor(view_mem(e.enc_pad_mask_buf.mem, 0, mask_bytes), net->input_dtypes[2],
                         nst.input_shapes[2]);
    ins[3] = make_tensor(view_mem(e.enc_attn_bias_buf.mem, 0, mask_bytes), net->input_dtypes[3],
                         nst.input_shapes[3]);

    bm_tensor_t outs[1]{};
    outs[0] = make_tensor(view_mem(e.enc_out_buf[dst_slot].mem, 0, enc_out_bytes),
                          net->output_dtypes[0], nst.output_shapes[0]);

    if (!e.launch_no_sync(net, ins, outs)) return false;
    cur_out_slot = dst_slot;
  }
  if (!e.sync_dev("encoder")) return false;
  const double enc_ms = now_ms() - t_enc0;

  // 4. Run one-shot Cross-Attention K/V precomputation (resident in ION for entire decode)
  const double t_ckv0 = now_ms();
  {
    const bm_stage_info_t& cst = e.net_cross_kv->stages[stage_idx];
    const size_t ckv_bytes = static_cast<size_t>(e.num_dec_layers) *
                             static_cast<size_t>(e.num_heads) * static_cast<size_t>(st.t_enc) *
                             static_cast<size_t>(e.head_dim) * dtype_bytes(e.kv_dt);
    bm_tensor_t ins[1]{};
    ins[0] = make_tensor(view_mem(e.enc_out_buf[cur_out_slot].mem, 0, enc_out_bytes),
                         e.net_cross_kv->input_dtypes[0], cst.input_shapes[0]);
    bm_tensor_t outs[2]{};
    outs[0] = make_tensor(view_mem(e.cross_k_buf.mem, 0, ckv_bytes),
                          e.net_cross_kv->output_dtypes[0], cst.output_shapes[0]);
    outs[1] = make_tensor(view_mem(e.cross_v_buf.mem, 0, ckv_bytes),
                          e.net_cross_kv->output_dtypes[1], cst.output_shapes[1]);
    if (!e.launch_and_sync(e.net_cross_kv, ins, outs)) return false;
  }
  const double ckv_ms = now_ms() - t_ckv0;

  // 5. Run autoregressive fused Transformer Decoder
  const double t_dec0 = now_ms();
  const int req_max = (opts.max_dec_len > 0) ? opts.max_dec_len : enc_valid_len;
  const int step_limit = std::max(1, std::min(e.max_dec_len, req_max));
  int dec_steps = 0;

  bool dec_ok = false;
  if (opts.beam_size <= 1) {
    dec_ok = e.run_greedy_decode(stage_idx, opts, step_limit, out_tokens, &dec_steps);
  } else {
    dec_ok = e.run_beam_decode(stage_idx, opts, step_limit, out_tokens, &dec_steps);
  }
  if (!dec_ok) return false;

  const double dec_ms = now_ms() - t_dec0;
  const double total_ms = now_ms() - t_total0;

  e.last_tm = FireRedAsr2Timings{
      stage_idx, st.t_in, st.t_enc, valid_frames, enc_valid_len,
      dec_steps, enc_ms,  ckv_ms,   dec_ms,       total_ms,
  };
  return true;
}

bool FireRedAsr2Engine::loaded() const { return impl_->is_loaded; }
int FireRedAsr2Engine::feat_dim() const { return impl_->feat_dim; }
int FireRedAsr2Engine::d_model() const { return impl_->d_model; }
int FireRedAsr2Engine::num_dec_layers() const { return impl_->num_dec_layers; }
int FireRedAsr2Engine::num_heads() const { return impl_->num_heads; }
int FireRedAsr2Engine::head_dim() const { return impl_->head_dim; }
int FireRedAsr2Engine::max_dec_len() const { return impl_->max_dec_len; }
int FireRedAsr2Engine::vocab_size() const { return impl_->vocab_size; }
bool FireRedAsr2Engine::has_logits() const { return impl_->has_logits; }
bool FireRedAsr2Engine::using_ion_mmap() const { return impl_->use_ion_mmap; }
int FireRedAsr2Engine::num_buckets() const { return static_cast<int>(impl_->stages.size()); }
const std::vector<int>& FireRedAsr2Engine::bucket_t_in() const { return impl_->bucket_t_in; }
const std::vector<int>& FireRedAsr2Engine::bucket_t_enc() const { return impl_->bucket_t_enc; }
FireRedAsr2Timings FireRedAsr2Engine::last_timings() const { return impl_->last_tm; }
std::string FireRedAsr2Engine::last_error() const { return impl_->last_error; }

}  // namespace cv84x6
