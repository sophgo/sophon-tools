// Qwen3.8-27B. The base forward path uses the Qwen3.5 dense
// graph ABI. The slot layout, verification scratch and C API are isolated so
// loading the 27B model never changes an existing Qwen3.5 session.
#include "cv84x6_embed_table.h"
#include "cv84x6_lm_head.h"
#include "qwen38_fast_engine.h"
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

namespace cv84x6 {
namespace q38 {
namespace {

thread_local std::string g_last_err;

void set_err(const std::string& msg) { g_last_err = msg; }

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

bool device_zero(bm_handle_t bm, const bm_device_mem_t& mem) {
  if (mem.size == 0) return true;
  uint32_t zero = 0;
  return bm_memset_device_ext(bm, &zero, 1, mem) == BM_SUCCESS;
}

std::string dirname_of(const std::string& path) {
  auto pos = path.find_last_of('/');
  return (pos == std::string::npos) ? "." : path.substr(0, pos);
}

// Page-aligned ION buffer with optional WC (no-cache) or Cached mmap.
struct IonBuf {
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
      set_err("bm_malloc_device_byte failed for " + std::to_string(alloc_sz) + " bytes");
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
        set_err("bm_mem_mmap_device_mem failed");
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

  ~IonBuf() { free(); }
  IonBuf() = default;
  IonBuf(const IonBuf&) = delete;
  IonBuf& operator=(const IonBuf&) = delete;
  IonBuf(IonBuf&& o) noexcept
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
  IonBuf& operator=(IonBuf&& o) noexcept {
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

struct SessionSlot {
  int id = 0;
  int token_len = 0;
  int next_rope_pos = 0;
  int kv_cap = 0;
  int last_next_token = -1;
  IonBuf hidden, draft_k, draft_v;
  int draft_len = 0;
  bool hidden_valid = false;
  bool conv_parity = false;  // flips each decode step between conv_a and conv_b

  static constexpr int kMtpHistMax = 32;
  uint8_t mtp_hist_acc[kMtpHistMax]{};
  uint8_t mtp_hist_k[kMtpHistMax]{};
  int mtp_hist_count = 0;
  int mtp_hist_head = 0;
  int mtp_cooldown = 0;

  void reset_mtp_stats() {
    mtp_hist_count = 0;
    mtp_hist_head = 0;
    mtp_cooldown = 0;
  }

  std::vector<IonBuf> rec;     // [num_lin_layers] each [1, vh, hd, hd] bf16
  std::vector<IonBuf> conv_a;  // [num_stages] each [3, ck, cdim] bf16
  std::vector<IonBuf> conv_b;  // [num_stages] ping-pong target for decode
  std::vector<IonBuf> hk;      // [num_fa_layers] each [1, kv_cap, kvh, ahd] bf16
  std::vector<IonBuf> hv;      // [num_fa_layers] each [1, kv_cap, kvh, ahd] bf16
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

class Qwen38FastEngine {
 public:
  bool open(const std::string& bmodel_path, int dev_id, int eos_id, int capacity) {
    eos_id_ = eos_id;
    dev_id_ = dev_id;
    if (bm_dev_request(&bm_, dev_id) != BM_SUCCESS) {
      set_err("bm_dev_request failed on dev " + std::to_string(dev_id));
      return false;
    }
    bmrt_ = bmrt_create(bm_);
    if (!bmrt_) {
      set_err("bmrt_create failed");
      close();
      return false;
    }
    bmrt_set_flags(bmrt_, BM_RUNTIME_SHARE_MEM);
    if (!bmrt_load_bmodel(bmrt_, bmodel_path.c_str())) {
      set_err("bmrt_load_bmodel failed: " + bmodel_path);
      close();
      return false;
    }

    const char** names = nullptr;
    int n_nets = bmrt_get_network_number(bmrt_);
    bmrt_get_network_names(bmrt_, &names);
    for (int i = 0; i < n_nets; ++i) {
      net_names_.emplace_back(names[i]);
      net_map_[names[i]] = bmrt_get_network_info(bmrt_, names[i]);
    }
    std::free(names);

    if (!discover_architecture(capacity)) {
      close();
      return false;
    }

    gain_path_ = dirname_of(bmodel_path) + "/mtp_norm.bin";
    const auto path = table_path(dirname_of(bmodel_path));
    const char* mode = std::getenv("CV_Q38F_EMBED_MEM");
    if (!mode || !*mode) mode = "mmap";
    if (!embed_.load(path, bm_, vocab_size_, hidden_size_, mode)) {
      set_err("Cannot load embedding table: " + path);
      close();
      return false;
    }

    mrope_.init(rot_dim_, 10000000.0, {11, 11, 10});

    // Adaptive MTP-1 gating configuration (overridable via environment variables).
    // Default disables MTP at pos >= 4096 (where k+1 full KV sweeps lose to single-token
    // decode) and pauses MTP for a cooldown window if sliding-window draft acceptance drops
    // below 35%, preserving >=10.3 tok/s short-context speed and non-MTP long-context speed.
    if (const char* v = std::getenv("CV_Q38F_MTP_MAX_POS"); v && *v) {
      mtp_max_pos_ = std::atoi(v);
    }
    if (const char* v = std::getenv("CV_Q38F_MTP_ADAPTIVE"); v && *v) {
      mtp_adaptive_ = (std::atoi(v) != 0);
    }
    if (const char* v = std::getenv("CV_Q38F_MTP_MIN_ACCEPT"); v && *v) {
      const float f = std::strtof(v, nullptr);
      if (std::isfinite(f)) mtp_min_accept_ = std::max(0.0f, std::min(1.0f, f));
    }
    if (const char* v = std::getenv("CV_Q38F_MTP_WINDOW"); v && *v) {
      mtp_window_ = std::max(1, std::min(SessionSlot::kMtpHistMax, std::atoi(v)));
    }
    if (const char* v = std::getenv("CV_Q38F_MTP_COOLDOWN"); v && *v) {
      mtp_cooldown_steps_ = std::max(0, std::min(1024, std::atoi(v)));
    }

    if (!alloc_shared_scratch()) {
      close();
      return false;
    }

    // Create default slot 0
    if (create_slot_locked() != 0) {
      close();
      return false;
    }
    active_slot_ = slots_[0].get();
    return true;
  }

  void close() {
    std::lock_guard<std::mutex> lk(mu_);
    if (bm_) (void)bm_thread_sync(bm_);
    for (auto& lane : checkpoints_) lane.clear();
    verify_masks_.free();
    conv_tmp_.free();
    draft_next_.free();
    verify_ready_ = false;
    slots_.clear();
    active_slot_ = nullptr;
    free_shared_scratch();
    embed_.close();
    if (bmrt_) {
      try {
        bmrt_destroy(bmrt_);
      } catch (...) {
      }
      bmrt_ = nullptr;
    }
    if (bm_) {
      bm_dev_free(bm_);
      bm_ = nullptr;
    }
  }

  ~Qwen38FastEngine() { close(); }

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

  int create_slot() {
    std::lock_guard<std::mutex> lk(mu_);
    return create_slot_locked();
  }

  bool destroy_slot(int slot_id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (slot_id <= 0) return false;  // slot 0 lives until close()
    auto it = slots_.find(slot_id);
    if (it == slots_.end()) return false;
    if (active_slot_ == it->second.get()) {
      active_slot_ = slots_.count(0) ? slots_[0].get() : nullptr;
      dec_mask_slot_id_ = -1;
    }
    if (dec_mask_slot_id_ == slot_id) dec_mask_slot_id_ = -1;
    if (bm_) (void)bm_thread_sync(bm_);
    slots_.erase(it);
    return true;
  }

  bool select_slot(int slot_id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = slots_.find(slot_id);
    if (it == slots_.end()) {
      set_err("Unknown session slot id " + std::to_string(slot_id));
      return false;
    }
    if (active_slot_ != it->second.get()) {
      dec_mask_slot_id_ = -1;
      active_slot_ = it->second.get();
    }
    return true;
  }

  bool reset_active() {
    std::lock_guard<std::mutex> lk(mu_);
    if (!active_slot_) return false;
    active_slot_->token_len = 0;
    active_slot_->next_rope_pos = 0;
    active_slot_->last_next_token = -1;
    active_slot_->hidden_valid = false;
    active_slot_->draft_len = 0;
    active_slot_->conv_parity = false;
    active_slot_->reset_mtp_stats();
    dec_mask_slot_id_ = -1;
    return zero_slot_states(active_slot_, /*zero_kv_all=*/true);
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

      if (bm_thread_sync(bm_) != BM_SUCCESS) {
        set_err("bm_thread_sync failed before static vit");
        fault_ = true;
        return false;
      }
      if (!bmrt_launch_tensor_ex(bmrt_, vit_net_.name.c_str(), ins, 5, &out0, 1, true, false)) {
        set_err("bmrt_launch_tensor_ex failed for static vit");
        fault_ = true;
        return false;
      }
      if (bm_thread_sync(bm_) != BM_SUCCESS) {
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

    if (bm_thread_sync(bm_) != BM_SUCCESS) {
      set_err("bm_thread_sync failed before vit");
      fault_ = true;
      return false;
    }
    if (!bmrt_launch_tensor_ex(bmrt_, vit_net_.name.c_str(), ins, 4, outs, 1, true, false)) {
      set_err("bmrt_launch_tensor_ex failed for vit");
      fault_ = true;
      return false;
    }
    if (bm_thread_sync(bm_) != BM_SUCCESS) {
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

  bool append(const int32_t* token_ids, int count, const int32_t* pos3_opt,
              int num_images, const int32_t* img_offsets, const int32_t* img_counts,
              const uint16_t* img_embeds_bf16, int* out_next_token, float* out_logits_opt) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fault_ || !active_slot_ || !token_ids || count <= 0) {
      set_err("Invalid append arguments");
      return false;
    }
    if (num_images < 0 || num_images > count || (num_images > 0 && (!img_offsets || !img_counts || !img_embeds_bf16))) {
      set_err("Invalid image arguments");
      return false;
    }
    if (count > capacity_ - active_slot_->token_len) {
      set_err("Context capacity exceeded (" + std::to_string(int64_t(active_slot_->token_len) + count) +
              " > " + std::to_string(capacity_) + ")");
      return false;
    }

    active_slot_->draft_len = 0;
    if (count > 1) active_slot_->reset_mtp_stats();
    // Single-token pure text fast decode path (zero vector allocation!)
    if (count == 1 && num_images == 0 && pos3_opt == nullptr) {
      const int32_t rp = active_slot_->next_rope_pos;
      if (!decode_one_fast(active_slot_, token_ids[0], rp, rp, rp,
                           nullptr, out_next_token, out_logits_opt)) {
        return false;
      }
      active_slot_->next_rope_pos = rp + 1;
      return true;
    }

    // Build image span map: token index in [0, count) -> pointer to BF16 image row
    struct ImgSpan {
      int start;
      int end;
      const uint16_t* base;
    };
    std::vector<ImgSpan> spans;
    spans.reserve(static_cast<size_t>(std::max(0, num_images)));
    size_t img_row_cursor = 0;
    for (int i = 0; i < num_images; ++i) {
      int off = img_offsets[i];
      int cnt = img_counts[i];
      if (off < 0 || cnt < 0 || cnt > count - off) {
        set_err("Image span out of token bounds");
        return false;
      }
      spans.push_back({off, off + cnt, img_embeds_bf16 + img_row_cursor * hidden_size_});
      img_row_cursor += static_cast<size_t>(cnt);
    }
    auto img_row_for = [&](int tok_idx) -> const uint16_t* {
      for (const auto& sp : spans) {
        if (tok_idx >= sp.start && tok_idx < sp.end) {
          return sp.base + static_cast<size_t>(tok_idx - sp.start) * hidden_size_;
        }
      }
      return nullptr;
    };
    auto get_pos3 = [&](int tok_idx, int32_t& pt, int32_t& ph, int32_t& pw) {
      if (pos3_opt) {
        pt = pos3_opt[0 * count + tok_idx];
        ph = pos3_opt[1 * count + tok_idx];
        pw = pos3_opt[2 * count + tok_idx];
      } else {
        int32_t p = active_slot_->token_len + tok_idx;
        pt = ph = pw = p;
      }
    };

    // Reserve once for every GDN/FA chunk and the first decode step.
    const int target = choose_kv_target(active_slot_->token_len + count, capacity_, windows_);
    if (target < 0 || !grow_slot_kv(active_slot_, target)) return false;
    // Plan batched prefill chunks via 1D DP
    std::vector<int> chunks = plan_prefill_chunks_dp(count, pf_lens_);
    // Zero rows are neutral for a cold GDN (zero conv and recurrent
    // history, no projection bias). Never insert them into a warm slot.
    // Compare one rounded-up bucket with the exact DP + scalar tail.
    if (active_slot_->token_len == 0 && count > 1 && !std::getenv("CV_Q38F_NO_PAD")) {
      int exact = 0;
      for (int n : chunks) exact += n;
      int upper = max_pf_len_ + 1;
      for (int n : pf_lens_) if (n >= count) upper = std::min(upper, n);
      const int launches = static_cast<int>(chunks.size()) + count - exact;
      if (upper > count && upper <= max_pf_len_ && upper <= target &&
          upper - count < 200 * (launches - 1) && upper - count <= 32 + count / 4) {
        chunks = {upper};
      }
    }
    int consumed = 0;
    const int base_rope_pos = active_slot_->next_rope_pos;
    for (size_t ci = 0; ci < chunks.size(); ++ci) {
      const int L = chunks[ci];
      const int pad = std::max(0, consumed + L - count);
      const bool is_last_overall = (consumed + L - pad == count);
      if (!prefill_chunk(active_slot_, token_ids + consumed, L, consumed, count,
                         pos3_opt, base_rope_pos + consumed, img_row_for,
                         is_last_overall ? out_next_token : nullptr,
                         is_last_overall ? out_logits_opt : nullptr, 0, nullptr, pad)) {
        return false;
      }
      consumed += L - pad;
    }

    // Remaining 0..3 exact tokens via fast L=1 decode steps
    while (consumed < count) {
      const bool is_last = (consumed + 1 == count);
      int32_t pt = 0, ph = 0, pw = 0;
      if (pos3_opt) {
        get_pos3(consumed, pt, ph, pw);
      } else {
        pt = ph = pw = base_rope_pos + consumed;
      }
      const uint16_t* img_row = img_row_for(consumed);
      int dummy_tok = -1;
      if (!decode_one_fast(active_slot_, token_ids[consumed], pt, ph, pw, img_row,
                           is_last ? out_next_token : &dummy_tok,
                           is_last ? out_logits_opt : nullptr,
                           /*run_lm_head=*/is_last)) {
        return false;
      }
      consumed += 1;
    }
    if (pos3_opt) {
      int32_t max_p = active_slot_->next_rope_pos - 1;
      for (int i = 0; i < 3 * count; ++i) {
        if (pos3_opt[i] > max_p) max_p = pos3_opt[i];
      }
      active_slot_->next_rope_pos = max_p + 1;
    } else {
      active_slot_->next_rope_pos = base_rope_pos + count;
    }
    return true;
  }

  bool step_batch(const int* ids, const int32_t* tokens, int n, int* next, float* logits) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fault_ || !ids || !tokens || !next || n < 1 || n > 4) {
      set_err("Invalid decode batch");
      return false;
    }
    SessionSlot* rows[4]{};
    int windows[4]{};
    for (int i = 0; i < n; ++i) {
      const auto it = slots_.find(ids[i]);
      if (it == slots_.end() || std::find(ids, ids + i, ids[i]) != ids + i ||
          tokens[i] < 0 || tokens[i] >= vocab_size_ || it->second->token_len >= capacity_) {
        set_err("Invalid, duplicate, or full decode slot");
        return false;
      }
      rows[i] = it->second.get();
      windows[i] = pick_window(rows[i]->token_len + 1, windows_);
      if (windows[i] < 0) return false;
    }
    for (int i = 0; i < n; ++i)
      if (!grow_slot_kv(rows[i], windows[i])) return false;

    if (n == 1 || !batch_fa_.info) {
      for (int i = 0; i < n; ++i) {
        int pos = rows[i]->next_rope_pos;
        if (!decode_one_fast(rows[i], tokens[i], pos, pos, pos, nullptr, next + i,
                             logits ? logits + i * vocab_size_ : nullptr)) return false;
        rows[i]->draft_len = 0;
        ++rows[i]->next_rope_pos;
      }
      return true;
    }

    const int b = n == 2 ? 2 : 4;
    const auto& nets = batch_nets_[b / 2 - 1];
    const size_t qbytes = qdim_ * sizeof(uint16_t);
    // Borrow prefill scratch under the engine lock. Each FA has its own window and mask.
    auto* x = static_cast<uint16_t*>(pf_x_a_.mapped);
    auto* cos = static_cast<uint16_t*>(pf_cos_.mapped);
    auto* sin = static_cast<uint16_t*>(pf_sin_.mapped);
    for (int i = 0; i < n; ++i) {
      embed_.lookup_bf16(tokens[i], x + i * hidden_size_);
      int p = rows[i]->next_rope_pos;
      mrope_.compute_3d_bf16(p, p, p, cos + i * rot_dim_, sin + i * rot_dim_);
      auto* mask = static_cast<uint16_t*>(batch_masks_.mapped) + i * windows_.back();
      std::fill_n(mask, rows[i]->token_len + 1, 0);
      std::fill(mask + rows[i]->token_len + 1, mask + windows[i], f32_to_bf16(-10000.f));
    }
    if (n < b) {
      std::fill_n(x + n * hidden_size_, hidden_size_, 0);
      std::fill_n(cos + n * rot_dim_, rot_dim_, 0);
      std::fill_n(sin + n * rot_dim_, rot_dim_, 0);
      std::memset(static_cast<uint8_t*>(pf_fa_out_.mapped) + n * qbytes, 0, qbytes);
    }
    cpu_wc_barrier();
    IonBuf *cur = &pf_x_a_, *dst = &pf_x_b_;
    IonBuf *gate = &pf_fa_gate_, *next_gate = &pf_fa_gate_next_;
    auto launch = [&](const NetRef& net, bm_tensor_t* in, int ni, bm_tensor_t* out, int no) {
      if (bmrt_launch_tensor_ex(bmrt_, net.name.c_str(), in, ni, out, no, true, false)) return true;
      bm_thread_sync(bm_);
      set_err("Batch launch failed: " + net.name);
      return false;
    };
    for (int s = 0; s <= num_stages_; ++s) {
      bm_tensor_t in[21]{}, out[15]{};
      int ni = 0, no = 0;
      set_bf16_tensor(in[ni++], cur->view(), {1, b, hidden_size_});
      set_bf16_tensor(out[no++], dst->view(), {1, b, hidden_size_});
      if (s) {
        set_bf16_tensor(in[ni++], pf_fa_out_.view(), {1, b, qdim_});
        set_bf16_tensor(in[ni++], gate->view(), {1, b, qdim_});
      }
      if (s == num_stages_) {
        if (!launch(nets[s], in, ni, out, no)) return false;
        std::swap(cur, dst);
        break;
      }
      set_bf16_tensor(in[ni++], pf_cos_.view(), {1, b, 1, rot_dim_});
      set_bf16_tensor(in[ni++], pf_sin_.view(), {1, b, 1, rot_dim_});
      set_bf16_tensor(out[no++], pf_fa_q_.view(), {1, b, num_q_heads_, attn_head_dim_});
      set_bf16_tensor(out[no++], next_gate->view(), {1, b, qdim_});
      for (int i = 0; i < b; ++i) {
        auto* r = rows[i];
        // The fourth row of a three-way step binds only private throwaway buffers.
        auto conv = [&](bool write) {
          if (!r) return pad_.view(write ? conv_stage_bytes_ : 0, conv_stage_bytes_);
          return (r->conv_parity != write ? r->conv_b : r->conv_a)[s].view();
        };
        set_bf16_tensor(in[ni++], conv(false), {3, conv_kernel_, conv_dim_});
        set_bf16_tensor(out[no++], conv(true), {3, conv_kernel_, conv_dim_});
        for (int j = 0; j < 3; ++j) {
          auto mem = r ? r->rec[s*3+j].view()
                       : pad_.view(2*conv_stage_bytes_ + j*rec_layer_bytes_, rec_layer_bytes_);
          set_bf16_tensor(in[ni++], mem, {1, num_v_heads_, head_v_dim_, head_v_dim_});
        }
        for (int v = 0; v < 2; ++v) {
          auto mem = r ? (v ? r->hv : r->hk)[s].view(r->token_len * kv_row_bytes_, kv_row_bytes_)
                       : pad_.view(2*conv_stage_bytes_ + 3*rec_layer_bytes_ + v*kv_row_bytes_, kv_row_bytes_);
          set_bf16_tensor(out[no++], mem, {1, 1, num_kv_heads_, attn_head_dim_});
        }
      }
      if (!launch(nets[s], in, ni, out, no)) return false;
      std::swap(cur, dst);
      std::swap(gate, next_gate);
      for (int i = 0; i < n; ++i) {
        const int w = windows[i];
        const size_t bytes = w * kv_row_bytes_;
        bm_tensor_t args[4]{}, fa{};
        set_bf16_tensor(args[0], pf_fa_q_.view(i*qbytes, qbytes), {1, 1, num_q_heads_, attn_head_dim_});
        set_bf16_tensor(args[1], rows[i]->hk[s].view(0, bytes), {1, w, num_kv_heads_, attn_head_dim_});
        set_bf16_tensor(args[2], rows[i]->hv[s].view(0, bytes), {1, w, num_kv_heads_, attn_head_dim_});
        set_bf16_tensor(args[3], batch_masks_.view(i*windows_.back()*2, w*2), {1, 1, 1, w});
        set_bf16_tensor(fa, pf_fa_out_.view(i*qbytes, qbytes), {1, 1, qdim_});
        if (!launch(batch_fa_, args, 4, &fa, 1)) return false;
      }
    }
    if (!run_lm_head(cur->view(), next, logits, b, n)) return false;
    for (int i = 0; i < n; ++i) {
      // Resume speculation from this row's final target residual only.
      // No draft KV was produced for the intervening batched steps.
      const size_t bytes = hidden_size_ * sizeof(uint16_t);
      if (!copy(rows[i]->hidden.view(), cur->view(i * bytes, bytes), bytes)) {
        bm_thread_sync(bm_);
        return false;
      }
    }
    // The next prefill or decode may immediately overwrite cur.
    if (bm_thread_sync(bm_) != BM_SUCCESS) {
      set_err("Failed to commit batch hidden states");
      return false;
    }
    for (int i = 0; i < n; ++i) {
      rows[i]->hidden_valid = true;
      rows[i]->draft_len = 0;
      ++rows[i]->token_len;
      ++rows[i]->next_rope_pos;
      rows[i]->conv_parity = !rows[i]->conv_parity;
      rows[i]->last_next_token = next[i];
    }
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

  bool snapshot_save(uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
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
    if (bm_thread_sync(bm_) != BM_SUCCESS) {
      set_err("bm_thread_sync failed before snapshot_save");
      return false;
    }
    SnapHeader hdr{};
    hdr.magic = kSnapMagic;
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
    for (int i = 0; i < num_lin_; ++i) {
      if (bm_memcpy_d2s_partial(bm_, dst + off, active_slot_->rec[i].mem,
                                static_cast<unsigned int>(rec_layer_bytes_)) != BM_SUCCESS) {
        set_err("snapshot_save rec d2s failed");
        return false;
      }
      off += rec_layer_bytes_;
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

  bool snapshot_restore(const uint8_t* src, size_t bytes) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!active_slot_ || !src || bytes < sizeof(SnapHeader)) {
      set_err("Invalid snapshot blob");
      return false;
    }
    SnapHeader hdr{};
    std::memcpy(&hdr, src, sizeof(hdr));
    if (hdr.magic != kSnapMagic || hdr.version != kSnapVersion ||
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
      if (!grow_slot_kv(active_slot_, want_win)) return false;
    }

    active_slot_->conv_parity = false;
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
    for (int i = 0; i < num_lin_; ++i) {
      if (bm_memcpy_s2d_partial(bm_, active_slot_->rec[i].mem,
                                const_cast<uint8_t*>(src + off),
                                static_cast<unsigned int>(rec_layer_bytes_)) != BM_SUCCESS) {
        set_err("snapshot_restore rec s2d failed");
        return false;
      }
      off += rec_layer_bytes_;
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
    active_slot_->hidden_valid = false;
    active_slot_->draft_len = 0;
    active_slot_->reset_mtp_stats();
    dec_mask_slot_id_ = -1;
    return true;
  }

  int speculate(int seed, int k, int* predictions) {
    std::lock_guard<std::mutex> lk(mu_);
    auto* s = active_slot_;
    if (!s || !predictions || seed < 0 || seed >= vocab_size_ || k < 1 || k > 3 ||
        s->token_len >= capacity_ || fault_) {
      set_err("Invalid speculative batch or failed engine");
      return -1;
    }
    // A restored prefix contains the next token, but no draft hidden state.
    // A single ordinary step both primes it and handles short capacity tails,
    // long-context cutoff (pos >= mtp_max_pos_), and low-acceptance cooldown.
    const int pos = s->token_len, rp = s->next_rope_pos;
    auto fallback_decode_one = [&]() -> int {
      s->draft_len = 0;
      if (!decode_one_fast(s, seed, rp, rp, rp, nullptr, predictions, nullptr)) {
        fault_ = true;
        return -1;
      }
      ++s->next_rope_pos;
      return 1;
    };
    if (!s->hidden_valid || capacity_ - pos < 4) {
      return fallback_decode_one();
    }
    if (mtp_max_pos_ >= 0 && pos >= mtp_max_pos_) {
      return fallback_decode_one();
    }
    if (mtp_adaptive_ && s->mtp_cooldown > 0) {
      --s->mtp_cooldown;
      if (s->mtp_cooldown == 0) s->reset_mtp_stats();
      return fallback_decode_one();
    }
    if (!init_verify() || !grow_slot_kv(s, pick_window(pos + 4, windows_))) return -1;
    int ids[4] = {seed, 0, 0, 0};
    if (s->draft_len + k > draft_window_) s->draft_len = 0;
    for (int j = 0; j < k; ++j) {
      if (!draft_one(s, ids[j], j, &ids[j + 1])) {
        fault_ = true;
        return -1;
      }
    }
    // The weight-bearing projections use a single static four-row bucket.
    // Only the live B=2,3,4 rows participate in the ordered recurrence and FA.
    const int live = k + 1;
    if (!prefill_chunk(s, ids, 4, 0, 4, nullptr, rp, [](int) -> const uint16_t* {
          return nullptr;
        }, nullptr, nullptr, live, predictions)) {
      fault_ = true;
      return -1;
    }
    const int keep = verified_rows(ids, predictions, live);
    if (!commit_verified(s, pos, rp, keep, predictions[keep - 1])) {
      fault_ = true;
      return -1;
    }
    // Retain only the draft KV for the seed. Later guesses used estimated
    // hidden states and must never replace target KV.
    ++s->draft_len;
    if (mtp_adaptive_) {
      const int w = mtp_window_;
      const int idx = s->mtp_hist_head % w;
      s->mtp_hist_acc[idx] = static_cast<uint8_t>(keep - 1);
      s->mtp_hist_k[idx] = static_cast<uint8_t>(k);
      s->mtp_hist_head = (s->mtp_hist_head + 1) % w;
      if (s->mtp_hist_count < w) ++s->mtp_hist_count;
      if (s->mtp_hist_count >= w) {
        int sum_acc = 0, sum_k = 0;
        for (int i = 0; i < w; ++i) {
          sum_acc += s->mtp_hist_acc[i];
          sum_k += s->mtp_hist_k[i];
        }
        if (sum_k > 0 && static_cast<float>(sum_acc) < mtp_min_accept_ * static_cast<float>(sum_k)) {
          if (mtp_cooldown_steps_ > 0) {
            s->mtp_cooldown = mtp_cooldown_steps_;
            s->draft_len = 0;
          }
        }
      }
    }
    return keep;
  }

 private:
  bool copy(const bm_device_mem_t& dst, const bm_device_mem_t& src, size_t bytes) {
    if (bytes > dst.size || bytes > src.size ||
        bm_memcpy_d2d_byte(bm_, dst, 0, src, 0, bytes) != BM_SUCCESS) {
      set_err("Device state copy failed");
      return false;
    }
    return true;
  }

  bool init_verify() {
    if (verify_ready_) return true;
    if (conv_kernel_ != 4 || num_v_heads_ != 48 || num_k_heads_ != 16 ||
        num_q_heads_ != 24 || num_kv_heads_ != 4 || head_v_dim_ != 128 ||
        attn_head_dim_ != 256 || hidden_size_ != 5120 || rot_dim_ != 64 ||
        !net_map_.count("qwen38_mtp_pre") || !net_map_.count("qwen38_mtp_post") ||
        !net_map_.count("qwen38_verify_rec") || max_pf_len_ < 4) {
      set_err("Unsupported MTP architecture");
      return false;
    }
    std::ifstream gain(gain_path_, std::ios::binary);
    if (!gain.read(reinterpret_cast<char*>(seed_gain_.data()), sizeof(seed_gain_)) ||
        gain.peek() != EOF || !std::all_of(seed_gain_.begin(), seed_gain_.end(),
                                         [](float x) { return std::isfinite(x); })) {
      set_err("Missing or invalid mtp_norm.bin");
      return false;
    }
    draft_window_ = pick_window(256, windows_);
    if (draft_window_ < 0) draft_window_ = windows_.front();
    for (auto& lane : checkpoints_) {
      lane.resize(num_lin_);
      for (auto& state : lane) if (!state.alloc(bm_, rec_layer_bytes_)) return false;
    }
    // Even a W64 mask must use an aligned base for every FA invocation.
    mask_stride_ = align_4k(windows_.back() * sizeof(uint16_t));
    if (!draft_next_.alloc(bm_, hidden_size_ * 2) ||
        !verify_masks_.alloc(bm_, 4 * mask_stride_, true, false) ||
        !conv_tmp_.alloc(bm_, conv_stage_bytes_)) return false;
    verify_ready_ = true;
    return true;
  }

  bool fa_row(bm_device_mem_t q, bm_device_mem_t k, bm_device_mem_t v,
              bm_device_mem_t mask, bm_device_mem_t out, int win) {
    bm_tensor_t ins[4]{}, outs[1]{};
    set_bf16_tensor(ins[0], q, {1, 1, 24, 256});
    set_bf16_tensor(ins[1], k, {1, win, 4, 256});
    set_bf16_tensor(ins[2], v, {1, win, 4, 256});
    set_bf16_tensor(ins[3], mask, {1, 1, 1, win});
    set_bf16_tensor(outs[0], out, {1, 1, 6144});
    return bmrt_launch_tensor_ex(bmrt_, pf_fa_.name.c_str(), ins, 4, outs, 1, true, false);
  }

  bool draft_one(SessionSlot* s, int token, int j, int* next) {
    const int t = s->draft_len + j;
    const size_t extent = draft_window_ * kv_row_bytes_;
    if (!s->draft_k.allocated || !s->draft_v.allocated) {
      if (!s->draft_k.alloc(bm_, extent) || !s->draft_v.alloc(bm_, extent)) return false;
    }
    if (!t && (!device_zero(bm_, s->draft_k.view()) || !device_zero(bm_, s->draft_v.view()) ||
               bm_thread_sync(bm_) != BM_SUCCESS)) return false;
    if (!j) {
      // The LM head includes final RMSNorm. Recover the same normalized
      // target state from the saved residual for the first MTP call only.
      // Later calls already receive the normalized MTP output.
      std::array<uint16_t, 5120> row;
      if (bm_memcpy_d2s_partial(bm_, row.data(), s->hidden.mem, sizeof(row)) != BM_SUCCESS) {
        set_err("Failed to read MTP seed");
        return false;
      }
      float ss = 0.f;
      for (auto b : row) {
        const float x = bf16_to_f32(b);
        ss += x * x;
      }
      const float inv = 1.f / std::sqrt(ss / row.size() + 1.e-6f);
      for (size_t i = 0; i < row.size(); ++i) {
        row[i] = f32_to_bf16(bf16_to_f32(row[i]) * inv * seed_gain_[i]);
      }
      if (bm_memcpy_s2d_partial(bm_, draft_next_.mem, row.data(), sizeof(row)) != BM_SUCCESS) {
        set_err("Failed to upload MTP seed");
        return false;
      }
    }
    embed_.lookup_bf16(token, static_cast<uint16_t*>(dec_x_a_.mapped));
    mrope_.compute_1d_bf16(s->next_rope_pos + j, static_cast<uint16_t*>(dec_cos_.mapped),
                           static_cast<uint16_t*>(dec_sin_.mapped));
    dec_mask_slot_id_ = -1;
    prepare_decode_mask(-2, t, draft_window_);
    bm_tensor_t ins[4]{}, outs[5]{};
    set_bf16_tensor(ins[0], dec_x_a_.view(), {1, 1, 5120});
    set_bf16_tensor(ins[1], draft_next_.view(), {1, 1, 5120});
    set_bf16_tensor(ins[2], dec_cos_.view(), {1, 1, 1, 64});
    set_bf16_tensor(ins[3], dec_sin_.view(), {1, 1, 1, 64});
    set_bf16_tensor(outs[0], dec_x_b_.view(), {1, 1, 5120});
    set_bf16_tensor(outs[1], pf_fa_q_.view(0, 12288), {1, 1, 24, 256});
    set_bf16_tensor(outs[2], s->draft_k.view(t * kv_row_bytes_, kv_row_bytes_), {1, 1, 4, 256});
    set_bf16_tensor(outs[3], s->draft_v.view(t * kv_row_bytes_, kv_row_bytes_), {1, 1, 4, 256});
    set_bf16_tensor(outs[4], pf_fa_gate_.view(0, 12288), {1, 1, 6144});
    if (!bmrt_launch_tensor_ex(bmrt_, "qwen38_mtp_pre", ins, 4, outs, 5, true, false) ||
        !fa_row(outs[1].device_mem, s->draft_k.view(), s->draft_v.view(),
                dec_mask_.view(0, draft_window_ * 2), pf_fa_out_.view(0, 12288), draft_window_)) {
      set_err("Draft input projection/attention failed");
      return false;
    }
    ins[0] = outs[0];
    set_bf16_tensor(ins[1], pf_fa_out_.view(0, 12288), {1, 1, 6144});
    ins[2] = outs[4];
    set_bf16_tensor(outs[0], dec_x_a_.view(), {1, 1, 5120});
    set_bf16_tensor(outs[1], draft_next_.view(), {1, 1, 5120});
    if (!bmrt_launch_tensor_ex(bmrt_, "qwen38_mtp_post", ins, 3, outs, 2, true, false)) {
      set_err("Draft output projection failed");
      return false;
    }
    return run_lm_head(dec_x_a_.view(), next, nullptr);
  }

  bool verify_recurrent(SessionSlot* s, int lin, int live) {
    for (int row = 0; row < live; ++row) {
      IonBuf& state = row ? checkpoints_[row - 1][lin] : s->rec[lin];
      if (row) {
        IonBuf& prev = row == 1 ? s->rec[lin] : checkpoints_[row - 2][lin];
        if (bm_thread_sync(bm_) != BM_SUCCESS) return false;
        // A packed gate row is only 96 bytes. Passing an offset of 96
        // to the static recurrent kernel stalled the device on CV84X6.
        // The previous launch has consumed row zero, so reuse its aligned
        // storage. Both buffers are mapped uncached and the rows are disjoint.
        for (auto* buf : {&pf_gdn_g_, &pf_gdn_beta_}) {
          auto* data = static_cast<unsigned char*>(buf->mapped);
          std::memcpy(data, data + row * 96, 96);
        }
        cpu_wc_barrier();
        if (!copy(state.view(), prev.view(), rec_layer_bytes_) ||
            bm_thread_sync(bm_) != BM_SUCCESS) return false;
      }
      bm_tensor_t ins[6]{}, outs[1]{};
      set_bf16_tensor(ins[0], pf_gdn_q_.view(row * 4096, 4096), {1, 2048});
      set_bf16_tensor(ins[1], pf_gdn_k_.view(row * 4096, 4096), {1, 2048});
      set_bf16_tensor(ins[2], pf_gdn_v_.view(row * 12288, 12288), {1, 6144});
      set_bf16_tensor(ins[3], pf_gdn_g_.view(0, 96), {1, 1, 48});
      set_bf16_tensor(ins[4], pf_gdn_beta_.view(0, 96), {1, 1, 48});
      set_bf16_tensor(ins[5], state.view(), {1, 48, 128, 128});
      set_bf16_tensor(outs[0], pf_gdn_core_.view(row * 12288, 12288), {1, 1, 48, 128});
      if (!bmrt_launch_tensor_ex(bmrt_, "qwen38_verify_rec", ins, 6, outs, 1, true, false)) {
        set_err("Verifier recurrence failed");
        return false;
      }
    }
    return true;
  }

  bool commit_verified(SessionSlot* s, int pos, int rp, int keep, int next) {
    if (keep > 1) std::swap(s->rec, checkpoints_[keep - 2]);
    if (keep < 4) {
      // The L=4 convolution output is exactly the four new projected rows.
      // Splice the retained suffix of the old history with the accepted prefix.
      const size_t row = conv_dim_ * sizeof(uint16_t);
      auto& old = s->conv_parity ? s->conv_b : s->conv_a;
      auto& fresh = s->conv_parity ? s->conv_a : s->conv_b;
      for (int i = 0; i < num_stages_; ++i) {
        for (int j = 0; j < 3; ++j) {
          const size_t off = j * 4 * row, left = (4 - keep) * row;
          if (!copy(conv_tmp_.view(off), old[i].view(off + keep * row), left) ||
              !copy(conv_tmp_.view(off + left), fresh[i].view(off), keep * row)) return false;
        }
        // The next stage will overwrite fresh[i] as scratch. Its contents
        // are still a source for the asynchronous D2D copies above.
        if (bm_thread_sync(bm_) != BM_SUCCESS) {
          set_err("Failed to retire MTP convolution history copies");
          return false;
        }
        std::swap(fresh[i], conv_tmp_);
      }
      if (!zero_kv_tail(s, pos + keep, pos + 4)) return false;
    }
    size_t row = hidden_size_ * sizeof(uint16_t);
    if (!copy(s->hidden.view(), verify_output_->view((keep - 1) * row, row), row) ||
        bm_thread_sync(bm_) != BM_SUCCESS) return false;
    s->token_len = pos + keep;
    s->next_rope_pos = rp + keep;
    s->last_next_token = next;
    s->conv_parity = !s->conv_parity;
    dec_mask_slot_id_ = -1;
    return true;
  }

  int create_slot_locked() {
    auto slot = std::make_unique<SessionSlot>();
    slot->id = next_slot_id_++;
    slot->rec.resize(num_lin_);
    slot->conv_a.resize(num_stages_);
    slot->conv_b.resize(num_stages_);
    if (!slot->hidden.alloc(bm_, hidden_size_ * 2)) return -1;
    slot->hk.resize(num_fa_);
    slot->hv.resize(num_fa_);

    for (int i = 0; i < num_lin_; ++i) {
      if (!slot->rec[i].alloc(bm_, rec_layer_bytes_)) return -1;
    }
    for (int s = 0; s < num_stages_; ++s) {
      if (!slot->conv_a[s].alloc(bm_, conv_stage_bytes_) ||
          !slot->conv_b[s].alloc(bm_, conv_stage_bytes_)) {
        return -1;
      }
    }
    if (!grow_slot_kv(slot.get(), windows_.front())) return -1;
    if (!zero_slot_states(slot.get(), /*zero_kv_all=*/false)) return -1;

    int id = slot->id;
    slots_[id] = std::move(slot);
    return id;
  }

  bool discover_architecture(int req_capacity) {
    auto find_req = [&](const std::string& name, NetRef& out) -> bool {
      auto it = net_map_.find(name);
      if (it == net_map_.end() || !it->second) {
        set_err("Missing required network: " + name);
        return false;
      }
      out = {name, it->second};
      return true;
    };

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
    vocab_size_ = logits_chunk_ * 4;
    lm_am_val_dtype_ = lm_head_.info->output_dtypes[4];
    lm_am_idx_dtype_ = lm_head_.info->output_dtypes[5];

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

    // Explicit-mask FA configs grouped by mk
    fa_mask_mqs_by_mk_.clear();
    max_pf_mask_bytes_ = 0;
    for (int i = 0; i < pf_fa_.info->stage_num; ++i) {
      int mq = pf_fa_.info->stages[i].input_shapes[0].dims[1];
      int mk = pf_fa_.info->stages[i].input_shapes[1].dims[1];
      fa_mask_mqs_by_mk_[mk].push_back(mq);
      size_t mb = static_cast<size_t>(mq) * static_cast<size_t>(mk) * sizeof(uint16_t);
      if (mb > max_pf_mask_bytes_) max_pf_mask_bytes_ = mb;
    }
    for (auto& kv : fa_mask_mqs_by_mk_) {
      std::sort(kv.second.begin(), kv.second.end(), std::greater<int>());
    }

    if (net_map_.count("qwen38_cb_fa")) {
      if (!find_req("qwen38_cb_fa", batch_fa_) || max_pf_len_ < 4) return false;
      for (int b : {2, 4}) {
        auto& nets = batch_nets_[b / 2 - 1];
        nets.resize(num_stages_ + 2);
        const auto suffix = "_b" + std::to_string(b);
        for (int s = 0; s <= num_stages_; ++s)
          if (!find_req("qwen38_cb_" + std::to_string(s) + suffix, nets[s])) return false;
        if (!find_req("qwen38_cb_lm" + suffix, nets.back()) ||
            !valid_lm_head(nets.back().info, b, hidden_size_, logits_chunk_) ||
            nets.back().info->output_dtypes[4] != lm_am_val_dtype_ ||
            nets.back().info->output_dtypes[5] != lm_am_idx_dtype_) return false;
      }
    }

    // Compute exact per-unit byte sizes
    rec_layer_bytes_ = static_cast<size_t>(num_v_heads_) * head_v_dim_ * head_v_dim_ * sizeof(uint16_t);
    conv_stage_bytes_ = 3u * static_cast<size_t>(conv_kernel_) * conv_dim_ * sizeof(uint16_t);
    kv_row_bytes_ = static_cast<size_t>(num_kv_heads_) * attn_head_dim_ * sizeof(uint16_t);
    return true;
  }

  bool alloc_shared_scratch() {
    const size_t h_b = static_cast<size_t>(hidden_size_) * sizeof(uint16_t);
    const size_t max_l = static_cast<size_t>(std::max(1, max_pf_len_));
    const size_t rot_b = static_cast<size_t>(rot_dim_) * sizeof(uint16_t);

    // Decode / shared CPU->TPU WC-mapped inputs
    if (!dec_x_a_.alloc(bm_, h_b, true, false) ||
        !dec_x_b_.alloc(bm_, h_b, false, false) ||
        !dec_qg_.alloc(bm_, static_cast<size_t>(2 * qdim_) * sizeof(uint16_t), false, false) ||
        !dec_cos_.alloc(bm_, rot_b, true, false) ||
        !dec_sin_.alloc(bm_, rot_b, true, false) ||
        !dec_mask_.alloc(bm_, static_cast<size_t>(windows_.back()) * sizeof(uint16_t), true, false)) {
      return false;
    }

    const size_t rows = batch_fa_.info ? 4 : 1;
    if (batch_fa_.info &&
        (!batch_masks_.alloc(bm_, rows * windows_.back() * sizeof(uint16_t), true) ||
         !pf_fa_gate_next_.alloc(bm_, rows * qdim_ * sizeof(uint16_t)) ||
         !pad_.alloc(bm_, 2*conv_stage_bytes_ + 3*rec_layer_bytes_ + 2*kv_row_bytes_) ||
         !device_zero(bm_, pad_.mem) || bm_thread_sync(bm_) != BM_SUCCESS)) return false;

    // lm_head cached-mapped outputs (4 logit slabs + 4-elem ArgMax vals & idxs)
    for (int i = 0; i < 4; ++i) {
      if (!lm_logits_[i].alloc(bm_, rows * static_cast<size_t>(logits_chunk_) * sizeof(uint16_t), true, true)) {
        return false;
      }
    }
    if (!lm_am_vals_.alloc(bm_, rows * 4u * dtype_bytes(lm_am_val_dtype_), true, true) ||
        !lm_am_idxs_.alloc(bm_, rows * 4u * dtype_bytes(lm_am_idx_dtype_), true, true)) {
      return false;
    }

    // Batched Prefill scratch (reused across all layers & sessions)
    if (max_pf_len_ > 0) {
      const size_t kdim = static_cast<size_t>(num_k_heads_) * head_v_dim_;
      const size_t vdim = static_cast<size_t>(num_v_heads_) * head_v_dim_;
      if (!pf_x_a_.alloc(bm_, max_l * h_b, true, false) ||
          !pf_x_b_.alloc(bm_, max_l * h_b, false, false) ||
          !pf_cos_.alloc(bm_, max_l * rot_b, true, false) ||
          !pf_sin_.alloc(bm_, max_l * rot_b, true, false) ||
          !pf_gdn_q_.alloc(bm_, max_l * kdim * sizeof(uint16_t), false, false) ||
          !pf_gdn_k_.alloc(bm_, max_l * kdim * sizeof(uint16_t), false, false) ||
          !pf_gdn_v_.alloc(bm_, max_l * vdim * sizeof(uint16_t), false, false) ||
          !pf_gdn_g_.alloc(bm_, max_l * num_v_heads_ * sizeof(uint16_t), true, false) ||
          !pf_gdn_beta_.alloc(bm_, max_l * num_v_heads_ * sizeof(uint16_t), true, false) ||
          !pf_gdn_z_.alloc(bm_, max_l * vdim * sizeof(uint16_t), false, false) ||
          !pf_gdn_core_.alloc(bm_, max_l * vdim * sizeof(uint16_t), false, false) ||
          !pf_rec_tmp_.alloc(bm_, rec_layer_bytes_, false, false) ||
          !pf_fa_q_.alloc(bm_, max_l * qdim_ * sizeof(uint16_t), false, false) ||
          !pf_fa_gate_.alloc(bm_, max_l * qdim_ * sizeof(uint16_t), false, false) ||
          !pf_fa_out_.alloc(bm_, max_l * qdim_ * sizeof(uint16_t), batch_fa_.info != nullptr, false)) {
        return false;
      }
      if (max_pf_mask_bytes_ > 0 && !pf_mask_.alloc(bm_, max_pf_mask_bytes_, true, false)) {
        return false;
      }
      // Upload GDN static Schur-Apply constants per unique chunk size C
      for (const auto& kv : gdn_chunk_by_len_) {
        int C = kv.second;
        if (gdn_dev_consts_.count(C)) continue;
        GdnConstsBf16 gc;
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
    }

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
          bm_thread_sync(bm_) != BM_SUCCESS) {
        set_err("Failed zeroing ViT scratch ION buffers");
        return false;
      }
    }
    return true;
  }

  void free_shared_scratch() {
    dec_x_a_.free();
    dec_x_b_.free();
    dec_qg_.free();
    dec_cos_.free();
    dec_sin_.free();
    dec_mask_.free();
    batch_masks_.free();
    pad_.free();
    pf_fa_gate_next_.free();
    for (int i = 0; i < 4; ++i) lm_logits_[i].free();
    lm_am_vals_.free();
    lm_am_idxs_.free();
    pf_x_a_.free();
    pf_x_b_.free();
    pf_cos_.free();
    pf_sin_.free();
    pf_gdn_q_.free();
    pf_gdn_k_.free();
    pf_gdn_v_.free();
    pf_gdn_g_.free();
    pf_gdn_beta_.free();
    pf_gdn_z_.free();
    pf_gdn_core_.free();
    pf_rec_tmp_.free();
    pf_fa_q_.free();
    pf_fa_gate_.free();
    pf_fa_out_.free();
    pf_mask_.free();
    gdn_dev_consts_.clear();
    vit_in_px_.free();
    vit_in_pid_.free();
    vit_in_pidx_.free();
    vit_in_pw_.free();
    vit_in_mask_.free();
    vit_out_.free();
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
        if (bm_thread_sync(bm_) != BM_SUCCESS) {
          set_err("bm_thread_sync failed after KV tail zero");
          return false;
        }
      }
    }
    return true;
  }

  bool zero_slot_states(SessionSlot* slot, bool zero_kv_all) {
    int pending = 0;
    for (int i = 0; i < num_lin_; ++i) {
      if (!device_zero(bm_, slot->rec[i].view())) {
        set_err("Zeroing rec state failed");
        return false;
      }
      if (++pending >= 8) {
        if (bm_thread_sync(bm_) != BM_SUCCESS) return false;
        pending = 0;
      }
    }
    for (int s = 0; s < num_stages_; ++s) {
      if (!device_zero(bm_, slot->conv_a[s].view()) ||
          !device_zero(bm_, slot->conv_b[s].view())) {
        set_err("Zeroing conv state failed");
        return false;
      }
      pending += 2;
      if (pending >= 8) {
        if (bm_thread_sync(bm_) != BM_SUCCESS) return false;
        pending = 0;
      }
    }
    if (pending > 0 && bm_thread_sync(bm_) != BM_SUCCESS) return false;
    if (zero_kv_all && slot->kv_cap > 0) {
      return zero_kv_tail(slot, 0, slot->kv_cap);
    }
    return true;
  }

  bool grow_slot_kv(SessionSlot* slot, int new_cap) {
    if (new_cap <= slot->kv_cap) return true;
    const size_t new_bytes = static_cast<size_t>(new_cap) * kv_row_bytes_;
    const int keep_rows = slot->token_len;
    const size_t keep_bytes = static_cast<size_t>(keep_rows) * kv_row_bytes_;

    // At 98K -> 128K, allocating two full sets costs >14 GiB before
    // weights. Replace one FA layer at a time. On error the advertised
    // capacity remains the old lower bound, and all live rows are intact.
    if (bm_thread_sync(bm_) != BM_SUCCESS) return false;
    for (int f = 0; f < num_fa_; ++f) {
      IonBuf key, value;
      auto& old_k = slot->hk[f];
      auto& old_v = slot->hv[f];
      const bool reuse = old_k.logical_bytes >= new_bytes && old_v.logical_bytes >= new_bytes;
      if (!reuse) {
        if (!key.alloc(bm_, new_bytes) || !value.alloc(bm_, new_bytes)) return false;
        if (keep_bytes && (!copy(key.view(), old_k.view(), keep_bytes) ||
                           !copy(value.view(), old_v.view(), keep_bytes))) {
          bm_thread_sync(bm_);
          return false;
        }
      }
      const size_t tail = new_bytes - keep_bytes;
      const bool cleared = device_zero(bm_, (reuse ? old_k : key).view(keep_bytes, tail)) &&
                           device_zero(bm_, (reuse ? old_v : value).view(keep_bytes, tail));
      if (bm_thread_sync(bm_) != BM_SUCCESS || !cleared) {
        set_err("Failed to clear KV tail during growth");
        return false;
      }
      if (!reuse) {
        old_k = std::move(key);
        old_v = std::move(value);
      }
    }
    slot->kv_cap = new_cap;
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

  bool run_lm_head(const bm_device_mem_t& hidden_1xH, int* out_next_token, float* out_logits_opt,
                   int batch = 1, int active = 1) {
    bm_tensor_t in[1]{};
    bm_tensor_t outs[6]{};
    set_bf16_tensor(in[0], hidden_1xH, {1, batch, hidden_size_});
    for (int i = 0; i < 4; ++i) {
      set_bf16_tensor(outs[i], lm_logits_[i].view(), {batch, logits_chunk_});
    }
    outs[4].dtype = lm_am_val_dtype_;
    outs[4].st_mode = BM_STORE_1N;
    outs[4].device_mem = lm_am_vals_.view();
    outs[4].shape.num_dims = 2;
    outs[4].shape.dims[0] = batch;
    outs[4].shape.dims[1] = 4;
    outs[5].dtype = lm_am_idx_dtype_;
    outs[5].st_mode = BM_STORE_1N;
    outs[5].device_mem = lm_am_idxs_.view();
    outs[5].shape.num_dims = 2;
    outs[5].shape.dims[0] = batch;
    outs[5].shape.dims[1] = 4;

    const NetRef& lm = batch == 1 ? lm_head_ : batch_nets_[batch / 2 - 1].back();
    if (!bmrt_launch_tensor_ex(bmrt_, lm.name.c_str(), in, 1, outs, 6, true, false)) {
      set_err("bmrt_launch_tensor_ex failed for " + lm.name);
      return false;
    }
    if (bm_thread_sync(bm_) != BM_SUCCESS) {
      set_err("bm_thread_sync failed after " + lm.name);
      return false;
    }

    // Read only the four per-core winners per row on the greedy path.
    bm_mem_invalidate_partial_device_mem(bm_, &lm_am_vals_.mem, 0,
                                         static_cast<unsigned int>(lm_am_vals_.logical_bytes));
    bm_mem_invalidate_partial_device_mem(bm_, &lm_am_idxs_.mem, 0,
                                         static_cast<unsigned int>(lm_am_idxs_.logical_bytes));
    for (int row = 0; row < active; ++row) {
      int best_tok = 0;
      float best_val = -std::numeric_limits<float>::infinity();
      for (int c = 0; c < 4; ++c) {
        float v = 0.0f;
        if (lm_am_val_dtype_ == BM_FLOAT32) {
          v = static_cast<const float*>(lm_am_vals_.mapped)[row * 4 + c];
        } else {
          v = bf16_to_f32(static_cast<const uint16_t*>(lm_am_vals_.mapped)[row * 4 + c]);
        }
        int local_idx = 0;
        if (lm_am_idx_dtype_ == BM_FLOAT32) {
          const auto* idxf = static_cast<const float*>(lm_am_idxs_.mapped);
          local_idx = static_cast<int>(idxf[row * 4 + c]);
        } else {
          const auto* idxi = static_cast<const int32_t*>(lm_am_idxs_.mapped);
          local_idx = idxi[row * 4 + c];
        }
        if (v > best_val) {
          best_val = v;
          best_tok = c * logits_chunk_ + local_idx;
        }
      }
      if (out_next_token) out_next_token[row] = best_tok;
    }
    if (out_logits_opt) {
      for (int c = 0; c < 4; ++c) {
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

  bool decode_one_fast(SessionSlot* slot, int32_t token_id,
                       int32_t pt, int32_t ph, int32_t pw,
                       const uint16_t* img_row_bf16,
                       int* out_next_token, float* out_logits_opt,
                       bool run_lm = true) {
    const int pos = slot->token_len;
    const int win = pick_window(pos + 1, windows_);
    if (win < 0) {
      set_err("Decode position exceeds compiled KV windows");
      return false;
    }
    if (slot->kv_cap < win) {
      if (!grow_slot_kv(slot, win)) return false;
      dec_mask_slot_id_ = -1;
    }

    // 1. CPU W8 embedding unpack (or splice image token) + CPU M-RoPE into WC-mapped ION
    auto* x_dst = static_cast<uint16_t*>(dec_x_a_.mapped);
    if (img_row_bf16) {
      std::memcpy(x_dst, img_row_bf16, static_cast<size_t>(hidden_size_) * sizeof(uint16_t));
    } else {
      embed_.lookup_bf16(token_id, x_dst);
    }
    mrope_.compute_3d_bf16(pt, ph, pw, static_cast<uint16_t*>(dec_cos_.mapped),
                           static_cast<uint16_t*>(dec_sin_.mapped));
    prepare_decode_mask(slot->id, pos, win);
    // prepare_decode_mask already executes cpu_wc_barrier()

    auto& conv_in = slot->conv_parity ? slot->conv_b : slot->conv_a;
    auto& conv_out = slot->conv_parity ? slot->conv_a : slot->conv_b;
    const size_t kv_off = static_cast<size_t>(pos) * kv_row_bytes_;

    // 2. Launch qwen35_shift_head (L0..L2 GDN + L3_PreFA -> writes k3/v3 directly into hk[0][pos])
    {
      bm_tensor_t ins[7]{};
      bm_tensor_t outs[5]{};
      set_bf16_tensor(ins[0], dec_x_a_.view(), {1, 1, hidden_size_});
      set_bf16_tensor(ins[1], conv_in[0].view(), {3, conv_kernel_, conv_dim_});
      set_bf16_tensor(ins[2], slot->rec[0].view(), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[3], slot->rec[1].view(), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[4], slot->rec[2].view(), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[5], dec_cos_.view(), {1, 1, 1, rot_dim_});
      set_bf16_tensor(ins[6], dec_sin_.view(), {1, 1, 1, rot_dim_});

      set_bf16_tensor(outs[0], dec_x_b_.view(), {1, 1, hidden_size_});
      set_bf16_tensor(outs[1], conv_out[0].view(), {3, conv_kernel_, conv_dim_});
      set_bf16_tensor(outs[2], dec_qg_.view(), {1, 1, 2 * qdim_});
      set_bf16_tensor(outs[3], slot->hk[0].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(outs[4], slot->hv[0].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});

      if (!bmrt_launch_tensor_ex(bmrt_, shift_head_.name.c_str(), ins, 7, outs, 5, true, false)) {
        set_err("bmrt_launch_tensor_ex failed for qwen35_shift_head");
        return false;
      }
    }

    // 3. Launch qwen35_shift_stage_{0..S-2} (Zero-Concat FA mk=win + 3 GDN + next PreFA)
    IonBuf* cur_x = &dec_x_b_;
    IonBuf* nxt_x = &dec_x_a_;
    const size_t win_kv_bytes = static_cast<size_t>(win) * kv_row_bytes_;
    const size_t win_mask_bytes = static_cast<size_t>(win) * sizeof(uint16_t);
    for (int s = 0; s < num_stages_ - 1; ++s) {
      const int rec_base = (s + 1) * 3;
      bm_tensor_t ins[11]{};
      bm_tensor_t outs[5]{};
      set_bf16_tensor(ins[0], cur_x->view(), {1, 1, hidden_size_});
      set_bf16_tensor(ins[1], dec_qg_.view(), {1, 1, 2 * qdim_});
      set_bf16_tensor(ins[2], slot->hk[s].view(0, win_kv_bytes), {1, win, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(ins[3], slot->hv[s].view(0, win_kv_bytes), {1, win, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(ins[4], dec_mask_.view(0, win_mask_bytes), {1, 1, 1, win});
      set_bf16_tensor(ins[5], conv_in[s + 1].view(), {3, conv_kernel_, conv_dim_});
      set_bf16_tensor(ins[6], slot->rec[rec_base + 0].view(), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[7], slot->rec[rec_base + 1].view(), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[8], slot->rec[rec_base + 2].view(), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[9], dec_cos_.view(), {1, 1, 1, rot_dim_});
      set_bf16_tensor(ins[10], dec_sin_.view(), {1, 1, 1, rot_dim_});

      set_bf16_tensor(outs[0], nxt_x->view(), {1, 1, hidden_size_});
      set_bf16_tensor(outs[1], conv_out[s + 1].view(), {3, conv_kernel_, conv_dim_});
      set_bf16_tensor(outs[2], dec_qg_.view(), {1, 1, 2 * qdim_});
      set_bf16_tensor(outs[3], slot->hk[s + 1].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(outs[4], slot->hv[s + 1].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});

      if (!bmrt_launch_tensor_ex(bmrt_, shift_stages_[s].name.c_str(), ins, 11, outs, 5, true, false)) {
        set_err("bmrt_launch_tensor_ex failed for " + shift_stages_[s].name);
        return false;
      }
      std::swap(cur_x, nxt_x);
    }

    // 4. Launch qwen35_shift_tail (L63_FA_Post, Zero-Concat mk=win)
    {
      bm_tensor_t ins[5]{};
      bm_tensor_t outs[1]{};
      set_bf16_tensor(ins[0], cur_x->view(), {1, 1, hidden_size_});
      set_bf16_tensor(ins[1], dec_qg_.view(), {1, 1, 2 * qdim_});
      set_bf16_tensor(ins[2], slot->hk[num_fa_ - 1].view(0, win_kv_bytes), {1, win, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(ins[3], slot->hv[num_fa_ - 1].view(0, win_kv_bytes), {1, win, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(ins[4], dec_mask_.view(0, win_mask_bytes), {1, 1, 1, win});
      set_bf16_tensor(outs[0], nxt_x->view(), {1, 1, hidden_size_});

      if (!bmrt_launch_tensor_ex(bmrt_, shift_tail_.name.c_str(), ins, 5, outs, 1, true, false)) {
        set_err("bmrt_launch_tensor_ex failed for qwen35_shift_tail");
        return false;
      }
      std::swap(cur_x, nxt_x);
    }

    slot->token_len = pos + 1;
    slot->conv_parity = !slot->conv_parity;

    if (run_lm) {
      int next_tok = 0;
      if (!run_lm_head(cur_x->view(), &next_tok, out_logits_opt) ||
          !copy(slot->hidden.view(), cur_x->view(), hidden_size_ * 2)) return false;
      slot->hidden_valid = true;
      slot->last_next_token = next_tok;
      if (out_next_token) *out_next_token = next_tok;
    } else {
      if (bm_thread_sync(bm_) != BM_SUCCESS) {
        set_err("bm_thread_sync failed after intermediate decode step");
        return false;
      }
    }
    return true;
  }

  template <typename ImgRowFn>
  bool prefill_chunk(SessionSlot* slot, const int32_t* chunk_ids, int L,
                     int tok_base_in_call, int total_call_count,
                     const int32_t* pos3_opt, int abs_pos_base,
                     ImgRowFn&& img_row_for,
                     int* out_next_token, float* out_logits_opt,
                     int live = 0, int* predictions = nullptr, int pad = 0) {
    const int kv_len = slot->token_len;
    const int new_total = kv_len + L;
    const int win = pick_window(new_total, windows_);
    if (win < 0) {
      set_err("Prefill chunk exceeds compiled KV windows");
      return false;
    }
    if (slot->kv_cap < win) {
      if (!grow_slot_kv(slot, win)) return false;
    }

    // 1. Fill embeddings [1, L, H] + M-RoPE cos/sin [1, L, 1, rot_dim] in WC-mapped ION
    auto* x_dst = static_cast<uint16_t*>(pf_x_a_.mapped);
    auto* cos_dst = static_cast<uint16_t*>(pf_cos_.mapped);
    auto* sin_dst = static_cast<uint16_t*>(pf_sin_.mapped);
    for (int i = 0; i < L; ++i) {
      const int row = i - pad;
      if (row < 0) {
        std::fill_n(x_dst + static_cast<size_t>(i) * hidden_size_, hidden_size_, uint16_t{0});
        mrope_.compute_3d_bf16(0, 0, 0, cos_dst + i * rot_dim_, sin_dst + i * rot_dim_);
        continue;
      }
      const uint16_t* img_r = img_row_for(tok_base_in_call + row);
      if (img_r) {
        std::memcpy(x_dst + static_cast<size_t>(i) * hidden_size_, img_r,
                    static_cast<size_t>(hidden_size_) * sizeof(uint16_t));
      } else {
        embed_.lookup_bf16(chunk_ids[row], x_dst + static_cast<size_t>(i) * hidden_size_);
      }
      int32_t pt, ph, pw;
      if (pos3_opt) {
        pt = pos3_opt[0 * total_call_count + tok_base_in_call + row];
        ph = pos3_opt[1 * total_call_count + tok_base_in_call + row];
        pw = pos3_opt[2 * total_call_count + tok_base_in_call + row];
      } else {
        pt = ph = pw = abs_pos_base + row;
      }
      mrope_.compute_3d_bf16(pt, ph, pw,
                             cos_dst + static_cast<size_t>(i) * rot_dim_,
                             sin_dst + static_cast<size_t>(i) * rot_dim_);
    }
    cpu_wc_barrier();

    // Determine FA strategy once for all 16 FA layers in this chunk:
    // Fast path: exact causal (L, kv_len + L) in qwen35_pf_fa_causal (0 mask bandwidth!)
    const bool use_fa_causal = (!pad && pf_fa_causal_.info != nullptr &&
                                fa_causal_set_.count({L, new_total}) > 0);
    int fa_tile_mq = L;
    if (live) {
      auto* masks = static_cast<uint16_t*>(verify_masks_.mapped);
      for (int r = 0; r < live; ++r) {
        auto* m = masks + r * (mask_stride_ / sizeof(uint16_t));
        std::fill_n(m, kv_len + r + 1, uint16_t{0});
        std::fill(m + kv_len + r + 1, m + win, f32_to_bf16(-10000.0f));
      }
      cpu_wc_barrier();
    } else if (!use_fa_causal) {
      auto it = fa_mask_mqs_by_mk_.find(win);
      if (it == fa_mask_mqs_by_mk_.end()) {
        set_err("No qwen35_pf_fa bucket for mk=" + std::to_string(win));
        return false;
      }
      fa_tile_mq = -1;
      for (int cand : it->second) {
        if (cand <= L && (L % cand) == 0) {
          fa_tile_mq = cand;
          break;
        }
      }
      if (fa_tile_mq <= 0) {
        set_err("No qwen35_pf_fa mq tile divides L=" + std::to_string(L) + " for mk=" + std::to_string(win));
        return false;
      }
      // If single tile (L == fa_tile_mq), fill mask ONCE for all 16 FA layers!
      if (fa_tile_mq == L) {
        fill_pf_causal_mask(kv_len, L, win, pad);
      }
    }

    auto& conv_in = slot->conv_parity ? slot->conv_b : slot->conv_a;
    auto& conv_out = slot->conv_parity ? slot->conv_a : slot->conv_b;
    const size_t single_conv_b = static_cast<size_t>(conv_kernel_) * conv_dim_ * sizeof(uint16_t);
    const size_t x_chunk_b = static_cast<size_t>(L) * hidden_size_ * sizeof(uint16_t);
    const size_t cos_chunk_b = static_cast<size_t>(L) * rot_dim_ * sizeof(uint16_t);
    const size_t k_chunk_b = static_cast<size_t>(L) * num_k_heads_ * head_v_dim_ * sizeof(uint16_t);
    const size_t v_chunk_b = static_cast<size_t>(L) * num_v_heads_ * head_v_dim_ * sizeof(uint16_t);
    const size_t g_chunk_b = static_cast<size_t>(L) * num_v_heads_ * sizeof(uint16_t);
    const size_t q_fa_chunk_b = static_cast<size_t>(L) * qdim_ * sizeof(uint16_t);
    const size_t kv_chunk_b = static_cast<size_t>(L) * kv_row_bytes_;

    IonBuf* cur_x = &pf_x_a_;
    IonBuf* nxt_x = &pf_x_b_;

    // 2. Run all 64 layers in static 4-core Batched Prefill
    for (int lid = 0; lid < num_layers_; ++lid) {
      // A 2048-row layer submits up to six large kernels. Bound outstanding
      // mailbox work while retaining overlap within each layer.
      if (L >= 256 && lid && bm_thread_sync(bm_) != BM_SUCCESS) {
        set_err("Failed to synchronize prefill before layer " + std::to_string(lid));
        return false;
      }
      const int stage_idx = lid / 4;
      const int offset = lid % 4;
      if (offset < 3) {
        // --- Linear-Attention (GDN) Layer ---
        const int lin_idx = stage_idx * 3 + offset;
        const size_t conv_off = static_cast<size_t>(offset) * single_conv_b;
        bm_device_mem_t c_in_view = conv_in[stage_idx].view(conv_off, single_conv_b);
        bm_device_mem_t c_out_view = conv_out[stage_idx].view(conv_off, single_conv_b);

        // 2a. pf_L{lid}_pre -> writes conv_out directly into ping-pong conv_out[stage_idx][offset]
        {
          bm_tensor_t ins[2]{};
          bm_tensor_t outs[7]{};
          set_bf16_tensor(ins[0], cur_x->view(0, x_chunk_b), {1, L, hidden_size_});
          set_bf16_tensor(ins[1], c_in_view, {1, conv_kernel_, conv_dim_});

          set_bf16_tensor(outs[0], pf_gdn_q_.view(0, k_chunk_b), {1, L, num_k_heads_, head_v_dim_});
          set_bf16_tensor(outs[1], pf_gdn_k_.view(0, k_chunk_b), {1, L, num_k_heads_, head_v_dim_});
          set_bf16_tensor(outs[2], pf_gdn_v_.view(0, v_chunk_b), {1, L, num_v_heads_, head_v_dim_});
          set_bf16_tensor(outs[3], pf_gdn_g_.view(0, g_chunk_b), {1, L, num_v_heads_});
          set_bf16_tensor(outs[4], pf_gdn_beta_.view(0, g_chunk_b), {1, L, num_v_heads_});
          set_bf16_tensor(outs[5], pf_gdn_z_.view(0, v_chunk_b), {1, L, num_v_heads_ * head_v_dim_});
          set_bf16_tensor(outs[6], c_out_view, {1, conv_kernel_, conv_dim_});

          if (!bmrt_launch_tensor_ex(bmrt_, pf_pre_[lid].name.c_str(), ins, 2, outs, 7, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for " + pf_pre_[lid].name);
            return false;
          }
        }

        // 2b. Shared weight-free 4-core static qwen35_pf_gdn (L=2048 via 4 x L=512)
        if (live) {
          if (!verify_recurrent(slot, lin_idx, live)) return false;
        } else {
          const int gdn_max = gdn_lens_.back();
          const int step_l = (gdn_chunk_by_len_.count(L) > 0) ? L : gdn_max;
          if (L % step_l != 0 || gdn_chunk_by_len_.count(step_l) == 0) {
            set_err("Unsupported GDN prefill L=" + std::to_string(L));
            return false;
          }
          const int C = gdn_chunk_by_len_[step_l];
          const auto& gc = *gdn_dev_consts_.at(C);
          const int halves = L / step_l;
          const size_t k_sb = static_cast<size_t>(step_l) * num_k_heads_ * head_v_dim_ * sizeof(uint16_t);
          const size_t v_sb = static_cast<size_t>(step_l) * num_v_heads_ * head_v_dim_ * sizeof(uint16_t);
          const size_t g_sb = static_cast<size_t>(step_l) * num_v_heads_ * sizeof(uint16_t);

          for (int h = 0; h < halves; ++h) {
            // Ping-pong rec between slot->rec[lin_idx] and pf_rec_tmp_ (avoid input==output aliasing!)
            IonBuf* r_in = (h % 2 == 0) ? &slot->rec[lin_idx] : &pf_rec_tmp_;
            IonBuf* r_out = (h % 2 == 0) ? &pf_rec_tmp_ : &slot->rec[lin_idx];
            bm_tensor_t ins[10]{};
            bm_tensor_t outs[2]{};
            set_bf16_tensor(ins[0], pf_gdn_q_.view(h * k_sb, k_sb), {1, step_l, num_k_heads_, head_v_dim_});
            set_bf16_tensor(ins[1], pf_gdn_k_.view(h * k_sb, k_sb), {1, step_l, num_k_heads_, head_v_dim_});
            set_bf16_tensor(ins[2], pf_gdn_v_.view(h * v_sb, v_sb), {1, step_l, num_v_heads_, head_v_dim_});
            set_bf16_tensor(ins[3], pf_gdn_g_.view(h * g_sb, g_sb), {1, step_l, num_v_heads_});
            set_bf16_tensor(ins[4], pf_gdn_beta_.view(h * g_sb, g_sb), {1, step_l, num_v_heads_});
            set_bf16_tensor(ins[5], r_in->view(), {1, num_v_heads_, head_v_dim_, head_v_dim_});
            set_bf16_tensor(ins[6], gc.tril_t.view(), {C, C});
            set_bf16_tensor(ins[7], gc.tril_inc.view(), {1, 1, C, C});
            set_bf16_tensor(ins[8], gc.block_masks.view(), {gc.stop_step, 1, C, C});
            set_bf16_tensor(ins[9], gc.eye.view(), {1, 1, C, C});

            set_bf16_tensor(outs[0], pf_gdn_core_.view(h * v_sb, v_sb), {1, step_l, num_v_heads_, head_v_dim_});
            set_bf16_tensor(outs[1], r_out->view(), {1, num_v_heads_, head_v_dim_, head_v_dim_});

            if (!bmrt_launch_tensor_ex(bmrt_, pf_gdn_.name.c_str(), ins, 10, outs, 2, true, false)) {
              set_err("bmrt_launch_tensor_ex failed for qwen35_pf_gdn");
              return false;
            }
          }
          if (halves % 2 == 1) {
            // O(1) zero-copy ownership swap: pf_rec_tmp_ holds the updated state, old slot->rec
            // becomes next layer's scratch (ordered strictly in TPU command FIFO, zero sync/d2d!).
            std::swap(slot->rec[lin_idx], pf_rec_tmp_);
          }
        }

        // 2c. pf_L{lid}_post (linear_norm * z_silu -> out_proj -> +res -> Dense SwiGLU MLP)
        {
          bm_tensor_t ins[3]{};
          bm_tensor_t outs[1]{};
          set_bf16_tensor(ins[0], cur_x->view(0, x_chunk_b), {1, L, hidden_size_});
          set_bf16_tensor(ins[1], pf_gdn_core_.view(0, v_chunk_b), {1, L, num_v_heads_, head_v_dim_});
          set_bf16_tensor(ins[2], pf_gdn_z_.view(0, v_chunk_b), {1, L, num_v_heads_ * head_v_dim_});
          set_bf16_tensor(outs[0], nxt_x->view(0, x_chunk_b), {1, L, hidden_size_});

          if (!bmrt_launch_tensor_ex(bmrt_, pf_post_[lid].name.c_str(), ins, 3, outs, 1, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for " + pf_post_[lid].name);
            return false;
          }
        }
        std::swap(cur_x, nxt_x);
      } else {
        // --- Full-Attention (FA) Layer ---
        const int fa_idx = stage_idx;
        const size_t kv_write_off = static_cast<size_t>(kv_len) * kv_row_bytes_;

        // 2a. pf_L{lid}_pre -> writes k_new, v_new directly into slot->hk/hv[fa_idx][kv_len..]
        {
          bm_tensor_t ins[3]{};
          bm_tensor_t outs[4]{};
          set_bf16_tensor(ins[0], cur_x->view(0, x_chunk_b), {1, L, hidden_size_});
          set_bf16_tensor(ins[1], pf_cos_.view(0, cos_chunk_b), {1, L, 1, rot_dim_});
          set_bf16_tensor(ins[2], pf_sin_.view(0, cos_chunk_b), {1, L, 1, rot_dim_});

          set_bf16_tensor(outs[0], pf_fa_q_.view(0, q_fa_chunk_b), {1, L, num_q_heads_, attn_head_dim_});
          set_bf16_tensor(outs[1], slot->hk[fa_idx].view(kv_write_off, kv_chunk_b), {1, L, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(outs[2], slot->hv[fa_idx].view(kv_write_off, kv_chunk_b), {1, L, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(outs[3], pf_fa_gate_.view(0, q_fa_chunk_b), {1, L, qdim_});

          if (!bmrt_launch_tensor_ex(bmrt_, pf_pre_[lid].name.c_str(), ins, 3, outs, 4, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for " + pf_pre_[lid].name);
            return false;
          }
        }

        // 2b. Shared 4-core static FA (zero-mask causal fast path OR tiled explicit mask)
        if (live) {
          for (int r = 0; r < live; ++r) {
            const int w = pick_window(kv_len + r + 1, windows_);
            if (!fa_row(pf_fa_q_.view(r * 12288, 12288),
                        slot->hk[fa_idx].view(0, w * kv_row_bytes_),
                        slot->hv[fa_idx].view(0, w * kv_row_bytes_),
                        verify_masks_.view(r * mask_stride_, w * 2),
                        pf_fa_out_.view(r * 12288, 12288), w)) return false;
          }
        } else if (use_fa_causal) {
          const size_t total_kv_b = static_cast<size_t>(new_total) * kv_row_bytes_;
          bm_tensor_t ins[3]{};
          bm_tensor_t outs[1]{};
          set_bf16_tensor(ins[0], pf_fa_q_.view(0, q_fa_chunk_b), {1, L, num_q_heads_, attn_head_dim_});
          set_bf16_tensor(ins[1], slot->hk[fa_idx].view(0, total_kv_b), {1, new_total, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(ins[2], slot->hv[fa_idx].view(0, total_kv_b), {1, new_total, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(outs[0], pf_fa_out_.view(0, q_fa_chunk_b), {1, L, qdim_});

          if (!bmrt_launch_tensor_ex(bmrt_, pf_fa_causal_.name.c_str(), ins, 3, outs, 1, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for qwen35_pf_fa_causal");
            return false;
          }
        } else {
          const size_t win_kv_b = static_cast<size_t>(win) * kv_row_bytes_;
          const size_t tile_q_b = static_cast<size_t>(fa_tile_mq) * qdim_ * sizeof(uint16_t);
          const size_t tile_mask_b = static_cast<size_t>(fa_tile_mq) * static_cast<size_t>(win) * sizeof(uint16_t);
          const int n_tiles = L / fa_tile_mq;
          for (int t = 0; t < n_tiles; ++t) {
            if (n_tiles > 1) {
              // Sync before mutating shared pf_mask_ for the next tile
              if (t > 0 && bm_thread_sync(bm_) != BM_SUCCESS) {
                set_err("bm_thread_sync failed between FA mask tiles");
                return false;
              }
              fill_pf_causal_mask(kv_len + t * fa_tile_mq, fa_tile_mq, win, pad);
            }
            bm_tensor_t ins[4]{};
            bm_tensor_t outs[1]{};
            set_bf16_tensor(ins[0], pf_fa_q_.view(t * tile_q_b, tile_q_b), {1, fa_tile_mq, num_q_heads_, attn_head_dim_});
            set_bf16_tensor(ins[1], slot->hk[fa_idx].view(0, win_kv_b), {1, win, num_kv_heads_, attn_head_dim_});
            set_bf16_tensor(ins[2], slot->hv[fa_idx].view(0, win_kv_b), {1, win, num_kv_heads_, attn_head_dim_});
            set_bf16_tensor(ins[3], pf_mask_.view(0, tile_mask_b), {1, 1, fa_tile_mq, win});
            set_bf16_tensor(outs[0], pf_fa_out_.view(t * tile_q_b, tile_q_b), {1, fa_tile_mq, qdim_});

            if (!bmrt_launch_tensor_ex(bmrt_, pf_fa_.name.c_str(), ins, 4, outs, 1, true, false)) {
              set_err("bmrt_launch_tensor_ex failed for qwen35_pf_fa");
              return false;
            }
          }
          if (n_tiles > 1 && bm_thread_sync(bm_) != BM_SUCCESS) {
            set_err("bm_thread_sync failed after tiled qwen35_pf_fa");
            return false;
          }
        }

        // 2c. pf_L{lid}_post (Sigmoid(gate) * fa -> o_proj -> +res -> Dense SwiGLU MLP)
        {
          bm_tensor_t ins[3]{};
          bm_tensor_t outs[1]{};
          set_bf16_tensor(ins[0], cur_x->view(0, x_chunk_b), {1, L, hidden_size_});
          set_bf16_tensor(ins[1], pf_fa_out_.view(0, q_fa_chunk_b), {1, L, qdim_});
          set_bf16_tensor(ins[2], pf_fa_gate_.view(0, q_fa_chunk_b), {1, L, qdim_});
          set_bf16_tensor(outs[0], nxt_x->view(0, x_chunk_b), {1, L, hidden_size_});

          if (!bmrt_launch_tensor_ex(bmrt_, pf_post_[lid].name.c_str(), ins, 3, outs, 1, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for " + pf_post_[lid].name);
            return false;
          }
        }
        std::swap(cur_x, nxt_x);
      }
    }

    if (live) {
      verify_output_ = cur_x;
      const size_t row = hidden_size_ * sizeof(uint16_t);
      for (int r = 0; r < live; ++r) {
        if (!run_lm_head(cur_x->view(r * row, row), predictions + r, nullptr)) return false;
        if (r + 1 < live && predictions[r] != chunk_ids[r + 1]) break;
      }
      return true;
    }
    if (pad) {
      // Compact K/V with non-overlapping copies via a dead GDN buffer.
      // Position IDs were computed without padding. Erase stale rows too.
      if (bm_thread_sync(bm_) != BM_SUCCESS) return false;
      const size_t bytes = (L - pad) * kv_row_bytes_;
      auto tmp = pf_gdn_v_.view(0, bytes);
      for (int i = 0; i < num_fa_; ++i) {
        for (auto* buf : {&slot->hk[i], &slot->hv[i]}) {
          if (!copy(tmp, buf->view(pad * kv_row_bytes_, bytes), bytes) ||
              bm_thread_sync(bm_) != BM_SUCCESS ||
              !copy(buf->view(0, bytes), tmp, bytes) ||
              bm_thread_sync(bm_) != BM_SUCCESS) return false;
        }
      }
      if (!zero_kv_tail(slot, L - pad, L)) return false;
    }
    slot->token_len = new_total - pad;
    slot->conv_parity = !slot->conv_parity;
    dec_mask_slot_id_ = -1;

    if (out_next_token || out_logits_opt) {
      const size_t last_row_off = static_cast<size_t>(L - 1) * hidden_size_ * sizeof(uint16_t);
      const size_t row_b = static_cast<size_t>(hidden_size_) * sizeof(uint16_t);
      int next_tok = 0;
      if (!run_lm_head(cur_x->view(last_row_off, row_b), &next_tok, out_logits_opt) ||
          !copy(slot->hidden.view(), cur_x->view(last_row_off, row_b), row_b)) return false;
      slot->hidden_valid = true;
      slot->last_next_token = next_tok;
      if (out_next_token) *out_next_token = next_tok;
    } else {
      if (bm_thread_sync(bm_) != BM_SUCCESS) {
        set_err("bm_thread_sync failed after prefill chunk");
        return false;
      }
    }
    return true;
  }

  void fill_pf_causal_mask(int history_len, int mq, int mk, int pad) {
    auto* dst = static_cast<uint16_t*>(pf_mask_.mapped);
    const uint16_t kNeg = f32_to_bf16(-10000.0f);
    for (int i = 0; i < mq; ++i) {
      uint16_t* row = dst + static_cast<size_t>(i) * mk;
      const int valid = std::min(mk, history_len + i + 1);
      if (valid > 0) std::memset(row, 0, static_cast<size_t>(valid) * sizeof(uint16_t));
      // Padded queries may attend only to padded values (all zero).
      if (pad && valid > pad) std::fill_n(row, pad, kNeg);
      for (int j = valid; j < mk; ++j) row[j] = kNeg;
    }
    cpu_wc_barrier();
  }

  struct GdnDevConsts {
    int C = 0;
    int stop_step = 0;
    IonBuf tril_t;
    IonBuf tril_inc;
    IonBuf block_masks;
    IonBuf eye;
  };

  bool fault_ = false;
  std::string gain_path_;
  std::array<float, 5120> seed_gain_{};
  bool verify_ready_ = false;
  int draft_window_ = 0;
  std::array<std::vector<IonBuf>, 3> checkpoints_;
  IonBuf verify_masks_, conv_tmp_, draft_next_;
  size_t mask_stride_ = 0;
  IonBuf* verify_output_ = nullptr;
  mutable std::mutex mu_;
  bm_handle_t bm_ = nullptr;
  void* bmrt_ = nullptr;
  int dev_id_ = 0;
  int eos_id_ = 0;

  std::vector<std::string> net_names_;
  std::unordered_map<std::string, const bm_net_info_t*> net_map_;

  NetRef shift_head_;
  std::vector<NetRef> shift_stages_;
  NetRef shift_tail_;
  NetRef lm_head_, batch_fa_;
  std::array<std::vector<NetRef>, 2> batch_nets_;
  IonBuf batch_masks_, pad_, pf_fa_gate_next_;
  NetRef pf_gdn_;
  NetRef pf_fa_causal_;
  NetRef pf_fa_;
  NetRef vit_net_;
  cv84x6_vit::StaticVitSpec vit_spec_{};
  std::vector<NetRef> pf_pre_;
  std::vector<NetRef> pf_post_;

  int hidden_size_ = 0;
  int vocab_size_ = 0;
  int logits_chunk_ = 0;
  bm_data_type_t lm_am_val_dtype_ = BM_FLOAT32;
  bm_data_type_t lm_am_idx_dtype_ = BM_INT32;
  int capacity_ = 0;
  int num_stages_ = 0;
  int num_layers_ = 0;
  int num_fa_ = 0;
  int num_lin_ = 0;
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
  int vit_max_patches_ = 0;
  int vit_patch_dim_ = 1536;

  size_t rec_layer_bytes_ = 0;
  size_t conv_stage_bytes_ = 0;
  size_t kv_row_bytes_ = 0;
  size_t max_pf_mask_bytes_ = 0;
  int max_pf_len_ = 0;

  std::vector<int> windows_;
  std::vector<int> pf_lens_;
  std::vector<int> gdn_lens_;
  std::unordered_map<int, int> gdn_chunk_by_len_;
  std::map<std::pair<int, int>, int> fa_causal_set_;
  std::unordered_map<int, std::vector<int>> fa_mask_mqs_by_mk_;

  EmbedTable embed_;
  MRopeTable mrope_;

  // Shared Decode scratch
  IonBuf dec_x_a_;
  IonBuf dec_x_b_;
  IonBuf dec_qg_;
  IonBuf dec_cos_;
  IonBuf dec_sin_;
  IonBuf dec_mask_;
  IonBuf lm_logits_[4];
  IonBuf lm_am_vals_;
  IonBuf lm_am_idxs_;
  int dec_mask_slot_id_ = -1;
  int dec_mask_win_ = 0;
  int dec_mask_valid_ = 0;

  // Shared Prefill scratch
  IonBuf pf_x_a_;
  IonBuf pf_x_b_;
  IonBuf pf_cos_;
  IonBuf pf_sin_;
  IonBuf pf_gdn_q_;
  IonBuf pf_gdn_k_;
  IonBuf pf_gdn_v_;
  IonBuf pf_gdn_g_;
  IonBuf pf_gdn_beta_;
  IonBuf pf_gdn_z_;
  IonBuf pf_gdn_core_;
  IonBuf pf_rec_tmp_;
  IonBuf pf_fa_q_;
  IonBuf pf_fa_gate_;
  IonBuf pf_fa_out_;
  IonBuf pf_mask_;
  std::unordered_map<int, std::unique_ptr<GdnDevConsts>> gdn_dev_consts_;

  // Shared ViT scratch
  IonBuf vit_in_px_;
  IonBuf vit_in_pid_;
  IonBuf vit_in_pidx_;
  IonBuf vit_in_pw_;
  IonBuf vit_in_mask_;
  IonBuf vit_out_;

  // Adaptive MTP-1 gating parameters (defaults calibrated for CV84X6 Qwen3.8-27B).
  int mtp_max_pos_ = 4096;
  bool mtp_adaptive_ = true;
  float mtp_min_accept_ = 0.35f;
  int mtp_window_ = 8;
  int mtp_cooldown_steps_ = 16;

  // Multi-slot ION sessions
  int next_slot_id_ = 0;
  std::unordered_map<int, std::unique_ptr<SessionSlot>> slots_;
  SessionSlot* active_slot_ = nullptr;
};

}  // namespace
}  // namespace q38
}  // namespace cv84x6

extern "C" {

void* cv_q38f_open(const char* bmodel_path, int dev_id, int eos_id, int capacity) {
  if (!bmodel_path || !*bmodel_path) {
    cv84x6::q38::set_err("Empty bmodel_path");
    return nullptr;
  }
  auto eng = std::make_unique<cv84x6::q38::Qwen38FastEngine>();
  if (!eng->open(bmodel_path, dev_id, eos_id, capacity)) {
    return nullptr;
  }
  return eng.release();
}

int cv_q38f_speculate(void* handle, int seed, int k, int* predictions) {
  if (!handle) return -1;
  return static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->speculate(seed, k, predictions);
}

void cv_q38f_close(void* handle) {
  delete static_cast<cv84x6::q38::Qwen38FastEngine*>(handle);
}

const char* cv_q38f_last_error(void) { return cv84x6::q38::g_last_err.c_str(); }

int cv_q38f_net_count(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->net_count() : 0;
}

const char* cv_q38f_net_name(void* handle, int index) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->net_name(index) : nullptr;
}

int cv_q38f_hidden_size(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->hidden_size() : 0;
}

int cv_q38f_vocab_size(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->vocab_size() : 0;
}

int cv_q38f_capacity(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->capacity() : 0;
}

int cv_q38f_has_vision(void* handle) {
  return (handle && static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->has_vision()) ? 1 : 0;
}

int cv_q38f_vit_max_patches(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->vit_max_patches() : 0;
}

int cv_q38f_session_create(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->create_slot() : -1;
}

bool cv_q38f_session_destroy(void* handle, int slot_id) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->destroy_slot(slot_id) : false;
}

bool cv_q38f_session_select(void* handle, int slot_id) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->select_slot(slot_id) : false;
}

bool cv_q38f_reset(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->reset_active() : false;
}

int cv_q38f_length(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->active_length() : 0;
}

size_t cv_q38f_session_state_bytes(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->session_state_bytes() : 0;
}

size_t cv_q38f_kv_bytes_per_token(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->kv_bytes_per_token() : 0;
}

size_t cv_q38f_linear_state_bytes(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->linear_state_bytes() : 0;
}

bool cv_q38f_vit(void* handle, int num_patches,
                 const float* pixels, const int32_t* pos_ids,
                 const int32_t* pos_idx, const float* pos_weight,
                 uint16_t* out_bf16) {
  if (!handle) return false;
  return static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->run_vit(
      num_patches, pixels, pos_ids, pos_idx, pos_weight, out_bf16);
}

bool cv_q38f_append(void* handle,
                    const int32_t* token_ids, int count,
                    const int32_t* pos3_opt,
                    int num_images, const int32_t* img_offsets,
                    const int32_t* img_counts, const uint16_t* img_embeds_bf16,
                    int* out_next_token, float* out_logits_opt) {
  if (!handle) return false;
  return static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->append(
      token_ids, count, pos3_opt, num_images, img_offsets, img_counts, img_embeds_bf16,
      out_next_token, out_logits_opt);
}

bool cv_q38f_step_batch(void* handle, const int* slots, const int32_t* tokens,
                        int count, int* next, float* logits) {
  return handle && static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->step_batch(
      slots, tokens, count, next, logits);
}

size_t cv_q38f_snapshot_size(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->snapshot_size() : 0;
}

bool cv_q38f_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->snapshot_save(dst, max_bytes, out_bytes) : false;
}

bool cv_q38f_snapshot_restore(void* handle, const uint8_t* src, size_t bytes) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->snapshot_restore(src, bytes) : false;
}

}  // extern "C"
