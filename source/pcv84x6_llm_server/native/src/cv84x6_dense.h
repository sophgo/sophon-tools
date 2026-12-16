#pragma once

// Dense shifted GDN/FA models share ION ownership, static/dynamic vision,
// masked decode, LM output ABI and the snapshot wire format. The model
// supplies its own batching, KV conversion and speculative state hooks.
#include "cv84x6_device.h"
#include "cv84x6_embed_table.h"
#include "cv84x6_lm_head.h"
#include "qwen35_fast_engine.h"
#include "cv84x6_static_vit.h"
#include "cv84x6_vit_guard.h"

#include <bmruntime_interface.h>
#include <bmlib_runtime.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cv84x6::dense {
using emw8::bf16_to_f32;
using emw8::f32_to_bf16;
using q35::kSnapVersion;
using q35::pick_window;

inline void cpu_wc_barrier() {
#if defined(__aarch64__)
  asm volatile("dsb sy" ::: "memory");
#else
  std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

inline unsigned int align_4k(size_t n) {
  if (n == 0) return 4096u;
  return static_cast<unsigned int>((n + 4095u) & ~size_t(4095u));
}

inline bm_device_mem_t sub_mem(const bm_device_mem_t& base, size_t byte_off, size_t byte_len) {
  return bm_mem_from_device(bm_mem_get_device_addr(base) + byte_off,
                            static_cast<unsigned int>(byte_len));
}

inline size_t dtype_bytes(bm_data_type_t dt) {
  switch (dt) {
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
      return 2;
  }
}

inline bool device_zero(bm_handle_t bm, const bm_device_mem_t& mem) {
  if (mem.size == 0) return true;
  uint32_t zero = 0;
  return bm_memset_device_ext(bm, &zero, 1, mem) == BM_SUCCESS;
}

inline std::string dirname_of(const std::string& path) {
  auto pos = path.find_last_of('/');
  return (pos == std::string::npos) ? "." : path.substr(0, pos);
}

// Page-aligned ION buffer with optional WC (no-cache) or Cached mmap.
template <uint32_t Magic>
inline thread_local std::string last_error;

template <uint32_t Magic>
struct IonBuffer {
  bm_handle_t bm = nullptr;
  bm_device_mem_t mem{};
  size_t logical_bytes = 0;
  void* mapped = nullptr;
  bool cached = false;
  bool allocated = false;

  bool alloc(bm_handle_t handle, size_t bytes, bool do_mmap = false, bool map_cached = false) {
    free();
    bm = handle;
    logical_bytes = bytes;
    const unsigned int alloc_sz = do_mmap ? align_4k(bytes) : static_cast<unsigned int>(std::max<size_t>(bytes, 64));
    if (bm_malloc_device_byte(bm, &mem, alloc_sz) != BM_SUCCESS) {
      last_error<Magic> = "bm_malloc_device_byte failed for " + std::to_string(alloc_sz) + " bytes";
      return false;
    }
    allocated = true;
    if (do_mmap) {
      unsigned long long vaddr = 0;
      bm_status_t st = map_cached ? bm_mem_mmap_device_mem(bm, &mem, &vaddr)
                                  : bm_mem_mmap_device_mem_no_cache(bm, &mem, &vaddr);
      if (st != BM_SUCCESS) {
        bm_free_device(bm, mem);
        allocated = false;
        last_error<Magic> = "bm_mem_mmap_device_mem failed";
        return false;
      }
      mapped = reinterpret_cast<void*>(vaddr);
      cached = map_cached;
    }
    return true;
  }

  void free() {
    if (allocated && bm) {
      if (mapped) {
        bm_mem_unmap_device_mem(bm, mapped, static_cast<int>(mem.size));
        mapped = nullptr;
      }
      bm_free_device(bm, mem);
    }
    allocated = false;
    logical_bytes = 0;
    cached = false;
    bm = nullptr;
    mem = bm_device_mem_t{};
  }

  bm_device_mem_t view(size_t byte_off = 0, size_t byte_len = 0) const {
    const size_t len = (byte_len == 0) ? (logical_bytes - byte_off) : byte_len;
    return sub_mem(mem, byte_off, len);
  }

  ~IonBuffer() { free(); }
  IonBuffer() = default;
  IonBuffer(const IonBuffer&) = delete;
  IonBuffer& operator=(const IonBuffer&) = delete;
  IonBuffer(IonBuffer&& o) noexcept
      : bm(o.bm),
        mem(o.mem),
        logical_bytes(o.logical_bytes),
        mapped(o.mapped),
        cached(o.cached),
        allocated(o.allocated) {
    o.bm = nullptr;
    o.mem = bm_device_mem_t{};
    o.logical_bytes = 0;
    o.mapped = nullptr;
    o.cached = false;
    o.allocated = false;
  }
  IonBuffer& operator=(IonBuffer&& o) noexcept {
    if (this != &o) {
      free();
      bm = o.bm;
      mem = o.mem;
      logical_bytes = o.logical_bytes;
      mapped = o.mapped;
      cached = o.cached;
      allocated = o.allocated;
      o.bm = nullptr;
      o.mem = bm_device_mem_t{};
      o.logical_bytes = 0;
      o.mapped = nullptr;
      o.cached = false;
      o.allocated = false;
    }
    return *this;
  }
};

struct NetRef {
  std::string name;
  const bm_net_info_t* info = nullptr;
};

template <uint32_t Magic>
struct Slot {
  using IonBuf = IonBuffer<Magic>;
  int id = 0;
  int token_len = 0;
  int next_rope_pos = 0;
  int kv_cap = 0;
  int packed_pages = 0;
  int last_next_token = -1;
  bool conv_parity = false;  // flips each decode step between conv_a and conv_b

  std::vector<IonBuf> rec_stage;  // [num_stages] each [3, vh, hd, hd] bf16 (contiguous 3-layer bank)
  std::vector<IonBuf> conv_a;     // [num_stages] each [3, ck, cdim] bf16
  std::vector<IonBuf> conv_b;     // [num_stages] ping-pong target for decode
  std::vector<IonBuf> hk;         // [num_fa_layers] each [1, kv_cap, kvh, ahd] bf16
  std::vector<IonBuf> hv;         // [num_fa_layers] each [1, kv_cap, kvh, ahd] bf16
};

struct SnapHeader {
  uint32_t magic;
  uint32_t version;
  int32_t token_len;
  int32_t next_token;
  int32_t num_stages;
  int32_t num_lin;
  int32_t num_fa;
  int32_t next_rope_pos;
  uint64_t conv_stage_bytes;
  uint64_t rec_layer_bytes;
  uint64_t kv_row_bytes;
};

template <class SessionSlot, uint32_t Magic>
class DenseRuntime {
 public:
  using IonBuf = IonBuffer<Magic>;
  static void set_err(const std::string& msg) { last_error<Magic> = msg; }
  static const char* error() { return last_error<Magic>.c_str(); }

  int net_count() const { return static_cast<int>(net_names_.size()); }
  const char* net_name(int i) const {
    return (i >= 0 && i < static_cast<int>(net_names_.size())) ? net_names_[i].c_str() : nullptr;
  }
  int hidden_size() const { return hidden_size_; }
  int vocab_size() const { return vocab_size_; }
  int capacity() const { return capacity_; }
  bool has_vision() const { return vit_net_.info != nullptr; }
  int vit_max_patches() const { return vit_max_patches_; }
  size_t kv_bytes_per_token() const {
    return static_cast<size_t>(num_fa_) * 2u * kv_row_bytes_;
  }
  size_t linear_state_bytes() const {
    return static_cast<size_t>(num_lin_) * rec_layer_bytes_ +
           static_cast<size_t>(num_stages_) * 2u * conv_stage_bytes_;
  }
  size_t session_state_bytes() const {
    return linear_state_bytes() + static_cast<size_t>(windows_.front()) * kv_bytes_per_token();
  }

  int active_length() const {
    std::lock_guard<std::mutex> lk(mu_);
    return active_slot_ ? active_slot_->token_len : 0;
  }

  bool run_vit(int num_patches, const float* pixels, const int32_t* pos_ids,
               const int32_t* pos_idx, const float* pos_weight, uint16_t* out_bf16) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fault_) {
      set_err("Engine latched in hardware fault state; reload required");
      return false;
    }
    if (!vit_net_.info) {
      set_err("This BModel does not contain a vit network");
      return false;
    }
    if (num_patches <= 0 || num_patches > vit_max_patches_ || (num_patches % 4) != 0) {
      set_err("Invalid vit num_patches=" + std::to_string(num_patches));
      return false;
    }
    if (!pixels || !pos_ids || !pos_idx || !pos_weight || !out_bf16) {
      set_err("Invalid vit pointer argument");
      return false;
    }
    const auto pre_mbox = cv84x6_vit::read_mbox_health();
    if (pre_mbox.available && (pre_mbox.degraded || pre_mbox.crashed_core_mask != 0)) {
      set_err(cv84x6_vit::format_mbox_fault("pre-launch", pre_mbox, pre_mbox));
      fault_ = true;
      return false;
    }
    const int merged = num_patches / 4;
    if (vit_spec_.is_static) {
      int bucket_n = 0;
      const int stage_idx = vit_spec_.select_stage(num_patches, &bucket_n);
      if (stage_idx < 0 || bucket_n <= 0) {
        set_err("No static vit bucket fits num_patches=" + std::to_string(num_patches));
        return false;
      }
      cv84x6_vit::StaticVitPackedHost packed{};
      if (!cv84x6_vit::pack_static_vit_inputs(vit_spec_, bucket_n, num_patches,
                                              pixels, pos_ids, pos_idx, pos_weight, &packed)) {
        set_err("Failed to pack static vit inputs");
        return false;
      }
      const size_t pid_b = packed.pid.size() * sizeof(int32_t);
      const size_t pidx_b = packed.pidx.size() * sizeof(int32_t);
      const size_t bucket_out_elems = static_cast<size_t>(bucket_n / 4) * static_cast<size_t>(vit_spec_.out_hidden);
      const size_t out_elem_b = cv84x6_vit::vit_dtype_bytes(vit_spec_.out_dtype);
      const size_t bucket_out_b = bucket_out_elems * out_elem_b;
      const size_t valid_out_elems = static_cast<size_t>(merged) * static_cast<size_t>(vit_spec_.out_hidden);
      const size_t valid_out_b = valid_out_elems * out_elem_b;

      const bool sentinel_ok = (vit_spec_.out_dtype != BM_BFLOAT16) ||
                               cv84x6_vit::write_vit_out_sentinel(bm_, vit_out_.mem, valid_out_elems);
      if (bm_memcpy_s2d_partial(bm_, vit_in_px_.mem, packed.px_bytes.data(),
                                static_cast<unsigned int>(packed.px_bytes.size())) != BM_SUCCESS ||
          bm_memcpy_s2d_partial(bm_, vit_in_pid_.mem, packed.pid.data(),
                                static_cast<unsigned int>(pid_b)) != BM_SUCCESS ||
          bm_memcpy_s2d_partial(bm_, vit_in_pidx_.mem, packed.pidx.data(),
                                static_cast<unsigned int>(pidx_b)) != BM_SUCCESS ||
          bm_memcpy_s2d_partial(bm_, vit_in_pw_.mem, packed.pw_bytes.data(),
                                static_cast<unsigned int>(packed.pw_bytes.size())) != BM_SUCCESS ||
          bm_memcpy_s2d_partial(bm_, vit_in_mask_.mem, packed.mask_bytes.data(),
                                static_cast<unsigned int>(packed.mask_bytes.size())) != BM_SUCCESS ||
          !sentinel_ok) {
        set_err("static vit s2d copy failed");
        return false;
      }

      bm_tensor_t ins[5]{};
      bm_tensor_t out0{};
      cv84x6_vit::bind_static_vit_tensors(
          vit_net_.info, stage_idx,
          vit_in_px_.mem, packed.px_bytes.size(),
          vit_in_pid_.mem, pid_b,
          vit_in_pidx_.mem, pidx_b,
          vit_in_pw_.mem, packed.pw_bytes.size(),
          vit_in_mask_.mem, packed.mask_bytes.size(),
          vit_out_.mem, bucket_out_b,
          ins, &out0);

      if (plan_.sync(bm_) != BM_SUCCESS) {
        set_err("bm_thread_sync failed before static vit");
        fault_ = true;
        return false;
      }
      if (!plan_.launch(bmrt_, vit_net_.name.c_str(), ins, 5, &out0, 1, true, false)) {
        set_err("bmrt_launch_tensor_ex failed for static vit");
        fault_ = true;
        return false;
      }
      if (plan_.sync(bm_) != BM_SUCCESS) {
        set_err("bm_thread_sync failed after static vit");
        fault_ = true;
        return false;
      }
      const auto post_mbox = cv84x6_vit::read_mbox_health();
      if (post_mbox.available &&
          (post_mbox.degraded || post_mbox.crashed_core_mask != 0 || post_mbox.fails > pre_mbox.fails)) {
        set_err(cv84x6_vit::format_mbox_fault("post-launch", pre_mbox, post_mbox));
        fault_ = true;
        return false;
      }
      std::vector<uint8_t> raw_out(valid_out_b);
      if (bm_memcpy_d2s_partial(bm_, raw_out.data(), vit_out_.mem,
                                static_cast<unsigned int>(valid_out_b)) != BM_SUCCESS) {
        set_err("static vit d2s copy failed");
        fault_ = true;
        return false;
      }
      if (vit_spec_.out_dtype == BM_BFLOAT16 &&
          cv84x6_vit::is_vit_out_sentinel_untouched(
              reinterpret_cast<const uint16_t*>(raw_out.data()), valid_out_elems)) {
        set_err("static vit output sentinel untouched");
        fault_ = true;
        return false;
      }
      if (!cv84x6_vit::crop_static_vit_output(vit_spec_, num_patches, raw_out.data(), out_bf16)) {
        set_err("static vit output crop failed");
        return false;
      }
      return true;
    }

    // Legacy 4-input dynamic ViT fallback (guarded by 4-layer cv84x6_vit_guard.h).
    uint64_t probe_addr = 0;
    if (!cv84x6_vit::probe_c906_mapped_ddr_headroom(bm_, &probe_addr)) {
      char buf[192];
      std::snprintf(buf, sizeof(buf),
                    "vit refused: ION headroom probe 0x%llx crosses C906 map_to_kaddr() ceiling 0x1800000000",
                    static_cast<unsigned long long>(probe_addr));
      set_err(buf);
      return false;
    }
    const size_t px_b = static_cast<size_t>(num_patches) * vit_patch_dim_ * sizeof(float);
    const size_t pid_b = static_cast<size_t>(num_patches) * 2u * sizeof(int32_t);
    const size_t pidx_b = static_cast<size_t>(num_patches) * 4u * sizeof(int32_t);
    const size_t pw_b = static_cast<size_t>(num_patches) * 4u * sizeof(float);
    const size_t out_b = static_cast<size_t>(merged) * hidden_size_ * sizeof(uint16_t);

    // Stage caller buffers in C++ heap memory (CV84X6 bmlib s2d/d2s rejects some Python/ctypes pages).
    std::vector<float> st_px(static_cast<size_t>(num_patches) * vit_patch_dim_);
    std::vector<int32_t> st_pid(static_cast<size_t>(num_patches) * 2u);
    std::vector<int32_t> st_pidx(static_cast<size_t>(num_patches) * 4u);
    std::vector<float> st_pw(static_cast<size_t>(num_patches) * 4u);
    std::memcpy(st_px.data(), pixels, px_b);
    std::memcpy(st_pid.data(), pos_ids, pid_b);
    std::memcpy(st_pidx.data(), pos_idx, pidx_b);
    std::memcpy(st_pw.data(), pos_weight, pw_b);

    if (bm_memcpy_s2d_partial(bm_, vit_in_px_.mem, st_px.data(), static_cast<unsigned int>(px_b)) != BM_SUCCESS ||
        bm_memcpy_s2d_partial(bm_, vit_in_pid_.mem, st_pid.data(), static_cast<unsigned int>(pid_b)) != BM_SUCCESS ||
        bm_memcpy_s2d_partial(bm_, vit_in_pidx_.mem, st_pidx.data(), static_cast<unsigned int>(pidx_b)) != BM_SUCCESS ||
        bm_memcpy_s2d_partial(bm_, vit_in_pw_.mem, st_pw.data(), static_cast<unsigned int>(pw_b)) != BM_SUCCESS ||
        !cv84x6_vit::write_vit_out_sentinel(bm_, vit_out_.mem, static_cast<size_t>(merged) * hidden_size_)) {
      set_err("vit s2d copy failed");
      return false;
    }

    bm_tensor_t ins[4]{};
    bm_tensor_t outs[1]{};
    auto set_t = [](bm_tensor_t& t, bm_data_type_t dt, const bm_device_mem_t& m, std::initializer_list<int> dims) {
      t.dtype = dt;
      t.st_mode = BM_STORE_1N;
      t.device_mem = m;
      t.shape.num_dims = static_cast<int>(dims.size());
      int i = 0;
      for (int d : dims) t.shape.dims[i++] = d;
    };
    set_t(ins[0], vit_net_.info->input_dtypes[0], vit_in_px_.mem, {num_patches, vit_patch_dim_});
    set_t(ins[1], vit_net_.info->input_dtypes[1], vit_in_pid_.mem, {num_patches, 2});
    set_t(ins[2], vit_net_.info->input_dtypes[2], vit_in_pidx_.mem, {num_patches, 4});
    set_t(ins[3], vit_net_.info->input_dtypes[3], vit_in_pw_.mem, {num_patches, 4, 1});
    // Dynamic vit requires full max-shape output device_mem (same contract as llm_engine.cpp).
    outs[0].dtype = vit_net_.info->output_dtypes[0];
    outs[0].st_mode = BM_STORE_1N;
    outs[0].device_mem = vit_out_.mem;
    outs[0].shape = vit_net_.info->stages[0].output_shapes[0];

    if (plan_.sync(bm_) != BM_SUCCESS) {
      set_err("bm_thread_sync failed before vit");
      fault_ = true;
      return false;
    }
    if (!plan_.launch(bmrt_, vit_net_.name.c_str(), ins, 4, outs, 1, true, false)) {
      set_err("bmrt_launch_tensor_ex failed for vit");
      fault_ = true;
      return false;
    }
    if (plan_.sync(bm_) != BM_SUCCESS) {
      set_err("bm_thread_sync failed after vit");
      fault_ = true;
      return false;
    }
    const auto post_mbox = cv84x6_vit::read_mbox_health();
    if (post_mbox.available &&
        (post_mbox.degraded || post_mbox.crashed_core_mask != 0 || post_mbox.fails > pre_mbox.fails)) {
      set_err(cv84x6_vit::format_mbox_fault("post-launch", pre_mbox, post_mbox));
      fault_ = true;
      return false;
    }
    if (!cv84x6_vit::is_vit_out_shape_valid(outs[0].shape, vit_max_patches_ / 4, hidden_size_)) {
      set_err("vit returned invalid output shape (possible silent dynamic launch timeout)");
      fault_ = true;
      return false;
    }
    std::vector<uint16_t> st_out(static_cast<size_t>(merged) * hidden_size_);
    if (bm_memcpy_d2s_partial(bm_, st_out.data(), vit_out_.mem, static_cast<unsigned int>(out_b)) != BM_SUCCESS) {
      set_err("vit d2s copy failed");
      fault_ = true;
      return false;
    }
    if (cv84x6_vit::is_vit_out_sentinel_untouched(st_out.data(), st_out.size())) {
      set_err("vit output sentinel untouched; sg_api_dynamic_fullnet silently timed out or crashed");
      fault_ = true;
      return false;
    }
    std::memcpy(out_bf16, st_out.data(), out_b);
    return true;
  }

  size_t snapshot_size() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!active_slot_) return 0;
    const size_t tlen = static_cast<size_t>(active_slot_->token_len);
    return sizeof(SnapHeader) +
           static_cast<size_t>(num_stages_) * conv_stage_bytes_ +
           static_cast<size_t>(num_lin_) * rec_layer_bytes_ +
           static_cast<size_t>(num_fa_) * 2u * tlen * kv_row_bytes_;
  }

 protected:
  template <class Prepare>
  bool save(uint8_t* dst, size_t max_bytes, size_t* out_bytes, Prepare prepare) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!active_slot_ || !dst || !out_bytes) return false;
    const size_t tlen = static_cast<size_t>(active_slot_->token_len);
    const size_t need = sizeof(SnapHeader) +
                        static_cast<size_t>(num_stages_) * conv_stage_bytes_ +
                        static_cast<size_t>(num_lin_) * rec_layer_bytes_ +
                        static_cast<size_t>(num_fa_) * 2u * tlen * kv_row_bytes_;
    if (max_bytes < need) {
      set_err("snapshot_save buffer too small");
      return false;
    }
    if (!prepare()) return false;
    SnapHeader hdr{};
    hdr.magic = Magic;
    hdr.version = kSnapVersion;
    hdr.token_len = active_slot_->token_len;
    hdr.next_token = active_slot_->last_next_token;
    hdr.num_stages = num_stages_;
    hdr.num_lin = num_lin_;
    hdr.num_fa = num_fa_;
    hdr.next_rope_pos = active_slot_->next_rope_pos;
    hdr.conv_stage_bytes = conv_stage_bytes_;
    hdr.rec_layer_bytes = rec_layer_bytes_;
    hdr.kv_row_bytes = kv_row_bytes_;

    size_t off = 0;
    std::memcpy(dst + off, &hdr, sizeof(hdr));
    off += sizeof(hdr);

    auto& conv_cur = active_slot_->conv_parity ? active_slot_->conv_b : active_slot_->conv_a;
    for (int s = 0; s < num_stages_; ++s) {
      if (bm_memcpy_d2s_partial(bm_, dst + off, conv_cur[s].mem,
                                static_cast<unsigned int>(conv_stage_bytes_)) != BM_SUCCESS) {
        set_err("snapshot_save conv d2s failed");
        return false;
      }
      off += conv_stage_bytes_;
    }
    for (int s = 0; s < num_stages_; ++s) {
      const unsigned int stage_rec_b = static_cast<unsigned int>(3u * rec_layer_bytes_);
      if (bm_memcpy_d2s_partial(bm_, dst + off, active_slot_->rec_stage[s].mem, stage_rec_b) != BM_SUCCESS) {
        set_err("snapshot_save rec d2s failed");
        return false;
      }
      off += stage_rec_b;
    }
    if (tlen > 0) {
      const unsigned int kv_bytes = static_cast<unsigned int>(tlen * kv_row_bytes_);
      for (int f = 0; f < num_fa_; ++f) {
        if (bm_memcpy_d2s_partial(bm_, dst + off, active_slot_->hk[f].mem, kv_bytes) != BM_SUCCESS) {
          set_err("snapshot_save hk d2s failed");
          return false;
        }
        off += kv_bytes;
        if (bm_memcpy_d2s_partial(bm_, dst + off, active_slot_->hv[f].mem, kv_bytes) != BM_SUCCESS) {
          set_err("snapshot_save hv d2s failed");
          return false;
        }
        off += kv_bytes;
      }
    }
    *out_bytes = off;
    return true;
  }

  template <class Grow, class Reset>
  bool restore(const uint8_t* src, size_t bytes, Grow grow, Reset reset) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!active_slot_ || !src || bytes < sizeof(SnapHeader)) {
      set_err("Invalid snapshot blob");
      return false;
    }
    SnapHeader hdr{};
    std::memcpy(&hdr, src, sizeof(hdr));
    if (hdr.magic != Magic || hdr.version != kSnapVersion ||
        hdr.num_stages != num_stages_ || hdr.num_lin != num_lin_ || hdr.num_fa != num_fa_ ||
        hdr.conv_stage_bytes != conv_stage_bytes_ || hdr.rec_layer_bytes != rec_layer_bytes_ ||
        hdr.kv_row_bytes != kv_row_bytes_ || hdr.token_len < 0 || hdr.token_len > capacity_) {
      set_err("Incompatible snapshot header");
      return false;
    }
    const size_t tlen = static_cast<size_t>(hdr.token_len);
    const size_t expect = sizeof(SnapHeader) +
                          static_cast<size_t>(num_stages_) * conv_stage_bytes_ +
                          static_cast<size_t>(num_lin_) * rec_layer_bytes_ +
                          static_cast<size_t>(num_fa_) * 2u * tlen * kv_row_bytes_;
    if (bytes < expect) {
      set_err("Truncated snapshot payload");
      return false;
    }

    int want_win = pick_window(std::max(1, hdr.token_len), windows_);
    if (want_win < 0) {
      set_err("Snapshot length exceeds compiled KV windows");
      return false;
    }
    if (active_slot_->kv_cap < want_win) {
      // Drop old KV len first so grow doesn't waste time copying stale rows.
      active_slot_->token_len = 0;
      if (!grow(active_slot_, want_win)) return false;
    }

    active_slot_->conv_parity = false;
    active_slot_->packed_pages = 0;
    size_t off = sizeof(hdr);
    for (int s = 0; s < num_stages_; ++s) {
      if (bm_memcpy_s2d_partial(bm_, active_slot_->conv_a[s].mem,
                                const_cast<uint8_t*>(src + off),
                                static_cast<unsigned int>(conv_stage_bytes_)) != BM_SUCCESS) {
        set_err("snapshot_restore conv s2d failed");
        return false;
      }
      off += conv_stage_bytes_;
    }
    for (int s = 0; s < num_stages_; ++s) {
      const unsigned int stage_rec_b = static_cast<unsigned int>(3u * rec_layer_bytes_);
      if (bm_memcpy_s2d_partial(bm_, active_slot_->rec_stage[s].mem,
                                const_cast<uint8_t*>(src + off), stage_rec_b) != BM_SUCCESS) {
        set_err("snapshot_restore rec s2d failed");
        return false;
      }
      off += stage_rec_b;
    }
    if (tlen > 0) {
      const unsigned int kv_bytes = static_cast<unsigned int>(tlen * kv_row_bytes_);
      for (int f = 0; f < num_fa_; ++f) {
        if (bm_memcpy_s2d_partial(bm_, active_slot_->hk[f].mem,
                                  const_cast<uint8_t*>(src + off), kv_bytes) != BM_SUCCESS) {
          set_err("snapshot_restore hk s2d failed");
          return false;
        }
        off += kv_bytes;
        if (bm_memcpy_s2d_partial(bm_, active_slot_->hv[f].mem,
                                  const_cast<uint8_t*>(src + off), kv_bytes) != BM_SUCCESS) {
          set_err("snapshot_restore hv s2d failed");
          return false;
        }
        off += kv_bytes;
      }
    }
    // Zero KV tail [tlen .. kv_cap) so masked padding is strictly 0.0 (NaN-safe).
    if (!zero_kv_tail(active_slot_, hdr.token_len, active_slot_->kv_cap)) return false;

    active_slot_->token_len = hdr.token_len;
    active_slot_->next_rope_pos = hdr.next_rope_pos;
    active_slot_->last_next_token = hdr.next_token;
    reset();
    dec_mask_slot_id_ = -1;
    return true;
  }

  // Allocate recurrent and convolution buffers in stage order. The model
  // supplies any extra state (e.g. MTP) and its KV growth/reset policy.
  template <class Extra, class Initialize>
  int create_dense_slot(Extra extra, Initialize initialize) {
    auto slot = std::make_unique<SessionSlot>();
    slot->id = next_slot_id_++;
    slot->rec_stage.resize(num_stages_);
    slot->conv_a.resize(num_stages_);
    slot->conv_b.resize(num_stages_);
    if (!extra(*slot)) return -1;
    slot->hk.resize(num_fa_);
    slot->hv.resize(num_fa_);

    for (int s = 0; s < num_stages_; ++s) {
      if (!slot->rec_stage[s].alloc(bm_, 3u * rec_layer_bytes_) ||
          !slot->conv_a[s].alloc(bm_, conv_stage_bytes_) ||
          !slot->conv_b[s].alloc(bm_, conv_stage_bytes_)) {
        return -1;
      }
    }
    if (!initialize(slot.get())) return -1;

    int id = slot->id;
    slots_[id] = std::move(slot);
    return id;
  }

  bool find_req(const std::string& name, NetRef& out) {
    auto it = net_map_.find(name);
    if (it == net_map_.end() || !it->second || it->second->stage_num <= 0 || !it->second->stages) {
      set_err("Missing required network: " + name);
      return false;
    }
    out = {name, it->second};
    return true;
  }

  // Qwen3.8 retains the dense qwen35_* backbone names. Auxiliary nets
  // and KV packing differ and are checked separately by each engine.
  bool discover_dense(int req_capacity, std::vector<q35::FaMaskStage>* ordered = nullptr) {
    if (!find_req("qwen35_shift_head", shift_head_) ||
        !find_req("qwen35_shift_tail", shift_tail_) ||
        !find_req("qwen35_lm_head", lm_head_) ||
        !find_req("qwen35_pf_gdn", pf_gdn_) ||
        !find_req("qwen35_pf_fa", pf_fa_)) {
      return false;
    }
    auto it_fac = net_map_.find("qwen35_pf_fa_causal");
    if (it_fac != net_map_.end() && it_fac->second) {
      pf_fa_causal_ = {"qwen35_pf_fa_causal", it_fac->second};
    }
    auto it_vit = net_map_.find("vit");
    if (it_vit != net_map_.end() && it_vit->second) {
      vit_net_ = {"vit", it_vit->second};
      vit_spec_ = cv84x6_vit::inspect_qwen35_vit(vit_net_.info);
      vit_max_patches_ = vit_spec_.max_patches;
      vit_patch_dim_ = vit_spec_.patch_dim;
    }

    // Discover shift_stage_{0..S-2}
    shift_stages_.clear();
    for (int s = 0; ; ++s) {
      std::string nm = "qwen35_shift_stage_" + std::to_string(s);
      auto it = net_map_.find(nm);
      if (it == net_map_.end() || !it->second) break;
      shift_stages_.push_back({nm, it->second});
    }
    num_stages_ = static_cast<int>(shift_stages_.size()) + 1;
    num_layers_ = num_stages_ * 4;
    num_fa_ = num_stages_;
    num_lin_ = num_stages_ * 3;

    // Extract dimensions directly from qwen35_shift_head stage 0
    const auto& hst = shift_head_.info->stages[0];
    if (!hst.input_shapes || !hst.output_shapes || shift_head_.info->input_num < 6 ||
        shift_head_.info->output_num < 4 || hst.input_shapes[2].num_dims < 3 ||
        hst.output_shapes[3].num_dims < 4 || hst.input_shapes[2].dims[2] <= 0 ||
        hst.output_shapes[3].dims[3] <= 0) {
      set_err("Invalid shift_head tensor layout");
      return false;
    }
    hidden_size_ = hst.input_shapes[0].dims[2];
    conv_kernel_ = hst.input_shapes[1].dims[1];
    conv_dim_ = hst.input_shapes[1].dims[2];
    num_v_heads_ = hst.input_shapes[2].dims[1];
    head_v_dim_ = hst.input_shapes[2].dims[2];
    rot_dim_ = hst.input_shapes[5].dims[3];
    qdim_ = hst.output_shapes[2].dims[2] / 2;
    num_kv_heads_ = hst.output_shapes[3].dims[2];
    attn_head_dim_ = hst.output_shapes[3].dims[3];
    num_q_heads_ = qdim_ / attn_head_dim_;
    num_k_heads_ = (conv_dim_ - num_v_heads_ * head_v_dim_) / (2 * head_v_dim_);

    // Extract vocab_size and ArgMax output dtypes from qwen35_lm_head
    if (!valid_lm_head(lm_head_.info, 1, hidden_size_)) {
      set_err("Invalid lm_head tensor layout");
      return false;
    }
    const auto& lst = lm_head_.info->stages[0];
    logits_chunk_ = lst.output_shapes[0].dims[1];
    vocab_size_ = logits_chunk_ * shards_;
    lm_am_val_dtype_ = lm_head_.info->output_dtypes[shards_];
    lm_am_idx_dtype_ = lm_head_.info->output_dtypes[shards_ + 1];

    // Extract KV windows from qwen35_shift_tail stages
    windows_.clear();
    for (int i = 0; i < shift_tail_.info->stage_num; ++i) {
      int w = shift_tail_.info->stages[i].input_shapes[2].dims[1];
      windows_.push_back(w);
    }
    std::sort(windows_.begin(), windows_.end());
    windows_.erase(std::unique(windows_.begin(), windows_.end()), windows_.end());
    if (windows_.empty()) {
      set_err("No KV windows found in qwen35_shift_tail");
      return false;
    }
    capacity_ = (req_capacity > 0) ? std::min(req_capacity, windows_.back()) : windows_.back();

    // Per-layer prefill nets & bucket lengths
    pf_pre_.resize(num_layers_);
    pf_post_.resize(num_layers_);
    for (int lid = 0; lid < num_layers_; ++lid) {
      if (!find_req("qwen35_pf_L" + std::to_string(lid) + "_pre", pf_pre_[lid]) ||
          !find_req("qwen35_pf_L" + std::to_string(lid) + "_post", pf_post_[lid])) {
        return false;
      }
    }
    pf_lens_.clear();
    for (int i = 0; i < pf_pre_[0].info->stage_num; ++i) {
      pf_lens_.push_back(pf_pre_[0].info->stages[i].input_shapes[0].dims[1]);
    }
    std::sort(pf_lens_.begin(), pf_lens_.end());
    pf_lens_.erase(std::unique(pf_lens_.begin(), pf_lens_.end()), pf_lens_.end());
    max_pf_len_ = pf_lens_.empty() ? 0 : pf_lens_.back();

    // GDN prefill buckets & chunk sizes
    gdn_lens_.clear();
    gdn_chunk_by_len_.clear();
    for (int i = 0; i < pf_gdn_.info->stage_num; ++i) {
      int L = pf_gdn_.info->stages[i].input_shapes[0].dims[1];
      int C = pf_gdn_.info->stages[i].input_shapes[6].dims[0];
      gdn_lens_.push_back(L);
      gdn_chunk_by_len_[L] = C;
    }
    std::sort(gdn_lens_.begin(), gdn_lens_.end());
    gdn_lens_.erase(std::unique(gdn_lens_.begin(), gdn_lens_.end()), gdn_lens_.end());

    // Causal FA configs (mq, mk)
    fa_causal_set_.clear();
    if (pf_fa_causal_.info) {
      for (int i = 0; i < pf_fa_causal_.info->stage_num; ++i) {
        int mq = pf_fa_causal_.info->stages[i].input_shapes[0].dims[1];
        int mk = pf_fa_causal_.info->stages[i].input_shapes[1].dims[1];
        fa_causal_set_[{mq, mk}] = i;
      }
    }

    // Explicit-mask FA configs (both lookup by mk and general stage list for dense intermediate mk)
    fa_mask_mqs_by_mk_.clear();
    if (ordered) ordered->clear();
    max_pf_mask_bytes_ = 0;
    for (int i = 0; i < pf_fa_.info->stage_num; ++i) {
      int mq = pf_fa_.info->stages[i].input_shapes[0].dims[1];
      int mk = pf_fa_.info->stages[i].input_shapes[1].dims[1];
      fa_mask_mqs_by_mk_[mk].push_back(mq);
      if (ordered) {
        const bool is_dec_win = std::binary_search(windows_.begin(), windows_.end(), mk);
        ordered->push_back({mq, mk, is_dec_win});
      }
      size_t mb = static_cast<size_t>(mq) * static_cast<size_t>(mk) * sizeof(uint16_t);
      if (mb > max_pf_mask_bytes_) max_pf_mask_bytes_ = mb;
    }
    for (auto& kv : fa_mask_mqs_by_mk_) {
      std::sort(kv.second.begin(), kv.second.end(), std::greater<int>());
    }
    return true;
  }

  bool upload_gdn_constants() {
    // Upload GDN static Schur-Apply constants per unique chunk size C
    for (const auto& kv : gdn_chunk_by_len_) {
      int C = kv.second;
      if (gdn_dev_consts_.count(C)) continue;
      q35::GdnConstsBf16 gc;
      gc.build(C);
      auto dev_c = std::make_unique<GdnDevConsts>();
      dev_c->C = C;
      dev_c->stop_step = gc.stop_step;
      auto upload = [&](IonBuf& buf, const std::vector<uint16_t>& vec) -> bool {
        const size_t b = vec.size() * sizeof(uint16_t);
        if (!buf.alloc(bm_, b, false, false)) return false;
        return bm_memcpy_s2d_partial(bm_, buf.mem, const_cast<uint16_t*>(vec.data()),
                                     static_cast<unsigned int>(b)) == BM_SUCCESS;
      };
      if (!upload(dev_c->tril_t, gc.tril_t) ||
          !upload(dev_c->tril_inc, gc.tril_inc) ||
          !upload(dev_c->block_masks, gc.block_masks) ||
          !upload(dev_c->eye, gc.eye)) {
        return false;
      }
      gdn_dev_consts_[C] = std::move(dev_c);
    }
    return true;
  }

  bool alloc_vision_scratch() {
    // Optional ViT scratch (zeroed on alloc so recycled 0x7FC0 ION pages never leak into Gather indices!)
    if (vit_net_.info && vit_max_patches_ > 0) {
      const size_t mp = static_cast<size_t>(vit_max_patches_);
      const size_t px_elem_b = vit_spec_.is_static
                                   ? cv84x6_vit::vit_dtype_bytes(vit_spec_.px_dtype)
                                   : sizeof(float);
      const size_t pw_elem_b = vit_spec_.is_static
                                   ? cv84x6_vit::vit_dtype_bytes(vit_spec_.pw_dtype)
                                   : sizeof(float);
      const size_t out_elem_b = vit_spec_.is_static
                                    ? cv84x6_vit::vit_dtype_bytes(vit_spec_.out_dtype)
                                    : sizeof(uint16_t);
      if (!vit_in_px_.alloc(bm_, mp * vit_patch_dim_ * px_elem_b, false, false) ||
          !vit_in_pid_.alloc(bm_, mp * 2u * sizeof(int32_t), false, false) ||
          !vit_in_pidx_.alloc(bm_, mp * 4u * sizeof(int32_t), false, false) ||
          !vit_in_pw_.alloc(bm_, mp * 4u * pw_elem_b, false, false) ||
          (vit_spec_.is_static &&
           !vit_in_mask_.alloc(bm_, mp * cv84x6_vit::vit_dtype_bytes(vit_spec_.mask_dtype), false, false)) ||
          !vit_out_.alloc(bm_, (mp / 4u) * hidden_size_ * out_elem_b, false, false)) {
        return false;
      }
      if (!vit_spec_.is_static &&
          (!cv84x6_vit::addr_in_c906_mapped_ddr(vit_in_px_.mem.u.device.device_addr, vit_in_px_.mem.size) ||
           !cv84x6_vit::addr_in_c906_mapped_ddr(vit_in_pid_.mem.u.device.device_addr, vit_in_pid_.mem.size) ||
           !cv84x6_vit::addr_in_c906_mapped_ddr(vit_in_pidx_.mem.u.device.device_addr, vit_in_pidx_.mem.size) ||
           !cv84x6_vit::addr_in_c906_mapped_ddr(vit_in_pw_.mem.u.device.device_addr, vit_in_pw_.mem.size) ||
           !cv84x6_vit::addr_in_c906_mapped_ddr(vit_out_.mem.u.device.device_addr, vit_out_.mem.size))) {
        set_err("ViT ION allocation crossed C906 map_to_kaddr() 0x1800000000 ceiling");
        return false;
      }
      if (!device_zero(bm_, vit_in_px_.mem) ||
          !device_zero(bm_, vit_in_pid_.mem) ||
          !device_zero(bm_, vit_in_pidx_.mem) ||
          !device_zero(bm_, vit_in_pw_.mem) ||
          (vit_spec_.is_static && !device_zero(bm_, vit_in_mask_.mem)) ||
          !device_zero(bm_, vit_out_.mem) ||
          plan_.sync(bm_) != BM_SUCCESS) {
        set_err("Failed zeroing ViT scratch ION buffers");
        return false;
      }
    }
    return true;
  }

  bool load_runtime(const std::string& bmodel_path, int dev_id, int eos_id,
                    const int* ids, int count, int declared) {
    eos_id_ = eos_id;
    dev_id_ = dev_id;
    bm_ = cv84x6::open_device(dev_id, plan_, {ids, count, declared});
    if (!bm_) {
      set_err("Cannot open CV84X6 device " + std::to_string(dev_id) + " with requested core_list");
      return false;
    }
    bmrt_ = bmrt_create(bm_);
    if (!bmrt_) {
      set_err("bmrt_create failed");
      return false;
    }
    bmrt_set_flags(bmrt_, BM_RUNTIME_SHARE_MEM);
    if (!bmrt_load_bmodel(bmrt_, bmodel_path.c_str())) {
      set_err("bmrt_load_bmodel failed: " + bmodel_path);
      return false;
    }

    auto add = [this](const char* name, const bm_net_info_t* net) {
      net_names_.emplace_back(name);
      net_map_[name] = net;
    };
    if (!plan_.inspect(bmrt_, add, LaunchPlan::Legacy::Vision)) {
      set_err("BModel core count disagrees with core_list, num_core or other graphs");
      return false;
    }
    shards_ = plan_.cores();
    return true;
  }

  bool load_embedding(const std::string& model, const char* env, bool auto_w8) {
    const auto path = table_path(dirname_of(model));
    const char* mode = std::getenv(env);
    if (!mode || !*mode)
      mode = auto_w8 && path == dirname_of(model) + "/embed_w8.bin" ? "auto" : "mmap";
    if (embed_.load(path, bm_, vocab_size_, hidden_size_, mode)) return true;
    set_err("Cannot load embedding table: " + path);
    return false;
  }

  bool zero_kv_tail(SessionSlot* slot, int from_row, int to_row) {
    if (from_row >= to_row) return true;
    const size_t off_b = static_cast<size_t>(from_row) * kv_row_bytes_;
    const size_t len_b = static_cast<size_t>(to_row - from_row) * kv_row_bytes_;
    for (int f = 0; f < num_fa_; ++f) {
      if (!device_zero(bm_, slot->hk[f].view(off_b, len_b)) ||
          !device_zero(bm_, slot->hv[f].view(off_b, len_b))) {
        set_err("bm_memset_device_ext failed zeroing KV tail");
        return false;
      }
      if (((f + 1) % 4) == 0 || f + 1 == num_fa_) {
        if (plan_.sync(bm_) != BM_SUCCESS) {
          set_err("bm_thread_sync failed after KV tail zero");
          return false;
        }
      }
    }
    return true;
  }

  static void set_bf16_tensor(bm_tensor_t& t, const bm_device_mem_t& m, std::initializer_list<int> dims) {
    t.dtype = BM_BFLOAT16;
    t.st_mode = BM_STORE_1N;
    t.device_mem = m;
    t.shape.num_dims = static_cast<int>(dims.size());
    int i = 0;
    for (int d : dims) t.shape.dims[i++] = d;
  }

  void prepare_decode_mask(int slot_id, int pos, int win) {
    auto* m = static_cast<uint16_t*>(dec_mask_.mapped);
    const uint16_t kZero = 0x0000u;
    const uint16_t kNeg = f32_to_bf16(-10000.0f);
    if (dec_mask_slot_id_ == slot_id && dec_mask_win_ == win && pos == dec_mask_valid_) {
      // Incremental O(1) 2-byte flip!
      m[pos] = kZero;
      cpu_wc_barrier();
      dec_mask_valid_ = pos + 1;
      return;
    }
    for (int i = 0; i <= pos; ++i) m[i] = kZero;
    for (int i = pos + 1; i < win; ++i) m[i] = kNeg;
    cpu_wc_barrier();
    dec_mask_slot_id_ = slot_id;
    dec_mask_win_ = win;
    dec_mask_valid_ = pos + 1;
  }

  bool project(const NetRef& lm, const bm_device_mem_t& hidden_1xH, int* out_next_token, float* out_logits_opt,
                   int batch = 1, int active = 1) {
    bm_tensor_t in[1]{};
    bm_tensor_t outs[kMaxCores + 2]{};
    set_bf16_tensor(in[0], hidden_1xH, {1, batch, hidden_size_});
    for (int i = 0; i < shards_; ++i) {
      set_bf16_tensor(outs[i], lm_logits_[i].view(), {batch, logits_chunk_});
    }
    outs[shards_].dtype = lm_am_val_dtype_;
    outs[shards_].st_mode = BM_STORE_1N;
    outs[shards_].device_mem = lm_am_vals_.view();
    outs[shards_].shape.num_dims = 2;
    outs[shards_].shape.dims[0] = batch;
    outs[shards_].shape.dims[1] = shards_;
    outs[shards_ + 1].dtype = lm_am_idx_dtype_;
    outs[shards_ + 1].st_mode = BM_STORE_1N;
    outs[shards_ + 1].device_mem = lm_am_idxs_.view();
    outs[shards_ + 1].shape.num_dims = 2;
    outs[shards_ + 1].shape.dims[0] = batch;
    outs[shards_ + 1].shape.dims[1] = shards_;

    if (!lm.info) {
      set_err("Missing batched lm_head for batch=" + std::to_string(batch));
      return false;
    }
    if (!plan_.launch(bmrt_, lm.name.c_str(), in, 1, outs, shards_ + 2, true, false)) {
      set_err("bmrt_launch_tensor_ex failed for " + lm.name);
      return false;
    }
    if (plan_.sync(bm_) != BM_SUCCESS) {
      set_err("bm_thread_sync failed after " + lm.name);
      return false;
    }

    // Greedy decode reads only local winners, in vocabulary order.
    bm_mem_invalidate_partial_device_mem(bm_, &lm_am_vals_.mem, 0,
                                         static_cast<unsigned int>(lm_am_vals_.logical_bytes));
    bm_mem_invalidate_partial_device_mem(bm_, &lm_am_idxs_.mem, 0,
                                         static_cast<unsigned int>(lm_am_idxs_.logical_bytes));
    for (int row = 0; row < active; ++row) {
      int best_tok = 0;
      float best_val = -std::numeric_limits<float>::infinity();
      for (int c = 0; c < shards_; ++c) {
        float v = 0.0f;
        if (lm_am_val_dtype_ == BM_FLOAT32) {
          v = static_cast<const float*>(lm_am_vals_.mapped)[row * shards_ + c];
        } else {
          v = bf16_to_f32(static_cast<const uint16_t*>(lm_am_vals_.mapped)[row * shards_ + c]);
        }
        int local_idx = 0;
        if (lm_am_idx_dtype_ == BM_FLOAT32) {
          const auto* idxf = static_cast<const float*>(lm_am_idxs_.mapped);
          local_idx = static_cast<int>(idxf[row * shards_ + c]);
        } else {
          const auto* idxi = static_cast<const int32_t*>(lm_am_idxs_.mapped);
          local_idx = idxi[row * shards_ + c];
        }
        if (v > best_val) {
          best_val = v;
          best_tok = c * logits_chunk_ + local_idx;
        }
      }
      if (out_next_token) out_next_token[row] = best_tok;
    }
    if (out_logits_opt) {
      for (int c = 0; c < shards_; ++c) {
        bm_mem_invalidate_partial_device_mem(bm_, &lm_logits_[c].mem, 0,
                                             static_cast<unsigned int>(lm_logits_[c].logical_bytes));
        const auto* src = static_cast<const uint16_t*>(lm_logits_[c].mapped);
        for (int row = 0; row < active; ++row) {
          float* dst = out_logits_opt + row * vocab_size_ + c * logits_chunk_;
          for (int j = 0; j < logits_chunk_; ++j)
            dst[j] = bf16_to_f32(src[row * logits_chunk_ + j]);
        }
      }
    }
    return true;
  }

  struct GdnDevConsts {
    int C = 0;
    int stop_step = 0;
    IonBuf tril_t;
    IonBuf tril_inc;
    IonBuf block_masks;
    IonBuf eye;
  };
  std::unordered_map<int, std::unique_ptr<GdnDevConsts>> gdn_dev_consts_;

  NetRef shift_head_;
  std::vector<NetRef> shift_stages_;
  NetRef shift_tail_;
  NetRef pf_gdn_;
  NetRef pf_fa_causal_;
  NetRef pf_fa_;
  std::vector<NetRef> pf_pre_;
  std::vector<NetRef> pf_post_;

  int num_layers_ = 0;
  int conv_kernel_ = 4;
  int conv_dim_ = 8192;
  int num_k_heads_ = 16;
  int num_v_heads_ = 32;
  int head_v_dim_ = 128;
  int num_q_heads_ = 16;
  int num_kv_heads_ = 4;
  int attn_head_dim_ = 256;
  int qdim_ = 4096;
  int rot_dim_ = 64;

  size_t max_pf_mask_bytes_ = 0;
  int max_pf_len_ = 0;

  std::vector<int> pf_lens_;
  std::vector<int> gdn_lens_;
  std::unordered_map<int, int> gdn_chunk_by_len_;
  std::map<std::pair<int, int>, int> fa_causal_set_;
  std::unordered_map<int, std::vector<int>> fa_mask_mqs_by_mk_;

  LaunchPlan plan_;
  int shards_ = 0;
  mutable std::mutex mu_;
  bm_handle_t bm_ = nullptr;
  void* bmrt_ = nullptr;
  int dev_id_ = 0;
  int eos_id_ = 0;
  bool fault_ = false;
  std::vector<std::string> net_names_;
  std::unordered_map<std::string, const bm_net_info_t*> net_map_;
  NetRef lm_head_, batch_fa_;
  NetRef vit_net_;
  cv84x6_vit::StaticVitSpec vit_spec_{};
  int hidden_size_ = 0;
  int vocab_size_ = 0;
  int logits_chunk_ = 0;
  bm_data_type_t lm_am_val_dtype_ = BM_FLOAT32;
  bm_data_type_t lm_am_idx_dtype_ = BM_INT32;
  int capacity_ = 0;
  int num_stages_ = 0;
  int num_lin_ = 0;
  int num_fa_ = 0;
  int vit_max_patches_ = 0;
  int vit_patch_dim_ = 1536;
  size_t rec_layer_bytes_ = 0;
  size_t conv_stage_bytes_ = 0;
  size_t kv_row_bytes_ = 0;
  std::vector<int> windows_;
  EmbedTable embed_;
  IonBuf dec_mask_;
  IonBuf lm_logits_[kMaxCores];
  IonBuf lm_am_vals_;
  IonBuf lm_am_idxs_;
  int dec_mask_slot_id_ = -1;
  int dec_mask_win_ = 0;
  int dec_mask_valid_ = 0;
  IonBuf vit_in_px_;
  IonBuf vit_in_pid_;
  IonBuf vit_in_pidx_;
  IonBuf vit_in_pw_;
  IonBuf vit_in_mask_;
  IonBuf vit_out_;
  int next_slot_id_ = 0;
  std::unordered_map<int, std::unique_ptr<SessionSlot>> slots_;
  SessionSlot* active_slot_ = nullptr;
};

}  // namespace cv84x6::dense
