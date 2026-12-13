// Zero-copy pipelined 4-core static fused MiniCPM-V-4.7-35B-A3B engine:
// - Single-burst 12-launch shifted Decode (shift_head + shift_stage_0..8 + shift_tail + lm_head)
//   with zero mid-token bm_thread_sync and direct 128K lazy ION KV cache + sliding zeroing (NaN-proof).
// - Zero-copy batched 4-core static Prefill: 1D DP pad single-chunk (L in 4..2048), 3D Schur-Apply
//   GDN (L in 4..1024), tiled static Causal FA up to 128K, 18-IO 4x/2x/1x packed-scale A16MatMul MoE
//   with async double-buffered CPU/TPU wave overlap + TPU row gather, and weight-free residual add.
// - Static 4-core BF16 multi-bucket ViT (`minicpmv47_vit_16x` / `minicpmv47_vit_4x`, N <= 1280).
// - CPU W8 grouped token embedding (`embed_w8.bin`) + Canvas 3D M-RoPE (`mrope_section=[11,11,10]`).
// - O10 multi-slot zero-copy ION sessions + Host-RAM prefix-cache snapshot/restore.

#include "minicpmv47_fast_engine.h"
#include "qwen4_cpu_ops.hpp"

#include <bmruntime_interface.h>
#include <bmlib_runtime.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using cv84x6::q4cpu::bf16_to_f32;
using cv84x6::q4cpu::cpu_dsb_sy;
using cv84x6::q4cpu::embed_unpack_row_bf16;
using cv84x6::q4cpu::EmbedW8Header;
using cv84x6::q4cpu::f32_to_bf16;
using cv84x6::q4cpu::validate_embed_header;

constexpr int kNumStages = 10;
constexpr int kLinearPerStage = 3;
constexpr int kNumLinear = kNumStages * kLinearPerStage;  // 30
constexpr int kNumLayers = kNumStages * 4;                // 40
constexpr int kHidden = 2048;
constexpr int kConvDim = 8192;
constexpr int kConvK = 4;
constexpr int kRecElems = 32 * 128 * 128;                 // 524288
constexpr int kQHeads = 16;
constexpr int kKvHeads = 2;
constexpr int kHeadDim = 256;
constexpr int kQDim = kQHeads * kHeadDim;                 // 4096
constexpr int kKvRowElems = kKvHeads * kHeadDim;          // 512 bf16
constexpr int kKvRowBytes = kKvRowElems * 2;              // 1024 B
constexpr int kRopeDim = 64;
constexpr int kDefaultVocab = 248144;
constexpr int kPaddedVocab = 248320;
constexpr int kLmChunks = 4;
constexpr int kLmChunk = kPaddedVocab / kLmChunks;        // 62080
constexpr int kNumExperts = 256;
constexpr int kTopK = 8;
constexpr int kPatchSize = 14;
constexpr int kMaxCapacity = 262144;
constexpr size_t kPageSize = 4096u;

constexpr uint32_t kSnapMagic = 0x3734434Du;  // "MC47"
constexpr uint32_t kSnapVersion = 1u;

struct SnapshotHeader {
  uint32_t magic;
  uint32_t version;
  int32_t length;
  int32_t max_pos;
  int32_t conv_bank;
  int32_t num_linear;
  int32_t num_stages;
  int32_t reserved[9];
};
static_assert(sizeof(SnapshotHeader) == 64, "SnapshotHeader must be 64 bytes");

inline constexpr size_t align_4k(size_t n) {
  return (n == 0) ? kPageSize : ((n + kPageSize - 1u) & ~(kPageSize - 1u));
}

inline double now_us() {
  using clk = std::chrono::steady_clock;
  return std::chrono::duration<double, std::micro>(clk::now().time_since_epoch()).count();
}

inline bm_device_mem_t view_mem(const bm_device_mem_t& base, size_t offset, size_t size) {
  return bm_mem_from_device(base.u.device.device_addr + offset, static_cast<unsigned int>(size));
}

inline bm_tensor_t make_t(bm_device_mem_t mem, bm_data_type_t dtype, const bm_shape_t& shape) {
  bm_tensor_t t{};
  bmrt_tensor_with_device(&t, mem, dtype, shape);
  t.st_mode = BM_STORE_1N;
  return t;
}

inline std::string dir_of_path(const char* path) {
  std::string s(path ? path : "");
  size_t pos = s.find_last_of('/');
  return (pos == std::string::npos) ? std::string(".") : s.substr(0, pos);
}

inline uint64_t read_ion_npu_free_bytes() {
  FILE* f = std::fopen("/sys/kernel/debug/ion/cvi_npu_heap_dump/summary", "r");
  if (!f) return 0;
  char line[512];
  uint64_t free_bytes = 0;
  while (std::fgets(line, sizeof(line), f)) {
    unsigned long long sz = 0, used = 0;
    if (std::sscanf(line, "[%*d] npu heap size:%llu bytes, used:%llu bytes", &sz, &used) == 2 ||
        std::sscanf(line, "[%*d] npu heap size: %llu bytes, used: %llu bytes", &sz, &used) == 2) {
      free_bytes = (sz > used) ? static_cast<uint64_t>(sz - used) : 0ull;
      break;
    }
  }
  std::fclose(f);
  return free_bytes;
}

struct MappedDevMem {
  bm_device_mem_t mem{};
  void* vaddr = nullptr;
  size_t map_size = 0;
  bool cached = true;
};

// Interleaved 3D M-RoPE matching MiniCPM-V-4.7 Qwen3.5 text_config
// (mrope_section=[11, 11, 10], mrope_interleaved=true, partial_rotary_factor=0.25, theta=10e6).
struct CanvasMRopeCpu {
  static constexpr int kRotDim = 64;
  static constexpr int kHalfDim = 32;
  float inv_freq[kHalfDim]{};
  uint8_t axis[kHalfDim]{};

  void init(double rope_theta = 10000000.0, int sec0 = 11, int sec1 = 11, int sec2 = 10) {
    (void)sec0;
    const float theta_f = static_cast<float>(rope_theta);
    for (int j = 0; j < kHalfDim; ++j) {
      inv_freq[j] = 1.0f / std::pow(theta_f, static_cast<float>(2 * j) / static_cast<float>(kRotDim));
      axis[j] = 0;
    }
    for (int idx = 1; idx < sec1 * 3 && idx < kHalfDim; idx += 3) axis[idx] = 1;
    for (int idx = 2; idx < sec2 * 3 && idx < kHalfDim; idx += 3) axis[idx] = 2;
  }

  inline void compute_1d(int32_t pos, uint16_t cos_bf16[kRotDim], uint16_t sin_bf16[kRotDim]) const {
    const float p = static_cast<float>(pos);
    for (int j = 0; j < kHalfDim; ++j) {
      const float ph = p * inv_freq[j];
      const uint16_t c = f32_to_bf16(std::cos(ph));
      const uint16_t s = f32_to_bf16(std::sin(ph));
      cos_bf16[j] = cos_bf16[j + kHalfDim] = c;
      sin_bf16[j] = sin_bf16[j + kHalfDim] = s;
    }
  }

  inline void compute_3d(int32_t t, int32_t h, int32_t w,
                         uint16_t cos_bf16[kRotDim], uint16_t sin_bf16[kRotDim]) const {
    if (t == h && t == w) {
      compute_1d(t, cos_bf16, sin_bf16);
      return;
    }
    const float p3[3] = {static_cast<float>(t), static_cast<float>(h), static_cast<float>(w)};
    for (int j = 0; j < kHalfDim; ++j) {
      const float ph = p3[axis[j]] * inv_freq[j];
      const uint16_t c = f32_to_bf16(std::cos(ph));
      const uint16_t s = f32_to_bf16(std::sin(ph));
      cos_bf16[j] = cos_bf16[j + kHalfDim] = c;
      sin_bf16[j] = sin_bf16[j + kHalfDim] = s;
    }
  }
};

struct MiniCPMV47Engine {
  bm_handle_t dev = nullptr;
  void* rt = nullptr;
  int eos_id = 248044;
  int capacity = 131072;
  int vocab_size = kDefaultVocab;
  int lm_chunk = kLmChunk;
  bool use_lm_argmax = true;
  bool failed = false;
  bool hw_fault = false;
  bool profile = false;

  // Network descriptors
  const bm_net_info_t* shift_head_net = nullptr;
  const bm_net_info_t* shift_stage_net[kNumStages - 1]{};
  const bm_net_info_t* shift_tail_net = nullptr;
  const bm_net_info_t* lm_head_net = nullptr;

  const bm_net_info_t* pf_pre_net[kNumLayers]{};
  const bm_net_info_t* pf_mid_net[kNumLayers]{};
  const bm_net_info_t* pf_gdn_net = nullptr;
  const bm_net_info_t* pf_res_add_net = nullptr;
  const bm_net_info_t* pf_fa_net = nullptr;
  const bm_net_info_t* pf_expert_mlp_net = nullptr;
  const bm_net_info_t* pf_expert_mlp_2x_net = nullptr;
  const bm_net_info_t* pf_expert_mlp_4x_net = nullptr;
  const bm_net_info_t* pf_row_gather_net = nullptr;

  const bm_net_info_t* vit_16x_net = nullptr;
  const bm_net_info_t* vit_4x_net = nullptr;

  // Discovered stage tables
  std::vector<int> stage_wins[kNumStages];
  int max_stage_win = 0;
  std::vector<int> pf_lens;
  int pf_max_len = 0;
  std::vector<int> pf_gdn_lens;
  std::vector<std::pair<int, int>> pf_fa_configs;  // (mq, mk)
  int pf_fa_max_mq = 0;
  int pf_fa_max_mk = 0;
  std::vector<int> pf_exp_lens;
  int pf_exp_max_len = 0;
  std::vector<int> pf_exp_2x_lens;
  std::vector<int> pf_exp_4x_lens;
  std::vector<int> pf_row_gather_lens;
  bool exp_mlp_packed_scales = false;
  bool exp_packed_scales_resident = false;
  bool has_batched_pf = false;

  std::vector<std::pair<int, int>> vit_16x_buckets;  // (patches, stage_idx), sorted asc
  std::vector<std::pair<int, int>> vit_4x_buckets;   // (patches, stage_idx), sorted asc
  int vit_max_patches = 0;

  // CPU W8 token embedding (`embed_w8.bin`)
  EmbedW8Header embed_hdr{};
  void* embed_host_mmap = nullptr;
  size_t embed_host_mmap_size = 0;
  const uint8_t* embed_data = nullptr;
  CanvasMRopeCpu mrope{};

  // Expert coeff_mem addresses (resolved once at open from shift_head/stage/tail)
  struct LayerExpertCoeffAddrs {
    uint64_t gw = 0, gs = 0, uw = 0, us = 0, dw = 0, ds = 0;
  };
  LayerExpertCoeffAddrs layer_exp_coeff[kNumLayers]{};
  static constexpr size_t kPackedScaleExpertElems = 49152u;
  static constexpr size_t kPackedScaleExpertBytes = kPackedScaleExpertElems * 2u;       // 96 KiB
  static constexpr size_t kPackedScaleLayerBytes = 256u * kPackedScaleExpertBytes;      // 24 MiB
  bm_device_mem_t pf_exp_packed_scales_ion[kNumLayers]{};
  std::vector<uint16_t> pf_exp_packed_scales_host[kNumLayers];
  bm_device_mem_t pf_exp_packed_scales_scratch{};
  void* pf_exp_packed_scales_scratch_vaddr = nullptr;
  int pf_exp_packed_scales_scratch_lid = -1;

  // Persistent worker pool & async MoE TPU launcher
  struct FastPool {
    static constexpr int kMaxThreads = 8;
    int num_threads = 1;
    std::vector<std::thread> workers;
    std::atomic<uint64_t> epoch{0};
    std::atomic<int> active_n{0};
    std::atomic<int> done_cnt{0};
    std::atomic<bool> stop{false};
    std::mutex mu;
    std::condition_variable cv;
    std::function<void(int, int)> fn;
    bool started = false;

    void init(int requested = 0) {
      if (started) return;
      int hw = static_cast<int>(std::thread::hardware_concurrency());
      if (hw <= 0) hw = 4;
      num_threads = (requested > 0) ? std::min(requested, kMaxThreads) : std::min(hw, kMaxThreads);
      if (num_threads <= 1) {
        num_threads = 1;
        started = true;
        return;
      }
      workers.reserve(size_t(num_threads - 1));
      for (int t = 1; t < num_threads; ++t) {
        workers.emplace_back([this, t]() {
          uint64_t seen = 0;
          while (true) {
            uint64_t cur = epoch.load(std::memory_order_acquire);
            if (cur == seen) {
              for (int spin = 0; spin < 2000; ++spin) {
                cur = epoch.load(std::memory_order_acquire);
                if (cur != seen) break;
#if defined(__aarch64__)
                asm volatile("yield" ::: "memory");
#endif
              }
              if (cur == seen) {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&]() { return epoch.load(std::memory_order_acquire) != seen; });
                cur = epoch.load(std::memory_order_acquire);
              }
            }
            seen = cur;
            if (stop.load(std::memory_order_acquire)) break;
            const int nt = active_n.load(std::memory_order_relaxed);
            if (t < nt && fn) fn(t, nt);
            done_cnt.fetch_add(1, std::memory_order_release);
          }
        });
      }
      started = true;
    }

    void run_n(int nt, std::function<void(int, int)> f) {
      if (!started) init();
      nt = std::max(1, std::min(nt, num_threads));
      if (nt <= 1 || workers.empty()) {
        f(0, 1);
        return;
      }
      fn = std::move(f);
      active_n.store(nt, std::memory_order_relaxed);
      done_cnt.store(0, std::memory_order_relaxed);
      {
        std::lock_guard<std::mutex> lk(mu);
        epoch.fetch_add(1, std::memory_order_release);
      }
      cv.notify_all();
      fn(0, nt);
      const int wait_w = num_threads - 1;
      while (done_cnt.load(std::memory_order_acquire) < wait_w) {
#if defined(__aarch64__)
        asm volatile("yield" ::: "memory");
#else
        std::this_thread::yield();
#endif
      }
      fn = nullptr;
    }

    void run(std::function<void(int, int)> f) { run_n(num_threads, std::move(f)); }

    void shutdown() {
      if (!started) return;
      stop.store(true, std::memory_order_release);
      {
        std::lock_guard<std::mutex> lk(mu);
        epoch.fetch_add(1, std::memory_order_release);
      }
      cv.notify_all();
      for (auto& w : workers) {
        if (w.joinable()) w.join();
      }
      workers.clear();
      started = false;
    }

    ~FastPool() { shutdown(); }
  };
  FastPool pool{};

  struct MoeLaunchWorker {
    std::thread th;
    std::mutex mu;
    std::condition_variable cv_in;
    std::condition_variable cv_out;
    std::function<bool()> task;
    bool has_task = false;
    bool task_done = false;
    bool task_ok = true;
    bool stop = false;
    bool started = false;

    void init() {
      if (started) return;
      stop = false;
      started = true;
      th = std::thread([this]() {
        while (true) {
          std::function<bool()> cur;
          {
            std::unique_lock<std::mutex> lk(mu);
            cv_in.wait(lk, [&]() { return has_task || stop; });
            if (stop && !has_task) break;
            cur = std::move(task);
            has_task = false;
          }
          bool ok = cur ? cur() : true;
          {
            std::lock_guard<std::mutex> lk(mu);
            task_ok = ok;
            task_done = true;
          }
          cv_out.notify_one();
        }
      });
    }

    void submit(std::function<bool()> fn) {
      {
        std::lock_guard<std::mutex> lk(mu);
        task = std::move(fn);
        task_done = false;
        task_ok = true;
        has_task = true;
      }
      cv_in.notify_one();
    }

    bool wait() {
      std::unique_lock<std::mutex> lk(mu);
      cv_out.wait(lk, [&]() { return task_done; });
      return task_ok;
    }

    void shutdown() {
      if (!started) return;
      {
        std::lock_guard<std::mutex> lk(mu);
        stop = true;
      }
      cv_in.notify_one();
      if (th.joinable()) th.join();
      started = false;
    }

    ~MoeLaunchWorker() { shutdown(); }
  };
  MoeLaunchWorker moe_launcher{};

  // Engine-owned global ION allocations (freed on close)
  std::vector<bm_device_mem_t> owned_mems;
  std::vector<MappedDevMem> owned_mapped;

  // Shared Decode scratch buffers (non-session-owned)
  bm_device_mem_t dec_x_buf[2]{};
  void* dec_x_vaddr[2]{};
  bm_device_mem_t dec_qg_buf[2]{};
  bm_device_mem_t dec_cos_buf{};
  void* dec_cos_vaddr = nullptr;
  bm_device_mem_t dec_sin_buf{};
  void* dec_sin_vaddr = nullptr;
  bm_device_mem_t dec_mask_buf{};
  void* dec_mask_vaddr = nullptr;
  int dec_mask_cached_win = 0;
  int dec_mask_cached_pos = -1;

  // LM Head output buffers
  bm_device_mem_t lm_out_buf[kLmChunks]{};
  bm_device_mem_t lm_am_val_dev{};
  void* lm_am_val_vaddr = nullptr;
  bm_device_mem_t lm_am_idx_dev{};
  void* lm_am_idx_vaddr = nullptr;
  std::vector<uint16_t> h_logits_bf16;

  // Shared Prefill scratch buffers
  bm_device_mem_t pf_x_buf[2]{};
  void* pf_x_vaddr[2]{};
  bm_device_mem_t pf_res_shared_buf{};
  bm_device_mem_t pf_cos_buf{};
  void* pf_cos_vaddr = nullptr;
  bm_device_mem_t pf_sin_buf{};
  void* pf_sin_vaddr = nullptr;
  bm_device_mem_t pf_gdn_q_buf{};
  bm_device_mem_t pf_gdn_k_buf{};
  bm_device_mem_t pf_gdn_v_buf{};
  bm_device_mem_t pf_gdn_g_buf{};
  bm_device_mem_t pf_gdn_beta_buf{};
  bm_device_mem_t pf_gdn_core_buf{};
  bm_device_mem_t pf_q_buf{};
  bm_device_mem_t pf_gate_buf{};
  bm_device_mem_t pf_fa_out_buf{};
  bm_device_mem_t pf_k_tmp_buf{};
  bm_device_mem_t pf_v_tmp_buf{};
  bm_device_mem_t pf_fa_mask_buf{};
  void* pf_fa_mask_vaddr = nullptr;
  size_t pf_fa_mask_stride = 0;
  int pf_fa_mask_slots = 4;
  int fa_mask_c_pos = -1;
  int fa_mask_c_vL = -1;
  int fa_mask_c_L = -1;

  struct GdnMaskSet {
    int C = 0;
    bm_device_mem_t tril_t{};
    bm_device_mem_t tril_inc{};
    bm_device_mem_t block_masks{};
    bm_device_mem_t eye{};
  };
  GdnMaskSet pf_gdn_c4{}, pf_gdn_c16{}, pf_gdn_c64{};

  // MoE Prefill buffers & reusable host scratch
  bm_device_mem_t pf_mm_buf{};
  void* pf_mm_vaddr = nullptr;
  bm_device_mem_t pf_tk_idx_buf{};
  void* pf_tk_idx_vaddr = nullptr;
  bm_device_mem_t pf_tk_w_buf{};
  void* pf_tk_w_vaddr = nullptr;
  bm_device_mem_t pf_moe_acc_buf{};
  void* pf_moe_acc_vaddr = nullptr;
  bm_device_mem_t pf_exp_x_buf[2]{};
  void* pf_exp_x_vaddr[2]{};
  bm_device_mem_t pf_exp_y_buf[2]{};
  void* pf_exp_y_vaddr[2]{};
  bm_device_mem_t pf_row_gather_idx_buf[2]{};
  void* pf_row_gather_idx_vaddr[2]{};
  int exp_bank_rows = 4096;
  int tpu_row_gather_mode = 2;  // 0=off, 1=wave0, 2=all (default 2 when pf_row_gather available)
  bool moe_async_launch = true;

  std::vector<float> pf_moe_acc_f32;
  std::vector<int32_t> pf_moe_idx_host;
  std::vector<float> pf_moe_w_host;
  std::vector<int> pf_moe_hit_tok;
  std::vector<float> pf_moe_hit_w;
  std::vector<uint8_t> pf_moe_tok_total;
  std::vector<uint8_t> pf_moe_tok_seen;
  std::vector<int> pf_moe_wv_cnt;
  std::vector<int> pf_moe_wv_off;
  std::vector<int> pf_moe_wv_cursor;
  std::vector<int> pf_moe_wv_active_toks;
  std::vector<int> pf_moe_wv_slots;
  std::vector<float> pf_moe_wv_weights;

  // Shared ViT scratch buffers
  bm_device_mem_t vit_pix_buf{};
  void* vit_pix_vaddr = nullptr;
  bm_device_mem_t vit_pos_buf{};
  void* vit_pos_vaddr = nullptr;
  bm_device_mem_t vit_reorder_buf{};
  void* vit_reorder_vaddr = nullptr;
  bm_device_mem_t vit_win_buf{};
  void* vit_win_vaddr = nullptr;
  bm_device_mem_t vit_mask_pre_buf{};
  void* vit_mask_pre_vaddr = nullptr;
  bm_device_mem_t vit_mask_post_buf{};
  void* vit_mask_post_vaddr = nullptr;
  bm_device_mem_t vit_out_buf{};
  void* vit_out_vaddr = nullptr;

  // Per-session active state (O10 zero-copy multi-slot swappable)
  int length = 0;
  int max_pos = -1;
  int conv_bank = 0;
  bm_device_mem_t conv_stage_buf[2][kNumStages]{};
  bm_device_mem_t conv_buf[2][kNumLinear]{};
  bm_device_mem_t rec_buf[kNumLinear]{};
  void* rec_vaddr[kNumLinear]{};
  bm_device_mem_t pf_rec_tmp{};
  void* pf_rec_tmp_vaddr = nullptr;
  bm_device_mem_t hk_buf[kNumStages]{};
  bm_device_mem_t hv_buf[kNumStages]{};
  int kv_cap = 0;
  int kv_zeroed_end = 0;
  std::vector<bm_device_mem_t> slot_mems;
  std::vector<MappedDevMem> slot_mapped;

  struct SessionSlot {
    int length = 0;
    int max_pos = -1;
    int conv_bank = 0;
    bm_device_mem_t conv_stage_buf[2][kNumStages]{};
    bm_device_mem_t conv_buf[2][kNumLinear]{};
    bm_device_mem_t rec_buf[kNumLinear]{};
    void* rec_vaddr[kNumLinear]{};
    bm_device_mem_t pf_rec_tmp{};
    void* pf_rec_tmp_vaddr = nullptr;
    bm_device_mem_t hk_buf[kNumStages]{};
    bm_device_mem_t hv_buf[kNumStages]{};
    int kv_cap = 0;
    int kv_zeroed_end = 0;
    std::vector<bm_device_mem_t> slot_mems;
    std::vector<MappedDevMem> slot_mapped;
  };
  std::unordered_map<int, std::unique_ptr<SessionSlot>> slots;
  int active_slot_id = 0;
  int next_slot_id = 1;

  // --- Cleanup ---
  ~MiniCPMV47Engine() {
    moe_launcher.shutdown();
    pool.shutdown();
    if (embed_host_mmap && embed_host_mmap != MAP_FAILED) {
      ::munmap(embed_host_mmap, embed_host_mmap_size);
      embed_host_mmap = nullptr;
    }
    auto it0 = slots.find(active_slot_id);
    if (it0 != slots.end()) {
      swap_slot_with_active(*it0->second);
    }
    for (auto& kv : slots) {
      free_slot(*kv.second);
    }
    slots.clear();
    for (auto it = owned_mapped.rbegin(); it != owned_mapped.rend(); ++it) {
      if (it->vaddr && dev) {
        bm_mem_unmap_device_mem(dev, it->vaddr, static_cast<int>(it->map_size));
      }
      if (dev) bm_free_device(dev, it->mem);
    }
    owned_mapped.clear();
    for (auto it = owned_mems.rbegin(); it != owned_mems.rend(); ++it) {
      if (dev) bm_free_device(dev, *it);
    }
    owned_mems.clear();
    if (rt) {
      bmrt_destroy(rt);
      rt = nullptr;
    }
    if (dev) {
      bm_dev_free(dev);
      dev = nullptr;
    }
  }

  // --- Memory helpers ---
  bool alloc_raw(std::vector<bm_device_mem_t>& reg, bm_device_mem_t* out, size_t bytes) {
    if (bytes == 0 || bytes > 0x7FFFF000ull) return false;
    if (bm_malloc_device_byte(dev, out, static_cast<unsigned int>(bytes)) != BM_SUCCESS) {
      return false;
    }
    reg.push_back(*out);
    return true;
  }

  bool alloc_mapped_raw(std::vector<MappedDevMem>& reg, bm_device_mem_t* out, void** vaddr_out,
                        size_t req_bytes, bool cached) {
    const size_t sz = align_4k(req_bytes);
    if (sz == 0 || sz > 0x7FFFF000ull) return false;
    if (bm_malloc_device_byte(dev, out, static_cast<unsigned int>(sz)) != BM_SUCCESS) {
      return false;
    }
    if ((out->u.device.device_addr & (kPageSize - 1u)) != 0) {
      bm_free_device(dev, *out);
      *out = bm_device_mem_t{};
      return false;
    }
    unsigned long long va = 0;
    bm_status_t st = cached ? bm_mem_mmap_device_mem(dev, out, &va)
                            : bm_mem_mmap_device_mem_no_cache(dev, out, &va);
    if (st != BM_SUCCESS || va == 0) {
      bm_free_device(dev, *out);
      *out = bm_device_mem_t{};
      return false;
    }
    void* ptr = reinterpret_cast<void*>(va);
    reg.push_back(MappedDevMem{*out, ptr, sz, cached});
    if (vaddr_out) *vaddr_out = ptr;
    return true;
  }

  bool alloc(bm_device_mem_t* out, size_t bytes) { return alloc_raw(owned_mems, out, bytes); }

  bool alloc_mapped(bm_device_mem_t* out, void** vaddr_out, size_t req_bytes, bool cached) {
    return alloc_mapped_raw(owned_mapped, out, vaddr_out, req_bytes, cached);
  }

  bool read_cached(bm_device_mem_t& mem, const void* vaddr, void* dst, size_t bytes, size_t offset = 0) {
    if (bytes == 0) return true;
    if (bm_mem_invalidate_partial_device_mem(dev, &mem, static_cast<unsigned int>(offset),
                                             static_cast<unsigned int>(bytes)) != BM_SUCCESS) {
      return false;
    }
    std::memcpy(dst, static_cast<const uint8_t*>(vaddr) + offset, bytes);
    return true;
  }

  bool flush_cached(bm_device_mem_t& mem, size_t bytes, size_t offset = 0) {
    if (bytes == 0) return true;
    return bm_mem_flush_partial_device_mem(dev, &mem, static_cast<unsigned int>(offset),
                                           static_cast<unsigned int>(bytes)) == BM_SUCCESS;
  }

  bool launch(const bm_net_info_t* net, const bm_tensor_t* ins, bm_tensor_t* outs) {
    if (hw_fault || failed) return false;
    bool ok = bmrt_launch_tensor_ex(rt, net->name, ins, net->input_num, outs, net->output_num, true, true);
    if (!ok) {
      hw_fault = true;
      failed = true;
    }
    return ok;
  }

  bool sync_dev() {
    if (hw_fault || failed) return false;
    if (bm_thread_sync(dev) != BM_SUCCESS) {
      hw_fault = true;
      failed = true;
      return false;
    }
    return true;
  }

  // --- Size accounting ---
  size_t linear_state_bytes() const {
    const size_t conv_b = size_t(kNumStages) * 2u * size_t(kLinearPerStage) * kConvDim * kConvK * 2u;
    const size_t rec_b = size_t(kNumLinear + 1) * kRecElems * 2u;
    return conv_b + rec_b;
  }

  size_t kv_bytes_per_token() const { return size_t(kNumStages) * 2u * kKvRowBytes; }

  int initial_kv_cap() const {
    const int cap_max = std::max(64, std::min(capacity, max_stage_win > 0 ? max_stage_win : capacity));
    return std::min(cap_max, 2048);
  }

  size_t slot_base_ion_bytes() const {
    return linear_state_bytes() + size_t(kNumStages) * 2u * align_4k(size_t(initial_kv_cap()) * kKvRowBytes);
  }

  // --- Lazy ION KV allocation & hardware zeroing (100% NaN-proof) ---
  bool zero_kv_range(bm_device_mem_t hk[kNumStages], bm_device_mem_t hv[kNumStages],
                     int row_start, int row_end) {
    if (row_end <= row_start) return true;
    const size_t off_b = size_t(row_start) * kKvRowBytes;
    const size_t len_b = size_t(row_end - row_start) * kKvRowBytes;
    int z = 0;
    for (int s = 0; s < kNumStages; ++s) {
      if (bm_memset_device_ext(dev, &z, 1, view_mem(hk[s], off_b, len_b)) != BM_SUCCESS ||
          bm_memset_device_ext(dev, &z, 1, view_mem(hv[s], off_b, len_b)) != BM_SUCCESS) {
        hw_fault = true;
        failed = true;
        return false;
      }
      if (((s & 3) == 3) || (s + 1 == kNumStages)) {
        if (!sync_dev()) return false;
      }
    }
    return true;
  }

  int choose_kv_target(int req, int cap_max) const {
    const int floor_cap = std::min(cap_max, std::max(initial_kv_cap(), req));
    // Snap KV capacity to the smallest compiled Decode stage window >= floor_cap so +256
    // headroom windows (e.g. 4352, 16640, 33024, 65792) allocate tight ION without jumping 2x
    // (e.g. 65792 -> 131072 saving ~1.25 GiB ION at 64K on 32GB boards).
    int best_win = INT_MAX;
    for (int w : stage_wins[0]) {
      if (w >= floor_cap && w <= cap_max && w < best_win) best_win = w;
    }
    if (best_win != INT_MAX) return best_win;
    int target = std::max(initial_kv_cap(), 2048);
    while (target < floor_cap && target < cap_max) {
      if (target >= cap_max / 2) {
        target = cap_max;
      } else {
        target *= 2;
      }
    }
    return std::max(target, floor_cap);
  }

  bool ensure_kv_capacity_and_zero(int need_rows) {
    if (failed) return false;
    const int cap_max = std::max(64, std::max(capacity, max_stage_win));
    const int req = std::min(cap_max, std::max(need_rows, 64));
    if (kv_cap < req) {
      const int target = choose_kv_target(req, cap_max);
      const size_t alloc_b = align_4k(size_t(target) * kKvRowBytes);
      bm_device_mem_t new_hk[kNumStages]{};
      bm_device_mem_t new_hv[kNumStages]{};
      auto cleanup_new = [&]() {
        for (int s = 0; s < kNumStages; ++s) {
          if (new_hv[s].size > 0) bm_free_device(dev, new_hv[s]);
          if (new_hk[s].size > 0) bm_free_device(dev, new_hk[s]);
        }
      };
      for (int s = 0; s < kNumStages; ++s) {
        if (bm_malloc_device_byte(dev, &new_hk[s], static_cast<unsigned int>(alloc_b)) != BM_SUCCESS ||
            bm_malloc_device_byte(dev, &new_hv[s], static_cast<unsigned int>(alloc_b)) != BM_SUCCESS) {
          cleanup_new();
          return false;
        }
      }
      if (length > 0 && kv_cap > 0) {
        const size_t copy_b = size_t(length) * kKvRowBytes;
        for (int s = 0; s < kNumStages; ++s) {
          if (bm_memcpy_d2d_byte(dev, new_hk[s], 0, hk_buf[s], 0, copy_b) != BM_SUCCESS ||
              bm_memcpy_d2d_byte(dev, new_hv[s], 0, hv_buf[s], 0, copy_b) != BM_SUCCESS) {
            cleanup_new();
            hw_fault = true;
            failed = true;
            return false;
          }
          if (((s & 3) == 3) || (s + 1 == kNumStages)) {
            if (!sync_dev()) {
              cleanup_new();
              return false;
            }
          }
        }
      }
      for (int s = 0; s < kNumStages; ++s) {
        if (hv_buf[s].size > 0) bm_free_device(dev, hv_buf[s]);
        if (hk_buf[s].size > 0) bm_free_device(dev, hk_buf[s]);
        hk_buf[s] = new_hk[s];
        hv_buf[s] = new_hv[s];
      }
      kv_cap = target;
      kv_zeroed_end = length;
    }
    if (kv_zeroed_end < req) {
      const int start = std::max(kv_zeroed_end, length);
      const int end = std::min(kv_cap, std::max(req, start + 256));
      if (end > start) {
        if (!zero_kv_range(hk_buf, hv_buf, start, end)) return false;
      }
      kv_zeroed_end = std::max(kv_zeroed_end, end);
    }
    return true;
  }

  // --- Slot lifecycle ---
  void free_slot(SessionSlot& sl) {
    for (int s = 0; s < kNumStages; ++s) {
      if (sl.hv_buf[s].size > 0 && dev) {
        bm_free_device(dev, sl.hv_buf[s]);
        sl.hv_buf[s] = bm_device_mem_t{};
      }
      if (sl.hk_buf[s].size > 0 && dev) {
        bm_free_device(dev, sl.hk_buf[s]);
        sl.hk_buf[s] = bm_device_mem_t{};
      }
    }
    sl.kv_cap = 0;
    sl.kv_zeroed_end = 0;
    for (auto it = sl.slot_mapped.rbegin(); it != sl.slot_mapped.rend(); ++it) {
      if (it->vaddr && dev) {
        bm_mem_unmap_device_mem(dev, it->vaddr, static_cast<int>(it->map_size));
      }
      if (dev) bm_free_device(dev, it->mem);
    }
    sl.slot_mapped.clear();
    for (auto it = sl.slot_mems.rbegin(); it != sl.slot_mems.rend(); ++it) {
      if (dev) bm_free_device(dev, *it);
    }
    sl.slot_mems.clear();
  }

  bool alloc_slot(SessionSlot& sl) {
    bool ok = true;
    const size_t one_conv = size_t(kConvDim) * kConvK * 2u;
    for (int b = 0; b < 2; ++b) {
      for (int s = 0; s < kNumStages; ++s) {
        ok &= alloc_raw(sl.slot_mems, &sl.conv_stage_buf[b][s], size_t(kLinearPerStage) * one_conv);
        for (int j = 0; j < kLinearPerStage; ++j) {
          sl.conv_buf[b][s * kLinearPerStage + j] =
              view_mem(sl.conv_stage_buf[b][s], size_t(j) * one_conv, one_conv);
        }
      }
    }
    for (int i = 0; i < kNumLinear; ++i) {
      ok &= alloc_mapped_raw(sl.slot_mapped, &sl.rec_buf[i], &sl.rec_vaddr[i], kRecElems * 2u, /*cached=*/true);
    }
    ok &= alloc_mapped_raw(sl.slot_mapped, &sl.pf_rec_tmp, &sl.pf_rec_tmp_vaddr, kRecElems * 2u, /*cached=*/true);

    const int init_cap = initial_kv_cap();
    const size_t kv_bytes = align_4k(size_t(init_cap) * kKvRowBytes);
    for (int s = 0; ok && s < kNumStages; ++s) {
      if (bm_malloc_device_byte(dev, &sl.hk_buf[s], static_cast<unsigned int>(kv_bytes)) != BM_SUCCESS ||
          bm_malloc_device_byte(dev, &sl.hv_buf[s], static_cast<unsigned int>(kv_bytes)) != BM_SUCCESS) {
        ok = false;
        break;
      }
    }
    if (!ok) {
      free_slot(sl);
      return false;
    }
    sl.kv_cap = init_cap;
    sl.kv_zeroed_end = 0;
    return true;
  }

  bool zero_slot_state(SessionSlot& sl) {
    std::vector<uint8_t> z(size_t(kLinearPerStage) * kConvDim * kConvK * 2u, 0);
    for (int s = 0; s < kNumStages; ++s) {
      if (bm_memcpy_s2d_partial(dev, sl.conv_stage_buf[0][s], z.data(),
                                static_cast<unsigned int>(z.size())) != BM_SUCCESS) {
        return false;
      }
    }
    auto zero_recs = [&](int lo, int hi) {
      for (int i = lo; i < hi; ++i) {
        std::memset(sl.rec_vaddr[i], 0, kRecElems * 2u);
      }
    };
    if (pool.started && pool.num_threads > 1) {
      pool.run_n(std::min(4, pool.num_threads), [&](int tid, int nt) {
        zero_recs((kNumLinear * tid) / nt, (kNumLinear * (tid + 1)) / nt);
      });
    } else {
      zero_recs(0, kNumLinear);
    }
    for (int i = 0; i < kNumLinear; ++i) {
      if (!flush_cached(sl.rec_buf[i], kRecElems * 2u)) return false;
    }
    if (sl.kv_cap > 0) {
      if (!zero_kv_range(sl.hk_buf, sl.hv_buf, 0, sl.kv_cap)) return false;
      sl.kv_zeroed_end = sl.kv_cap;
    }
    sl.length = 0;
    sl.max_pos = -1;
    sl.conv_bank = 0;
    return true;
  }

  void swap_slot_with_active(SessionSlot& sl) {
    std::swap(length, sl.length);
    std::swap(max_pos, sl.max_pos);
    std::swap(conv_bank, sl.conv_bank);
    for (int b = 0; b < 2; ++b) {
      for (int s = 0; s < kNumStages; ++s) std::swap(conv_stage_buf[b][s], sl.conv_stage_buf[b][s]);
      for (int i = 0; i < kNumLinear; ++i) std::swap(conv_buf[b][i], sl.conv_buf[b][i]);
    }
    for (int i = 0; i < kNumLinear; ++i) {
      std::swap(rec_buf[i], sl.rec_buf[i]);
      std::swap(rec_vaddr[i], sl.rec_vaddr[i]);
    }
    std::swap(pf_rec_tmp, sl.pf_rec_tmp);
    std::swap(pf_rec_tmp_vaddr, sl.pf_rec_tmp_vaddr);
    for (int s = 0; s < kNumStages; ++s) {
      std::swap(hk_buf[s], sl.hk_buf[s]);
      std::swap(hv_buf[s], sl.hv_buf[s]);
    }
    std::swap(kv_cap, sl.kv_cap);
    std::swap(kv_zeroed_end, sl.kv_zeroed_end);
    slot_mems.swap(sl.slot_mems);
    slot_mapped.swap(sl.slot_mapped);
  }

  int create_session() {
    if (failed) return -1;
    std::unique_ptr<SessionSlot> sl(new (std::nothrow) SessionSlot);
    if (!sl || !alloc_slot(*sl)) return -1;
    if (!zero_slot_state(*sl)) {
      free_slot(*sl);
      return -1;
    }
    const int sid = next_slot_id++;
    slots.emplace(sid, std::move(sl));
    return sid;
  }

  bool select_session(int slot_id) {
    if (failed) return false;
    if (slot_id == active_slot_id) return true;
    auto it_dst = slots.find(slot_id);
    if (it_dst == slots.end()) return false;
    dec_mask_cached_win = 0;
    dec_mask_cached_pos = -1;
    fa_mask_c_pos = -1;
    auto it_cur = slots.find(active_slot_id);
    if (it_cur != slots.end()) {
      swap_slot_with_active(*it_cur->second);
    }
    swap_slot_with_active(*it_dst->second);
    active_slot_id = slot_id;
    return true;
  }

  bool destroy_session(int slot_id) {
    if (slot_id <= 0) return false;
    auto it = slots.find(slot_id);
    if (it == slots.end()) return false;
    if (slot_id == active_slot_id) {
      if (!select_session(0)) return false;
      it = slots.find(slot_id);
      if (it == slots.end()) return false;
    }
    free_slot(*it->second);
    slots.erase(it);
    return true;
  }

  bool reset() {
    if (failed) return false;
    dec_mask_cached_win = 0;
    dec_mask_cached_pos = -1;
    fa_mask_c_pos = -1;

    std::vector<uint8_t> z(size_t(kLinearPerStage) * kConvDim * kConvK * 2u, 0);
    for (int s = 0; s < kNumStages; ++s) {
      if (bm_memcpy_s2d_partial(dev, conv_stage_buf[0][s], z.data(),
                                static_cast<unsigned int>(z.size())) != BM_SUCCESS) {
        return false;
      }
    }
    auto zero_recs = [&](int lo, int hi) {
      for (int i = lo; i < hi; ++i) std::memset(rec_vaddr[i], 0, kRecElems * 2u);
    };
    if (pool.started && pool.num_threads > 1) {
      pool.run_n(std::min(4, pool.num_threads), [&](int tid, int nt) {
        zero_recs((kNumLinear * tid) / nt, (kNumLinear * (tid + 1)) / nt);
      });
    } else {
      zero_recs(0, kNumLinear);
    }
    for (int i = 0; i < kNumLinear; ++i) {
      if (!flush_cached(rec_buf[i], kRecElems * 2u)) return false;
    }
    // Zero any previously written KV rows (and ensure at least initial_kv_cap zeroed)
    const int z_rows = std::min(kv_cap, std::max(length, initial_kv_cap()));
    if (z_rows > 0) {
      if (!zero_kv_range(hk_buf, hv_buf, 0, z_rows)) return false;
      kv_zeroed_end = std::max(kv_zeroed_end, z_rows);
    }
    length = 0;
    max_pos = -1;
    conv_bank = 0;
    return true;
  }

  // --- CPU W8 embedding loader ---
  bool load_embed_w8(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
      std::fprintf(stderr, "[mc47] failed to open %s\n", path.c_str());
      return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(EmbedW8Header))) {
      ::close(fd);
      return false;
    }
    const uint64_t fbytes = static_cast<uint64_t>(st.st_size);
    EmbedW8Header hdr{};
    if (::pread(fd, &hdr, sizeof(hdr), 0) != static_cast<ssize_t>(sizeof(hdr))) {
      ::close(fd);
      return false;
    }
    if (hdr.hidden_size != kHidden || hdr.vocab_size == 0 || hdr.vocab_size > kPaddedVocab ||
        !validate_embed_header(hdr, fbytes, hdr.vocab_size, kHidden)) {
      std::fprintf(stderr, "[mc47] invalid embed_w8 header in %s (vocab=%u hidden=%u)\n",
                   path.c_str(), hdr.vocab_size, hdr.hidden_size);
      ::close(fd);
      return false;
    }
    void* mp = ::mmap(nullptr, static_cast<size_t>(fbytes), PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (mp == MAP_FAILED) return false;
    ::madvise(mp, static_cast<size_t>(fbytes), MADV_WILLNEED);
    embed_hdr = hdr;
    embed_host_mmap = mp;
    embed_host_mmap_size = static_cast<size_t>(fbytes);
    embed_data = static_cast<const uint8_t*>(mp) + hdr.data_offset;
    vocab_size = static_cast<int>(hdr.vocab_size);
    return true;
  }

  inline void lookup_embed_bf16(int32_t tok, uint16_t* dst_2048) const {
    const uint8_t* row = embed_data + static_cast<size_t>(tok) * embed_hdr.row_stride;
    embed_unpack_row_bf16(row, kHidden, dst_2048);
  }

  // --- Pre-interleaved W4BF16 expert scales (0x4100, scale) for 18-IO 4x MoE ---
  bool init_packed_expert_scales() {
    if (!has_batched_pf || !exp_mlp_packed_scales) return true;
    const char* env = std::getenv("CV_MC47_PACKED_SCALES");
    std::string mode = (env && env[0]) ? std::string(env) : std::string("auto");
    bool want_ion = true;
    if (mode == "host") {
      want_ion = false;
    } else if (mode == "auto") {
      const uint64_t free_ion = read_ion_npu_free_bytes();
      want_ion = (free_ion == 0 || free_ion >= (3ull << 30));
    }

    bool ion_ok = want_ion;
    if (ion_ok) {
      for (int lid = 0; lid < kNumLayers; ++lid) {
        if (bm_malloc_device_byte(dev, &pf_exp_packed_scales_ion[lid],
                                  static_cast<unsigned int>(kPackedScaleLayerBytes)) != BM_SUCCESS) {
          ion_ok = false;
          for (int k = 0; k < lid; ++k) {
            bm_free_device(dev, pf_exp_packed_scales_ion[k]);
            pf_exp_packed_scales_ion[k] = bm_device_mem_t{};
          }
          break;
        }
      }
      if (ion_ok) {
        for (int lid = 0; lid < kNumLayers; ++lid) {
          owned_mems.push_back(pf_exp_packed_scales_ion[lid]);
        }
      }
    }
    exp_packed_scales_resident = ion_ok;
    if (!exp_packed_scales_resident) {
      if (!alloc_mapped(&pf_exp_packed_scales_scratch, &pf_exp_packed_scales_scratch_vaddr,
                        kPackedScaleLayerBytes, /*cached=*/false)) {
        return false;
      }
      pf_exp_packed_scales_scratch_lid = -1;
    }

    constexpr size_t kRawLayerElems = 256u * 8192u;
    constexpr size_t kRawLayerBytes = kRawLayerElems * 2u;  // 4 MiB
    std::vector<uint16_t> raw_gs(kRawLayerElems);
    std::vector<uint16_t> raw_us(kRawLayerElems);
    std::vector<uint16_t> raw_ds(kRawLayerElems);
    std::vector<uint16_t> packed_tmp;
    if (exp_packed_scales_resident) packed_tmp.resize(256u * kPackedScaleExpertElems);

    for (int lid = 0; lid < kNumLayers; ++lid) {
      const auto& c = layer_exp_coeff[lid];
      if (bm_memcpy_d2s_partial(dev, raw_gs.data(), bm_mem_from_device(c.gs, kRawLayerBytes),
                                static_cast<unsigned int>(kRawLayerBytes)) != BM_SUCCESS ||
          bm_memcpy_d2s_partial(dev, raw_us.data(), bm_mem_from_device(c.us, kRawLayerBytes),
                                static_cast<unsigned int>(kRawLayerBytes)) != BM_SUCCESS ||
          bm_memcpy_d2s_partial(dev, raw_ds.data(), bm_mem_from_device(c.ds, kRawLayerBytes),
                                static_cast<unsigned int>(kRawLayerBytes)) != BM_SUCCESS) {
        return false;
      }
      uint16_t* dst_layer = nullptr;
      if (exp_packed_scales_resident) {
        dst_layer = packed_tmp.data();
      } else {
        pf_exp_packed_scales_host[lid].resize(256u * kPackedScaleExpertElems);
        dst_layer = pf_exp_packed_scales_host[lid].data();
      }
      auto pack_experts = [&](int e_lo, int e_hi) {
        for (int e = e_lo; e < e_hi; ++e) {
          uint16_t* dst_e = dst_layer + size_t(e) * kPackedScaleExpertElems;
          const uint16_t* gs_e = raw_gs.data() + size_t(e) * 8192u;
          const uint16_t* us_e = raw_us.data() + size_t(e) * 8192u;
          const uint16_t* ds_e = raw_ds.data() + size_t(e) * 8192u;
          uint16_t* out_gs = dst_e;
          uint16_t* out_us = dst_e + 16384u;
          uint16_t* out_ds = dst_e + 32768u;
          for (int i = 0; i < 32; ++i) {
            for (int l = 0; l < 16; ++l) {
              const size_t s_off = (size_t(l) * 32u + size_t(i)) * 16u;
              const size_t d_off = (size_t(i) * 16u + size_t(l)) * 32u;
              for (int g = 0; g < 16; ++g) {
                out_gs[d_off + size_t(g) * 2u + 0u] = 0x4100u;
                out_gs[d_off + size_t(g) * 2u + 1u] = gs_e[s_off + size_t(g)];
                out_us[d_off + size_t(g) * 2u + 0u] = 0x4100u;
                out_us[d_off + size_t(g) * 2u + 1u] = us_e[s_off + size_t(g)];
              }
            }
          }
          for (int h = 0; h < kHidden; ++h) {
            uint16_t* d = out_ds + size_t(h) * 8u;
            for (int g = 0; g < 4; ++g) {
              d[size_t(g) * 2u + 0u] = 0x4100u;
              d[size_t(g) * 2u + 1u] = ds_e[size_t(g) * kHidden + size_t(h)];
            }
          }
        }
      };
      if (pool.started && pool.num_threads > 1) {
        pool.run([&](int tid, int nt) { pack_experts((256 * tid) / nt, (256 * (tid + 1)) / nt); });
      } else {
        pack_experts(0, 256);
      }
      if (exp_packed_scales_resident) {
        if (bm_memcpy_s2d_partial(dev, pf_exp_packed_scales_ion[lid], dst_layer,
                                  static_cast<unsigned int>(kPackedScaleLayerBytes)) != BM_SUCCESS) {
          return false;
        }
      }
    }
    return true;
  }

  uint64_t ensure_packed_scales_for_layer(int lid) {
    if (exp_packed_scales_resident) {
      return bm_mem_get_device_addr(pf_exp_packed_scales_ion[lid]);
    }
    if (pf_exp_packed_scales_scratch_lid != lid) {
      std::memcpy(pf_exp_packed_scales_scratch_vaddr, pf_exp_packed_scales_host[lid].data(),
                  kPackedScaleLayerBytes);
      cpu_dsb_sy();
      pf_exp_packed_scales_scratch_lid = lid;
    }
    return bm_mem_get_device_addr(pf_exp_packed_scales_scratch);
  }

  // --- Stage pickers ---
  int pick_decode_stage(int s, int need_kv) const {
    const auto& ws = stage_wins[s];
    int best = -1;
    int best_w = INT_MAX;
    for (size_t i = 0; i < ws.size(); ++i) {
      if (ws[i] >= need_kv && ws[i] < best_w) {
        best_w = ws[i];
        best = static_cast<int>(i);
      }
    }
    return best;
  }

  int pick_pf_len_stage(int L) const {
    for (size_t i = 0; i < pf_lens.size(); ++i) {
      if (pf_lens[i] == L) return static_cast<int>(i);
    }
    return -1;
  }

  int pick_pf_gdn_stage_le(int rem) const {
    int best = -1;
    int best_L = 0;
    for (size_t i = 0; i < pf_gdn_lens.size(); ++i) {
      if (pf_gdn_lens[i] <= rem && pf_gdn_lens[i] > best_L) {
        best_L = pf_gdn_lens[i];
        best = static_cast<int>(i);
      }
    }
    return best;
  }

  int pick_pf_fa_slice(int rem_valid, int rem_pad, int total_kv) const {
    int best = -1;
    int best_cov = -1;
    int best_mk = INT_MAX;
    for (size_t i = 0; i < pf_fa_configs.size(); ++i) {
      const int mq = pf_fa_configs[i].first;
      const int mk = pf_fa_configs[i].second;
      if (mk < total_kv || mq > rem_pad) continue;
      const int cov = std::min(mq, rem_valid);
      if (cov > best_cov || (cov == best_cov && mk < best_mk) ||
          (cov == best_cov && mk == best_mk && mq < pf_fa_configs[size_t(best)].first)) {
        best_cov = cov;
        best_mk = mk;
        best = static_cast<int>(i);
      }
    }
    return best;
  }

  bool can_tile_causal_fa(int valid_L, int pad_L, int total_kv) const {
    if (!pf_fa_net || pf_fa_configs.empty()) return false;
    int off = 0;
    while (off < valid_L) {
      const int st = pick_pf_fa_slice(valid_L - off, pad_L - off, total_kv);
      if (st < 0) return false;
      const int mq = pf_fa_configs[size_t(st)].first;
      const int step = std::min(mq, valid_L - off);
      if (step <= 0) return false;
      off += step;
    }
    return true;
  }

  int pick_pf_exp_stage(int rows) const {
    int best = -1;
    int best_m = INT_MAX;
    for (size_t i = 0; i < pf_exp_lens.size(); ++i) {
      const int m = pf_exp_lens[i];
      if (m >= rows && m < best_m) {
        best_m = m;
        best = static_cast<int>(i);
      }
    }
    return best;
  }

  int pick_pf_exp_2x_stage(int M) const {
    for (size_t i = 0; i < pf_exp_2x_lens.size(); ++i) {
      if (pf_exp_2x_lens[i] == M) return static_cast<int>(i);
    }
    return -1;
  }

  int pick_pf_exp_4x_stage(int M) const {
    for (size_t i = 0; i < pf_exp_4x_lens.size(); ++i) {
      if (pf_exp_4x_lens[i] == M) return static_cast<int>(i);
    }
    return -1;
  }

  int pick_pf_row_gather_stage(int rows) const {
    int best = -1;
    int best_r = INT_MAX;
    for (size_t i = 0; i < pf_row_gather_lens.size(); ++i) {
      const int r = pf_row_gather_lens[i];
      if (r >= rows && r < best_r) {
        best_r = r;
        best = static_cast<int>(i);
      }
    }
    return best;
  }

  // --- Decode single-burst (12 launches, 1 sync, 0 mid-token syncs) ---
  bool launch_lm_head(bm_device_mem_t x_final) {
    const auto& st = lm_head_net->stages[0];
    bm_tensor_t in0 = make_t(x_final, lm_head_net->input_dtypes[0], st.input_shapes[0]);
    bm_tensor_t outs[kLmChunks + 2];
    for (int i = 0; i < kLmChunks; ++i) {
      outs[i] = make_t(lm_out_buf[i], lm_head_net->output_dtypes[i], st.output_shapes[i]);
    }
    if (use_lm_argmax) {
      outs[kLmChunks] = make_t(lm_am_val_dev, lm_head_net->output_dtypes[kLmChunks], st.output_shapes[kLmChunks]);
      outs[kLmChunks + 1] =
          make_t(lm_am_idx_dev, lm_head_net->output_dtypes[kLmChunks + 1], st.output_shapes[kLmChunks + 1]);
    }
    return launch(lm_head_net, &in0, outs);
  }

  bool read_logits_and_argmax(int* out_token, float* out_logits_opt) {
    if (use_lm_argmax && !out_logits_opt) {
      float vals[kLmChunks]{};
      int32_t idxs[kLmChunks]{};
      if (lm_head_net->output_dtypes[kLmChunks] == BM_BFLOAT16) {
        uint16_t raw_v[kLmChunks]{};
        if (!read_cached(lm_am_val_dev, lm_am_val_vaddr, raw_v, sizeof(raw_v))) return false;
        for (int c = 0; c < kLmChunks; ++c) vals[c] = bf16_to_f32(raw_v[c]);
      } else {
        if (!read_cached(lm_am_val_dev, lm_am_val_vaddr, vals, sizeof(vals))) return false;
      }
      if (lm_head_net->output_dtypes[kLmChunks + 1] == BM_FLOAT32) {
        float raw_i[kLmChunks]{};
        if (!read_cached(lm_am_idx_dev, lm_am_idx_vaddr, raw_i, sizeof(raw_i))) return false;
        for (int c = 0; c < kLmChunks; ++c) idxs[c] = static_cast<int32_t>(std::lround(raw_i[c]));
      } else {
        if (!read_cached(lm_am_idx_dev, lm_am_idx_vaddr, idxs, sizeof(idxs))) return false;
      }
      int best_chunk = 0;
      for (int c = 1; c < kLmChunks; ++c) {
        if (vals[c] > vals[best_chunk]) best_chunk = c;
      }
      int tok = best_chunk * lm_chunk + idxs[best_chunk];
      if (tok < 0 || tok >= vocab_size) tok = std::max(0, std::min(vocab_size - 1, tok));
      if (out_token) *out_token = tok;
      return true;
    }
    const int padded_v = kLmChunks * lm_chunk;
    if (static_cast<int>(h_logits_bf16.size()) != padded_v) h_logits_bf16.resize(size_t(padded_v));
    for (int i = 0; i < kLmChunks; ++i) {
      if (bm_memcpy_d2s_partial(dev, h_logits_bf16.data() + size_t(i) * lm_chunk, lm_out_buf[i],
                                static_cast<unsigned int>(size_t(lm_chunk) * 2u)) != BM_SUCCESS) {
        return false;
      }
    }
    int best_id = 0;
    float best_val = -1e30f;
    const uint16_t* p = h_logits_bf16.data();
    for (int i = 0; i < vocab_size; ++i) {
      const float v = bf16_to_f32(p[i]);
      if (out_logits_opt) out_logits_opt[i] = v;
      if (v > best_val) {
        best_val = v;
        best_id = i;
      }
    }
    if (out_token) *out_token = best_id;
    return true;
  }

  void update_decode_mask(int win, int pos) {
    uint16_t* mp = static_cast<uint16_t*>(dec_mask_vaddr);
    if (dec_mask_cached_win == win && dec_mask_cached_pos + 1 == pos) {
      mp[pos] = 0u;  // bf16(0.0f) == 0x0000
      cpu_dsb_sy();
      dec_mask_cached_pos = pos;
      return;
    }
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);
    const int valid_n = std::min(win, pos + 1);
    if (valid_n > 0) std::memset(mp, 0, size_t(valid_n) * 2u);
    for (int i = valid_n; i < win; ++i) mp[i] = bf_neg;
    cpu_dsb_sy();
    dec_mask_cached_win = win;
    dec_mask_cached_pos = pos;
  }

  bool decode_one(int32_t tok, const int32_t* pos3_one, const float* img_embed_opt,
                  bool compute_logits, int* out_next, float* out_logits) {
    if (failed || length >= capacity) return false;
    const int pos = length;
    const int st_idx = pick_decode_stage(0, pos + 1);
    if (st_idx < 0) return false;
    const int win = stage_wins[0][size_t(st_idx)];
    if (!ensure_kv_capacity_and_zero(win)) return false;

    // 1) Write input hidden [1, 1, 2048] BF16 into WC dec_x_buf[0]
    uint16_t* x_dst = static_cast<uint16_t*>(dec_x_vaddr[0]);
    if (img_embed_opt) {
      for (int h = 0; h < kHidden; ++h) x_dst[h] = f32_to_bf16(img_embed_opt[h]);
    } else {
      lookup_embed_bf16(tok, x_dst);
    }

    // 2) Compute M-RoPE cos/sin [1, 1, 1, 64] BF16
    int32_t next_max_pos = max_pos;
    if (pos3_one) {
      const int32_t pt = pos3_one[0], ph = pos3_one[1], pw = pos3_one[2];
      mrope.compute_3d(pt, ph, pw, static_cast<uint16_t*>(dec_cos_vaddr),
                       static_cast<uint16_t*>(dec_sin_vaddr));
      next_max_pos = std::max(next_max_pos, std::max(pt, std::max(ph, pw)));
    } else {
      const int32_t p = max_pos + 1;
      mrope.compute_1d(p, static_cast<uint16_t*>(dec_cos_vaddr),
                       static_cast<uint16_t*>(dec_sin_vaddr));
      next_max_pos = p;
    }

    // 3) Update decode causal mask [1, 1, 1, win] BF16 (1-element incremental write + dsb)
    update_decode_mask(win, pos);

    const int cb_in = conv_bank;
    const int cb_out = 1 - cb_in;

    // 4) Launch 12-graph single async burst: shift_head -> shift_stage_0..8 -> shift_tail -> lm_head
    {
      const auto* net = shift_head_net;
      const auto& st = net->stages[0];
      bm_tensor_t ins[7] = {
          make_t(dec_x_buf[0], net->input_dtypes[0], st.input_shapes[0]),
          make_t(conv_stage_buf[cb_in][0], net->input_dtypes[1], st.input_shapes[1]),
          make_t(rec_buf[0], net->input_dtypes[2], st.input_shapes[2]),
          make_t(rec_buf[1], net->input_dtypes[3], st.input_shapes[3]),
          make_t(rec_buf[2], net->input_dtypes[4], st.input_shapes[4]),
          make_t(dec_cos_buf, net->input_dtypes[5], st.input_shapes[5]),
          make_t(dec_sin_buf, net->input_dtypes[6], st.input_shapes[6]),
      };
      bm_tensor_t outs[5] = {
          make_t(dec_x_buf[1], net->output_dtypes[0], st.output_shapes[0]),
          make_t(conv_stage_buf[cb_out][0], net->output_dtypes[1], st.output_shapes[1]),
          make_t(dec_qg_buf[0], net->output_dtypes[2], st.output_shapes[2]),
          make_t(view_mem(hk_buf[0], size_t(pos) * kKvRowBytes, kKvRowBytes),
                 net->output_dtypes[3], st.output_shapes[3]),
          make_t(view_mem(hv_buf[0], size_t(pos) * kKvRowBytes, kKvRowBytes),
                 net->output_dtypes[4], st.output_shapes[4]),
      };
      if (!launch(net, ins, outs)) return false;
    }

    int x_in = 1;
    int qg_in = 0;
    for (int s = 0; s < kNumStages - 1; ++s) {
      const auto* net = shift_stage_net[s];
      const int s_st = pick_decode_stage(s, pos + 1);
      if (s_st < 0) return false;
      const int s_win = stage_wins[s][size_t(s_st)];
      const auto& st = net->stages[s_st];
      const int l_next = (s + 1) * kLinearPerStage;
      bm_tensor_t ins[11] = {
          make_t(dec_x_buf[x_in], net->input_dtypes[0], st.input_shapes[0]),
          make_t(dec_qg_buf[qg_in], net->input_dtypes[1], st.input_shapes[1]),
          make_t(view_mem(hk_buf[s], 0, size_t(s_win) * kKvRowBytes), net->input_dtypes[2], st.input_shapes[2]),
          make_t(view_mem(hv_buf[s], 0, size_t(s_win) * kKvRowBytes), net->input_dtypes[3], st.input_shapes[3]),
          make_t(view_mem(dec_mask_buf, 0, size_t(s_win) * 2u), net->input_dtypes[4], st.input_shapes[4]),
          make_t(conv_stage_buf[cb_in][s + 1], net->input_dtypes[5], st.input_shapes[5]),
          make_t(rec_buf[l_next + 0], net->input_dtypes[6], st.input_shapes[6]),
          make_t(rec_buf[l_next + 1], net->input_dtypes[7], st.input_shapes[7]),
          make_t(rec_buf[l_next + 2], net->input_dtypes[8], st.input_shapes[8]),
          make_t(dec_cos_buf, net->input_dtypes[9], st.input_shapes[9]),
          make_t(dec_sin_buf, net->input_dtypes[10], st.input_shapes[10]),
      };
      bm_tensor_t outs[5] = {
          make_t(dec_x_buf[1 - x_in], net->output_dtypes[0], st.output_shapes[0]),
          make_t(conv_stage_buf[cb_out][s + 1], net->output_dtypes[1], st.output_shapes[1]),
          make_t(dec_qg_buf[1 - qg_in], net->output_dtypes[2], st.output_shapes[2]),
          make_t(view_mem(hk_buf[s + 1], size_t(pos) * kKvRowBytes, kKvRowBytes),
                 net->output_dtypes[3], st.output_shapes[3]),
          make_t(view_mem(hv_buf[s + 1], size_t(pos) * kKvRowBytes, kKvRowBytes),
                 net->output_dtypes[4], st.output_shapes[4]),
      };
      if (!launch(net, ins, outs)) return false;
      x_in = 1 - x_in;
      qg_in = 1 - qg_in;
    }

    {
      const auto* net = shift_tail_net;
      const int t_st = pick_decode_stage(kNumStages - 1, pos + 1);
      if (t_st < 0) return false;
      const int t_win = stage_wins[kNumStages - 1][size_t(t_st)];
      const auto& st = net->stages[t_st];
      bm_tensor_t ins[5] = {
          make_t(dec_x_buf[x_in], net->input_dtypes[0], st.input_shapes[0]),
          make_t(dec_qg_buf[qg_in], net->input_dtypes[1], st.input_shapes[1]),
          make_t(view_mem(hk_buf[kNumStages - 1], 0, size_t(t_win) * kKvRowBytes),
                 net->input_dtypes[2], st.input_shapes[2]),
          make_t(view_mem(hv_buf[kNumStages - 1], 0, size_t(t_win) * kKvRowBytes),
                 net->input_dtypes[3], st.input_shapes[3]),
          make_t(view_mem(dec_mask_buf, 0, size_t(t_win) * 2u), net->input_dtypes[4], st.input_shapes[4]),
      };
      bm_tensor_t out0 = make_t(dec_x_buf[1 - x_in], net->output_dtypes[0], st.output_shapes[0]);
      if (!launch(net, ins, &out0)) return false;
      x_in = 1 - x_in;
    }

    if (compute_logits) {
      if (!launch_lm_head(dec_x_buf[x_in])) return false;
    }
    if (!sync_dev()) return false;

    conv_bank = cb_out;
    length = pos + 1;
    max_pos = next_max_pos;

    if (compute_logits) {
      return read_logits_and_argmax(out_next, out_logits);
    }
    return true;
  }

  struct BatchGraphs {
    const bm_net_info_t* pre[kNumStages]{};
    const bm_net_info_t* mid[kNumLayers]{};
    const bm_net_info_t* lm = nullptr;
  } graphs[2];
  const bm_net_info_t *batch_fa = nullptr;
  struct BatchBuffer {
    bm_device_mem_t mem{};
    void* ptr = nullptr;
    uint16_t* data() const { return static_cast<uint16_t*>(ptr); }
  } indices, masks;
  bm_device_mem_t pad_conv{}, pad_next{}, pad_rec{}, pad_k{}, pad_v{};
  static constexpr size_t row_bytes = kHidden * 2u;
  bool trace_batch = false, sync_batch = false;
  int in_flight = 0;
  // Each IO_TAG result is a separate tensor, including the small top-k output.
  static constexpr size_t route_stride = kPageSize;
  double submit_us = 0, gdn_us = 0, attn_us = 0, fa_us = 0;
  int unique = 0, submits = 0;

  // Validate all tensor widths before the first asynchronous launch. A
  // promoted FP32 input would otherwise overrun the upstream BF16 view.
  static bool batch_io(const bm_net_info_t* net, int st, const std::vector<int>& in,
                       const std::vector<int>& out, bool lm = false) {
    if (!net || st >= net->stage_num || net->input_num != int(in.size()) ||
        net->output_num != int(out.size())) return false;
    auto fits = [](const bm_shape_t& shape, int count) {
      for (int i = 0; i < shape.num_dims; ++i) {
        if (shape.dims[i] <= 0 || count % shape.dims[i]) return false;
        count /= shape.dims[i];
      }
      return count == 1;
    };
    const auto& stage = net->stages[st];
    for (int i = 0; i < net->input_num; ++i)
      if (net->input_dtypes[i] != BM_BFLOAT16 || !fits(stage.input_shapes[i], in[i])) return false;
    for (int i = 0; i < net->output_num; ++i) {
      auto type = lm && i >= kLmChunks ? (i == kLmChunks ? BM_FLOAT32 : BM_INT32) : BM_BFLOAT16;
      if (net->output_dtypes[i] != type || !fits(stage.output_shapes[i], out[i])) return false;
    }
    return true;
  }

  template<class Lookup>
  bool init_batch(Lookup find) {
    batch_fa = find("minicpmv47_cb_fa");
    if (!batch_fa) return true;
    if (!has_batched_pf || batch_fa->stage_num != int(stage_wins[0].size())) return false;
    for (int st = 0; st < batch_fa->stage_num; ++st) {
      int w = stage_wins[0][st];
      if (!batch_io(batch_fa, st, {kQDim, w*kKvRowElems, w*kKvRowElems, w}, {kQDim})) return false;
    }
    for (int b : {2, 4}) {
      auto& g = graphs[b / 2 - 1];
      const auto suffix = "_b" + std::to_string(b);
      g.lm = find("minicpmv47_cb_lm" + suffix);
      const int h = b*kHidden, q = b*kQDim, chunk = b*lm_chunk;
      if (!batch_io(g.lm, 0, {h}, {chunk, chunk, chunk, chunk, b*kLmChunks, b*kLmChunks}, true))
        return false;
      std::vector<int> linear_in{h}, linear_out{h, b*kTopK}, pre_out{q, q};
      for (int i = 0; i < b; ++i) {
        linear_in.insert(linear_in.end(), {kConvK*kConvDim, kRecElems});
        linear_out.push_back(kConvK*kConvDim);
        pre_out.insert(pre_out.end(), {kKvRowElems, kKvRowElems});
      }
      for (int lid = 0; lid < kNumLayers; ++lid) {
        std::string name = "minicpmv47_cb_L" + std::to_string(lid);
        auto net = find(name + suffix);
        if (lid % 4 == 3) {
          auto pre = find(name + "_pre" + suffix);
          if (!batch_io(pre, 0, {h, b*kRopeDim, b*kRopeDim}, pre_out) ||
              !batch_io(net, 0, {h, q, q}, {h, b*kTopK})) return false;
          g.pre[lid/4] = pre;
        } else if (!batch_io(net, 0, linear_in, linear_out)) {
          return false;
        }
        g.mid[lid] = net;
      }
    }
    auto map = [&](BatchBuffer& buf, size_t bytes, bool cached = true) {
      return alloc_mapped(&buf.mem, &buf.ptr, bytes, cached);
    };
    if (!map(indices, kNumLayers*route_stride) ||
        !map(masks, 4u*max_stage_win*2, false) ||
        !alloc(&pad_conv, kConvK*kConvDim*2) || !alloc(&pad_next, kConvK*kConvDim*2) ||
        !alloc(&pad_rec, kRecElems*2) || !alloc(&pad_k, kKvRowBytes) || !alloc(&pad_v, kKvRowBytes))
      return false;
    int zero = 0;
    for (auto mem : {pad_conv, pad_rec})
      if (bm_memset_device_ext(dev, &zero, 1, mem) != BM_SUCCESS) return false;
    return sync_dev();
  }

  bool batch_launch(const bm_net_info_t* net, int st, const bm_device_mem_t* src,
                    const bm_device_mem_t* dst) {
    bm_tensor_t ins[9], outs[10];
    const auto& s = net->stages[st];
    for (int i = 0; i < net->input_num; ++i)
      ins[i] = make_t(src[i], net->input_dtypes[i], s.input_shapes[i]);
    for (int i = 0; i < net->output_num; ++i)
      outs[i] = make_t(dst[i], net->output_dtypes[i], s.output_shapes[i]);
    if (sync_batch) {
      std::fprintf(stderr, "mc47 launch %s[%d]", net->name, st);
      for (int i = 0; i < net->input_num; ++i)
        std::fprintf(stderr, " %llx", (unsigned long long)bm_mem_get_device_addr(src[i]));
      std::fprintf(stderr, " ->");
      for (int i = 0; i < net->output_num; ++i)
        std::fprintf(stderr, " %llx", (unsigned long long)bm_mem_get_device_addr(dst[i]));
      std::fprintf(stderr, "\n");
    }
    double t = trace_batch ? now_us() : 0;
    if (!launch(net, ins, outs)) return false;
    if (trace_batch) { submit_us += now_us()-t; ++submits; }
    // Stay below the 16-entry hardware mailbox and bound the outstanding
    // work on error. Diagnostic mode fences every graph independently.
    if (++in_flight >= 8 || sync_batch) {
      in_flight = 0;
      if (!sync_dev()) return false;
    }
    return true;
  }

  bool step_batch(const int32_t* ids, const int32_t* tokens, int n, int32_t* next) {
    if (!batch_fa || failed || !ids || !tokens || !next || n < 2 || n > 4) return false;
    const int b = n == 2 ? 2 : 4;
    auto& g = graphs[b/2-1];
    int st[4]{}, win[4]{};
    SessionSlot* lanes[4]{};
    for (int i = 0; i < n; ++i) {
      if (ids[i] <= 0 || !slots.count(ids[i]) || tokens[i] < 0 || tokens[i] >= vocab_size) return false;
      for (int j = 0; j < i; ++j) if (ids[j] == ids[i]) return false;
    }
    for (int i = 0; i < n; ++i) {
      if (!select_session(ids[i]) || length >= capacity) return false;
      st[i] = pick_decode_stage(0, length + 1);
      if (st[i] < 0) return false;
      win[i] = stage_wins[0][st[i]];
      if (!ensure_kv_capacity_and_zero(win[i])) return false;
      lookup_embed_bf16(tokens[i], static_cast<uint16_t*>(pf_x_vaddr[0])+i*kHidden);
      mrope.compute_1d(max_pos+1, static_cast<uint16_t*>(pf_cos_vaddr)+i*kRopeDim,
                        static_cast<uint16_t*>(pf_sin_vaddr)+i*kRopeDim);
      auto mask = masks.data() + i*max_stage_win;
      std::fill_n(mask, length+1, 0);
      std::fill(mask+length+1, mask+win[i], f32_to_bf16(-10000.f));
      lanes[i] = slots.at(ids[i]).get();
    }
    // Return all active slots to the table before taking any ION views.
    if (!select_session(0)) return false;
    if (n < b) {
      std::memset(static_cast<uint16_t*>(pf_x_vaddr[0])+n*kHidden, 0, row_bytes);
      for (void* ptr : {pf_cos_vaddr, pf_sin_vaddr})
        std::memset(static_cast<uint16_t*>(ptr)+n*kRopeDim, 0, kRopeDim*2);
    }
    cpu_dsb_sy();
    submit_us = gdn_us = attn_us = fa_us = 0;
    unique = submits = in_flight = 0;
    sync_batch = std::getenv("CV_MC47_BATCH_SYNC") != nullptr;
    trace_batch = std::getenv("CV_MC47_BATCH_PROFILE") != nullptr;
    const double begin = now_us();
    for (int lid = 0; lid < kNumLayers; ++lid) {
      const double start = trace_batch ? now_us() : 0;
      int s = lid / 4;
      bm_device_mem_t inputs[9] = {view_mem(pf_x_buf[lid%2], 0, b*row_bytes)};
      bm_device_mem_t outputs[6] = {view_mem(pf_x_buf[1-lid%2], 0, b*row_bytes),
                                     view_mem(indices.mem, lid*route_stride, b*kTopK*2)};
      if (lid%4 == 3) {
        bm_device_mem_t pre_in[] = {inputs[0], view_mem(pf_cos_buf, 0, b*kRopeDim*2),
                                    view_mem(pf_sin_buf, 0, b*kRopeDim*2)};
        bm_device_mem_t pre_out[10] = {view_mem(pf_q_buf, 0, b*kQDim*2),
                                       view_mem(pf_gate_buf, 0, b*kQDim*2)};
        for (int i = 0; i < b; ++i) {
          auto sl = lanes[i];
          pre_out[2+2*i] = sl ? view_mem(sl->hk_buf[s], sl->length*kKvRowBytes, kKvRowBytes) : pad_k;
          pre_out[3+2*i] = sl ? view_mem(sl->hv_buf[s], sl->length*kKvRowBytes, kKvRowBytes) : pad_v;
        }
        if (!batch_launch(g.pre[s], 0, pre_in, pre_out)) return false;
        if (trace_batch && !sync_dev()) return false;
        const double fa_start = trace_batch ? now_us() : 0;
        for (int i = 0; i < n; ++i) {
          auto sl = lanes[i];
          bm_device_mem_t fa_in[] = {view_mem(pf_q_buf, i*kQDim*2, kQDim*2),
                                     view_mem(sl->hk_buf[s], 0, win[i]*kKvRowBytes),
                                     view_mem(sl->hv_buf[s], 0, win[i]*kKvRowBytes),
                                     view_mem(masks.mem, i*max_stage_win*2, win[i]*2)};
          auto dst = view_mem(pf_fa_out_buf, i*kQDim*2, kQDim*2);
          if (!batch_launch(batch_fa, st[i], fa_in, &dst)) return false;
        }
        if (trace_batch) {
          if (!sync_dev()) return false;
          fa_us += now_us()-fa_start;
        }
        inputs[1] = view_mem(pf_fa_out_buf, 0, b*kQDim*2);
        inputs[2] = pre_out[1];
      } else {
        int l = 3*s+lid%4;
        for (int i = 0; i < b; ++i) {
          auto sl = lanes[i];
          inputs[1+2*i] = sl ? sl->conv_buf[sl->conv_bank][l] : pad_conv;
          inputs[2+2*i] = sl ? sl->rec_buf[l] : pad_rec;
          outputs[2+i] = sl ? sl->conv_buf[1-sl->conv_bank][l] : pad_next;
        }
      }
      if (!batch_launch(g.mid[lid], 0, inputs, outputs)) return false;
      if (trace_batch) {
        if (!sync_dev()) return false;
        (lid%4 == 3 ? attn_us : gdn_us) += now_us()-start;
      }
    }
    const double lm_start = now_us();
    bm_device_mem_t lm_out[] = {lm_out_buf[0], lm_out_buf[1], lm_out_buf[2], lm_out_buf[3],
                                lm_am_val_dev, lm_am_idx_dev};
    auto hidden = view_mem(pf_x_buf[0], 0, b*row_bytes);
    if (!batch_launch(g.lm, 0, &hidden, lm_out) || !sync_dev()) return false;
    float values[16];
    int32_t idx[16];
    if (!read_cached(lm_am_val_dev, lm_am_val_vaddr, values, n*16) ||
        !read_cached(lm_am_idx_dev, lm_am_idx_vaddr, idx, n*16)) return false;
    for (int i = 0; i < n; ++i) {
      int off = i*kLmChunks;
      int best = std::max_element(values+off, values+off+kLmChunks)-values;
      next[i] = (best-off)*lm_chunk + idx[best];
      if (next[i] < 0 || next[i] >= vocab_size) return false;
      auto sl = lanes[i];
      ++sl->length;
      ++sl->max_pos;
      sl->conv_bank ^= 1;
    }
    if (trace_batch) {
      double end = now_us();
      if (bm_mem_invalidate_partial_device_mem(dev, &indices.mem, 0, kNumLayers*route_stride) != BM_SUCCESS)
        return false;
      for (int l = 0; l < kNumLayers; ++l) {
        bool seen[kNumExperts]{};
        for (int i = 0; i < n*kTopK; ++i) {
          float f = bf16_to_f32(indices.data()[l*(route_stride/2)+i]);
          if (!(f >= 0 && f < kNumExperts)) return false;
          if (!seen[int(f)]) ++unique;
          seen[int(f)] = true;
        }
      }
      std::fprintf(stderr, "MC47,%d,%d,%d,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f\n",
                   n, unique, submits, gdn_us, attn_us-fa_us, fa_us, end-lm_start, submit_us, end-begin);
    }
    return true;
  }

  // --- Batched 4-core static Prefill ---
  struct PfChunk {
    int valid_L = 0;
    int pad_L = 0;
  };

  static double pf_chunk_cost_ms(int valid_L, int pad_L) {
    const double act_exp = 256.0 * (1.0 - std::pow(248.0 / 256.0, double(valid_L)));
    const double moe_ms = 4.3 * act_exp;
    const double fixed_ms = 35.0;
    const double non_moe_ms = 0.52 * double(pad_L);
    const double pad_ov_ms = (pad_L > valid_L) ? 45.0 : 0.0;
    return moe_ms + fixed_ms + non_moe_ms + pad_ov_ms;
  }

  std::vector<PfChunk> plan_pf_chunks(int total_count, int start_pos) const {
    std::vector<PfChunk> plan;
    if (!has_batched_pf || pf_lens.empty() || total_count < pf_lens.front()) return plan;

    const char* pad_env = std::getenv("CV_MC47_PF_PAD_SINGLE");
    const bool can_pad = !(pad_env && std::strcmp(pad_env, "0") == 0);

    const int min_L = pf_lens.front();
    const int max_L = pf_lens.back();

    auto chunk_feasible = [&](int cur_pos, int valid_L, int pad_L) -> bool {
      if (cur_pos + valid_L > capacity) return false;
      return can_tile_causal_fa(valid_L, pad_L, cur_pos + valid_L);
    };

    // 1) Peel full max_L exact chunks (zero padding waste)
    int cur_pos = start_pos;
    int rem = total_count;
    while (rem >= max_L && chunk_feasible(cur_pos, max_L, max_L)) {
      plan.push_back(PfChunk{max_L, max_L});
      cur_pos += max_L;
      rem -= max_L;
    }

    const int aligned = (rem / min_L) * min_L;
    if (aligned < min_L) return plan;

    if (!can_pad) {
      while (rem >= min_L) {
        int chosen = 0;
        for (auto it = pf_lens.rbegin(); it != pf_lens.rend(); ++it) {
          if (*it <= rem && chunk_feasible(cur_pos, *it, *it)) {
            chosen = *it;
            break;
          }
        }
        if (chosen == 0) break;
        plan.push_back(PfChunk{chosen, chosen});
        cur_pos += chosen;
        rem -= chosen;
      }
      return plan;
    }

    // 2) Optimal 1D DP over remaining aligned prefix (< max_L)
    const int n_states = aligned / min_L;
    constexpr double kInf = 1e18;
    constexpr double kPadMarginMs = 60.0;
    std::vector<double> dp(size_t(n_states + 1), kInf);
    std::vector<PfChunk> choice(size_t(n_states + 1), PfChunk{0, 0});
    dp[0] = 0.0;

    for (int s = 1; s <= n_states; ++s) {
      const int r = s * min_L;
      const int pos_for_r = cur_pos + (aligned - r);
      for (auto it = pf_lens.rbegin(); it != pf_lens.rend(); ++it) {
        const int L = *it;
        if (L > r || (L % min_L) != 0) continue;
        const int prev_s = s - (L / min_L);
        if (dp[size_t(prev_s)] >= kInf * 0.5) continue;
        if (!chunk_feasible(pos_for_r, L, L)) continue;
        const double cost = pf_chunk_cost_ms(L, L) + dp[size_t(prev_s)];
        if (cost < dp[size_t(s)]) {
          dp[size_t(s)] = cost;
          choice[size_t(s)] = PfChunk{L, L};
        }
      }
      if (r >= 4) {
        int pad_L = 0;
        for (int L : pf_lens) {
          if (L > r) {
            pad_L = L;
            break;
          }
        }
        if (pad_L > r && chunk_feasible(pos_for_r, r, pad_L)) {
          const double cost = pf_chunk_cost_ms(r, pad_L);
          if (cost + kPadMarginMs < dp[size_t(s)]) {
            dp[size_t(s)] = cost;
            choice[size_t(s)] = PfChunk{r, pad_L};
          }
        }
      }
    }

    if (dp[size_t(n_states)] >= kInf * 0.5) {
      // Fallback greedy
      int r = aligned;
      while (r >= min_L) {
        int chosen = 0;
        for (auto it = pf_lens.rbegin(); it != pf_lens.rend(); ++it) {
          if (*it <= r && chunk_feasible(cur_pos, *it, *it)) {
            chosen = *it;
            break;
          }
        }
        if (chosen == 0) break;
        plan.push_back(PfChunk{chosen, chosen});
        cur_pos += chosen;
        r -= chosen;
      }
      return plan;
    }

    int s = n_states;
    while (s > 0) {
      const PfChunk ch = choice[size_t(s)];
      if (ch.valid_L <= 0) break;
      plan.push_back(ch);
      s -= ch.valid_L / min_L;
    }
    return plan;
  }

  // 18-IO 4x/2x/1x MoE wave pipeline + weight-free pf_res_add
  bool launch_pf_moe_and_add(int lid, int pf_st, int pad_L, int valid_L,
                             bm_device_mem_t res_shared, bm_device_mem_t res_out) {
    const int L = pad_L;
    const int vL = std::min(valid_L, pad_L);
    if (!sync_dev()) return false;

    const size_t mm_valid_bytes = size_t(vL) * kHidden * 2u;
    const auto* mnet = pf_mid_net[lid];
    const bool idx_is_i32 = (mnet->output_dtypes[2] == BM_INT32);
    const bool idx_is_f32 = (mnet->output_dtypes[2] == BM_FLOAT32);
    const bool w_is_f32 = (mnet->output_dtypes[3] == BM_FLOAT32);
    const size_t idx_bytes = size_t(vL) * kTopK * ((idx_is_i32 || idx_is_f32) ? 4u : 2u);
    const size_t w_bytes = size_t(vL) * kTopK * (w_is_f32 ? 4u : 2u);

    if (bm_mem_invalidate_partial_device_mem(dev, &pf_tk_idx_buf, 0,
                                             static_cast<unsigned int>(idx_bytes)) != BM_SUCCESS ||
        bm_mem_invalidate_partial_device_mem(dev, &pf_tk_w_buf, 0,
                                             static_cast<unsigned int>(w_bytes)) != BM_SUCCESS) {
      return false;
    }

    const size_t total_hits = size_t(vL) * kTopK;
    const uint16_t* mm_host = static_cast<const uint16_t*>(pf_mm_vaddr);

    struct ExpSlice {
      int exp = 0;
      int hit_off = 0;
      int valid_rows = 0;
      int slot_off = 0;
    };
    struct ExpJob {
      int count = 1;
      int st_idx = 0;
      int M = 0;
      ExpSlice sl[4]{};
    };
    struct Wave {
      std::vector<ExpJob> jobs;
      std::vector<ExpSlice> slices;
      int used_rows = 0;
      int valid_rows = 0;
      int tpu_gather_st = -1;
      int tpu_gather_R = 0;
    };
    std::vector<Wave> waves;
    std::vector<ExpJob> jobs;
    int* hit_tok = nullptr;
    float* hit_w = nullptr;

    const bool tpu_rg_avail =
        (pf_row_gather_net != nullptr && !pf_row_gather_lens.empty() &&
         pf_row_gather_net->stages[0].input_shapes[0].dims[0] == pf_max_len &&
         pf_row_gather_lens.front() <= exp_bank_rows);
    const bool use_tpu_gath_all = (tpu_row_gather_mode == 2 && tpu_rg_avail);
    const bool use_tpu_gath_w0 = (tpu_row_gather_mode == 1 && tpu_rg_avail);
    const int rg_max_rows =
        tpu_rg_avail ? std::min(exp_bank_rows, pf_row_gather_lens.back()) : exp_bank_rows;

    auto run_plan = [&]() -> bool {
      const int32_t* idx_host = nullptr;
      if (idx_is_i32) {
        idx_host = static_cast<const int32_t*>(pf_tk_idx_vaddr);
      } else {
        if (pf_moe_idx_host.size() < total_hits) pf_moe_idx_host.resize(total_hits);
        int32_t* dst_i = pf_moe_idx_host.data();
        if (idx_is_f32) {
          const float* p = static_cast<const float*>(pf_tk_idx_vaddr);
          for (size_t i = 0; i < total_hits; ++i) dst_i[i] = static_cast<int32_t>(std::lround(p[i]));
        } else {
          const uint16_t* p = static_cast<const uint16_t*>(pf_tk_idx_vaddr);
          for (size_t i = 0; i < total_hits; ++i) dst_i[i] = static_cast<int32_t>(std::lround(bf16_to_f32(p[i])));
        }
        idx_host = dst_i;
      }
      const float* w_host = nullptr;
      if (w_is_f32) {
        w_host = static_cast<const float*>(pf_tk_w_vaddr);
      } else {
        if (pf_moe_w_host.size() < total_hits) pf_moe_w_host.resize(total_hits);
        float* dst_w = pf_moe_w_host.data();
        const uint16_t* wp = static_cast<const uint16_t*>(pf_tk_w_vaddr);
        for (size_t i = 0; i < total_hits; ++i) dst_w[i] = bf16_to_f32(wp[i]);
        w_host = dst_w;
      }

      if (pf_moe_tok_total.size() < size_t(vL)) pf_moe_tok_total.resize(size_t(vL), 0);
      if (pf_moe_tok_seen.size() < size_t(vL)) pf_moe_tok_seen.resize(size_t(vL), 0);
      std::memset(pf_moe_tok_total.data(), 0, size_t(vL));
      std::memset(pf_moe_tok_seen.data(), 0, size_t(vL));

      int exp_cnt[kNumExperts]{};
      for (int t = 0; t < vL; ++t) {
        uint8_t tc = 0;
        const size_t base = size_t(t) * kTopK;
        for (int k = 0; k < kTopK; ++k) {
          const int e = idx_host[base + size_t(k)];
          if (e >= 0 && e < kNumExperts) {
            ++exp_cnt[e];
            ++tc;
          }
        }
        pf_moe_tok_total[size_t(t)] = tc;
      }
      int exp_off[kNumExperts + 1]{};
      for (int e = 0; e < kNumExperts; ++e) exp_off[e + 1] = exp_off[e] + exp_cnt[e];
      const size_t n_valid_hits = static_cast<size_t>(exp_off[kNumExperts]);
      if (pf_moe_hit_tok.size() < n_valid_hits) pf_moe_hit_tok.resize(n_valid_hits);
      if (pf_moe_hit_w.size() < n_valid_hits) pf_moe_hit_w.resize(n_valid_hits);
      hit_tok = pf_moe_hit_tok.data();
      hit_w = pf_moe_hit_w.data();
      int cursor[kNumExperts];
      std::memcpy(cursor, exp_off, sizeof(cursor));
      for (int t = 0; t < vL; ++t) {
        for (int k = 0; k < kTopK; ++k) {
          const size_t i = size_t(t) * kTopK + size_t(k);
          const int e = idx_host[i];
          if (e >= 0 && e < kNumExperts) {
            const int p = cursor[e]++;
            hit_tok[size_t(p)] = t;
            hit_w[size_t(p)] = w_host[i];
          }
        }
      }

      const int n_stages = static_cast<int>(pf_exp_lens.size());
      std::vector<std::vector<ExpSlice>> buckets(static_cast<size_t>(n_stages));
      for (int e = 0; e < kNumExperts; ++e) {
        const int c = exp_cnt[e];
        if (c <= 0) continue;
        int pos = 0;
        while (pos < c) {
          const int chunk = std::min(c - pos, pf_exp_max_len);
          const int st = pick_pf_exp_stage(chunk);
          if (st < 0) return false;
          buckets[size_t(st)].push_back(ExpSlice{e, exp_off[e] + pos, chunk, 0});
          pos += chunk;
        }
      }

      jobs.reserve(kNumExperts);
      for (int st = n_stages - 1; st >= 0; --st) {
        const auto& bvec = buckets[size_t(st)];
        if (bvec.empty()) continue;
        const int M = pf_exp_lens[size_t(st)];
        const int st4 = (pf_expert_mlp_4x_net && exp_mlp_packed_scales) ? pick_pf_exp_4x_stage(M) : -1;
        const int st2 = pf_expert_mlp_2x_net ? pick_pf_exp_2x_stage(M) : -1;
        size_t i = 0;
        if (st4 >= 0) {
          for (; i + 3 < bvec.size(); i += 4) {
            ExpJob jb{};
            jb.count = 4;
            jb.st_idx = st4;
            jb.M = M;
            for (int k = 0; k < 4; ++k) jb.sl[k] = bvec[i + size_t(k)];
            jobs.push_back(jb);
          }
        }
        if (st2 >= 0) {
          for (; i + 1 < bvec.size(); i += 2) {
            ExpJob jb{};
            jb.count = 2;
            jb.st_idx = st2;
            jb.M = M;
            jb.sl[0] = bvec[i];
            jb.sl[1] = bvec[i + 1];
            jobs.push_back(jb);
          }
        }
        for (; i < bvec.size(); ++i) {
          ExpJob jb{};
          jb.count = 1;
          jb.st_idx = st;
          jb.M = M;
          jb.sl[0] = bvec[i];
          jobs.push_back(jb);
        }
      }

      auto append_job = [](Wave& wv, ExpJob jb) {
        for (int k = 0; k < jb.count; ++k) {
          jb.sl[k].slot_off = wv.used_rows;
          wv.used_rows += jb.M;
          wv.valid_rows += jb.sl[k].valid_rows;
          wv.slices.push_back(jb.sl[k]);
        }
        wv.jobs.push_back(jb);
      };

      constexpr int kMaxWaveJobs = 96;
      if (!jobs.empty()) {
        Wave cur;
        for (const auto& job : jobs) {
          const int need = job.count * job.M;
          const int max_bank = (use_tpu_gath_all || (use_tpu_gath_w0 && waves.empty()))
                                   ? rg_max_rows
                                   : exp_bank_rows;
          const int cap_rows = waves.empty() ? std::min(max_bank, 512) : max_bank;
          if (!cur.jobs.empty() &&
              (cur.used_rows + need > cap_rows || static_cast<int>(cur.jobs.size()) >= kMaxWaveJobs)) {
            waves.push_back(std::move(cur));
            cur = Wave{};
          }
          append_job(cur, job);
        }
        if (!cur.jobs.empty()) waves.push_back(std::move(cur));

        if (waves.size() >= 2 && waves.back().used_rows > 512 && waves.back().jobs.size() > 2) {
          Wave& last = waves.back();
          int peel_rows = 0;
          size_t peel_jobs = 0;
          for (size_t ri = last.jobs.size(); ri > 1; --ri) {
            const auto& j = last.jobs[ri - 1];
            const int jrows = j.count * j.M;
            if (peel_rows + jrows > 384 && peel_jobs > 0) break;
            if (peel_rows + jrows > 512) break;
            peel_rows += jrows;
            ++peel_jobs;
          }
          if (peel_jobs > 0 && peel_jobs < last.jobs.size()) {
            const size_t keep_n = last.jobs.size() - peel_jobs;
            Wave tail_w;
            for (size_t ji = keep_n; ji < last.jobs.size(); ++ji) append_job(tail_w, last.jobs[ji]);
            std::vector<ExpJob> kept(last.jobs.begin(), last.jobs.begin() + ptrdiff_t(keep_n));
            last = Wave{};
            for (const auto& jb : kept) append_job(last, jb);
            waves.push_back(std::move(tail_w));
          }
        }

        for (size_t wi = 0; wi < waves.size(); ++wi) {
          const bool want_tpu_rg = use_tpu_gath_all || (use_tpu_gath_w0 && wi == 0);
          if (want_tpu_rg && waves[wi].used_rows <= rg_max_rows) {
            const int st = pick_pf_row_gather_stage(waves[wi].used_rows);
            if (st >= 0 && pf_row_gather_lens[size_t(st)] <= exp_bank_rows) {
              waves[wi].tpu_gather_st = st;
              waves[wi].tpu_gather_R = pf_row_gather_lens[size_t(st)];
            }
          }
        }
      }
      return true;
    };

    bool mm_invalidated = false;
    auto invalidate_mm_buf = [&]() -> bool {
      if (mm_invalidated) return true;
      if (bm_mem_invalidate_partial_device_mem(dev, &pf_mm_buf, 0,
                                               static_cast<unsigned int>(mm_valid_bytes)) != BM_SUCCESS) {
        return false;
      }
      mm_invalidated = true;
      return true;
    };

    if (!run_plan()) return false;

    const size_t tot_e = size_t(vL) * kHidden;
    if (pf_moe_acc_f32.size() < tot_e) pf_moe_acc_f32.resize(tot_e, 0.0f);
    float* acc_ptr = pf_moe_acc_f32.data();
    uint16_t* dst_acc = static_cast<uint16_t*>(pf_moe_acc_vaddr);
    const int cpu_nt = (moe_async_launch && pool.num_threads >= 8) ? (pool.num_threads - 2) : pool.num_threads;

    if (waves.empty()) {
      std::memset(dst_acc, 0, mm_valid_bytes);
      cpu_dsb_sy();
    } else {
      constexpr size_t kGwStride = 512u * 1024u;
      constexpr size_t kUwStride = 512u * 1024u;
      constexpr size_t kDwStride = 2048u * 256u;
      const auto& coeff = layer_exp_coeff[lid];
      const uint64_t packed_s_base = ensure_packed_scales_for_layer(lid);
      const uint64_t x_base[2] = {bm_mem_get_device_addr(pf_exp_x_buf[0]), bm_mem_get_device_addr(pf_exp_x_buf[1])};
      const uint64_t y_base[2] = {bm_mem_get_device_addr(pf_exp_y_buf[0]), bm_mem_get_device_addr(pf_exp_y_buf[1])};

      auto gather_wave = [&](const Wave& wv, int bank) -> bool {
        if (wv.tpu_gather_st >= 0) {
          int32_t* idx_dst = static_cast<int32_t*>(pf_row_gather_idx_vaddr[bank]);
          std::memset(idx_dst, 0, size_t(wv.tpu_gather_R) * 4u);
          for (const auto& sl : wv.slices) {
            int32_t* d = idx_dst + sl.slot_off;
            for (int r = 0; r < sl.valid_rows; ++r) d[r] = hit_tok[size_t(sl.hit_off + r)];
          }
          cpu_dsb_sy();
          return true;
        }
        if (!mm_invalidated && !invalidate_mm_buf()) return false;
        uint16_t* dst_base = static_cast<uint16_t*>(pf_exp_x_vaddr[bank]);
        for (const auto& sl : wv.slices) {
          uint16_t* dst = dst_base + size_t(sl.slot_off) * kHidden;
          for (int r = 0; r < sl.valid_rows; ++r) {
            const int tok = hit_tok[size_t(sl.hit_off + r)];
            std::memcpy(dst + size_t(r) * kHidden, mm_host + size_t(tok) * kHidden, kHidden * 2u);
          }
        }
        cpu_dsb_sy();
        return true;
      };

      auto launch_wave_only = [&](const Wave& wv, int bank) -> bool {
        if (wv.tpu_gather_st >= 0) {
          const auto* gnet = pf_row_gather_net;
          const auto& gst = gnet->stages[wv.tpu_gather_st];
          const size_t src_b = size_t(gst.input_shapes[0].dims[0]) * kHidden * 2u;
          const size_t dst_b = size_t(wv.tpu_gather_R) * kHidden * 2u;
          bm_tensor_t gins[2] = {
              make_t(view_mem(pf_mm_buf, 0, src_b), gnet->input_dtypes[0], gst.input_shapes[0]),
              make_t(view_mem(pf_row_gather_idx_buf[bank], 0, size_t(wv.tpu_gather_R) * 4u),
                     gnet->input_dtypes[1], gst.input_shapes[1]),
          };
          bm_tensor_t gout = make_t(view_mem(pf_exp_x_buf[bank], 0, dst_b),
                                    gnet->output_dtypes[0], gst.output_shapes[0]);
          if (!launch(gnet, gins, &gout)) return false;
        }
        for (const auto& job : wv.jobs) {
          const auto* net = (job.count == 4) ? pf_expert_mlp_4x_net
                            : ((job.count == 2) ? pf_expert_mlp_2x_net : pf_expert_mlp_net);
          const auto& st = net->stages[job.st_idx];
          const size_t tot_xyb = size_t(job.count) * size_t(job.M) * kHidden * 2u;
          const size_t off_b = size_t(job.sl[0].slot_off) * kHidden * 2u;
          bm_tensor_t ins[17];
          ins[0] = make_t(bm_mem_from_device(x_base[bank] + off_b, tot_xyb),
                          net->input_dtypes[0], st.input_shapes[0]);
          for (int k = 0; k < job.count; ++k) {
            const size_t e = size_t(job.sl[k].exp);
            const int bi = 1 + k * 4;
            ins[bi + 0] = make_t(bm_mem_from_device(coeff.gw + e * kGwStride, kGwStride),
                                 net->input_dtypes[bi + 0], st.input_shapes[bi + 0]);
            ins[bi + 1] = make_t(bm_mem_from_device(coeff.uw + e * kUwStride, kUwStride),
                                 net->input_dtypes[bi + 1], st.input_shapes[bi + 1]);
            ins[bi + 2] = make_t(bm_mem_from_device(coeff.dw + e * kDwStride, kDwStride),
                                 net->input_dtypes[bi + 2], st.input_shapes[bi + 2]);
            ins[bi + 3] = make_t(bm_mem_from_device(packed_s_base + e * kPackedScaleExpertBytes,
                                                    kPackedScaleExpertBytes),
                                 net->input_dtypes[bi + 3], st.input_shapes[bi + 3]);
          }
          bm_tensor_t out0 = make_t(bm_mem_from_device(y_base[bank] + off_b, tot_xyb),
                                    net->output_dtypes[0], st.output_shapes[0]);
          if (!launch(net, ins, &out0)) return false;
        }
        return true;
      };

      auto reduce_wave = [&](const Wave& wv, int bank) -> bool {
        const size_t inv_bytes = size_t(wv.used_rows) * kHidden * 2u;
        if (bm_mem_invalidate_partial_device_mem(dev, &pf_exp_y_buf[bank], 0,
                                                 static_cast<unsigned int>(inv_bytes)) != BM_SUCCESS) {
          return false;
        }
        const int total_r = wv.valid_rows;
        if (total_r <= 0) return true;

        if (pf_moe_wv_cnt.size() < size_t(vL)) pf_moe_wv_cnt.resize(size_t(vL), 0);
        if (pf_moe_wv_off.size() < size_t(vL + 1)) pf_moe_wv_off.resize(size_t(vL + 1), 0);
        if (pf_moe_wv_cursor.size() < size_t(vL)) pf_moe_wv_cursor.resize(size_t(vL), 0);
        if (pf_moe_wv_slots.size() < size_t(total_r)) pf_moe_wv_slots.resize(size_t(total_r));
        if (pf_moe_wv_weights.size() < size_t(total_r)) pf_moe_wv_weights.resize(size_t(total_r));
        std::memset(pf_moe_wv_cnt.data(), 0, size_t(vL) * sizeof(int));

        for (const auto& sl : wv.slices) {
          for (int r = 0; r < sl.valid_rows; ++r) ++pf_moe_wv_cnt[size_t(hit_tok[size_t(sl.hit_off + r)])];
        }
        pf_moe_wv_active_toks.clear();
        pf_moe_wv_active_toks.reserve(size_t(std::min(vL, total_r)));
        int run_off = 0;
        for (int t = 0; t < vL; ++t) {
          pf_moe_wv_off[size_t(t)] = run_off;
          pf_moe_wv_cursor[size_t(t)] = run_off;
          const int c = pf_moe_wv_cnt[size_t(t)];
          if (c > 0) {
            pf_moe_wv_active_toks.push_back(t);
            run_off += c;
          }
        }
        pf_moe_wv_off[size_t(vL)] = run_off;

        for (const auto& sl : wv.slices) {
          for (int r = 0; r < sl.valid_rows; ++r) {
            const int tok = hit_tok[size_t(sl.hit_off + r)];
            const int pos_i = pf_moe_wv_cursor[size_t(tok)]++;
            pf_moe_wv_slots[size_t(pos_i)] = sl.slot_off + r;
            pf_moe_wv_weights[size_t(pos_i)] = hit_w[size_t(sl.hit_off + r)];
          }
        }

        const uint16_t* src_base = static_cast<const uint16_t*>(pf_exp_y_vaddr[bank]);
        const int n_act = static_cast<int>(pf_moe_wv_active_toks.size());
        const int* act_toks = pf_moe_wv_active_toks.data();
        const int* wv_off = pf_moe_wv_off.data();
        const int* wv_slots = pf_moe_wv_slots.data();
        const float* wv_w = pf_moe_wv_weights.data();
        const uint8_t* tok_tot = pf_moe_tok_total.data();
        uint8_t* tok_seen = pf_moe_tok_seen.data();

        auto reduce_slice = [&](int a_lo, int a_hi) {
          const uint16_t* r_ptrs[8];
          float w_vals[8];
          for (int ai = a_lo; ai < a_hi; ++ai) {
            const int tok = act_toks[ai];
            const int o0 = wv_off[tok];
            const int o1 = wv_off[tok + 1];
            const int cnt = o1 - o0;
            const uint8_t prev_seen = tok_seen[tok];
            const uint8_t next_seen = static_cast<uint8_t>(prev_seen + cnt);
            tok_seen[tok] = next_seen;
            const bool is_first = (prev_seen == 0);
            const bool is_last = (next_seen >= tok_tot[tok]);
            float* acc_row = acc_ptr + size_t(tok) * kHidden;
            uint16_t* out_row = dst_acc + size_t(tok) * kHidden;

            if (cnt <= 8) {
              for (int k = 0; k < cnt; ++k) {
                r_ptrs[k] = src_base + size_t(wv_slots[o0 + k]) * kHidden;
                w_vals[k] = wv_w[o0 + k];
              }
#if defined(__aarch64__)
              for (int h = 0; h < kHidden; h += 16) {
                float32x4_t a0, a1, a2, a3;
                int k = 0;
                if (is_first) {
                  const uint16_t* r0 = r_ptrs[0] + h;
                  const float32x4_t vw0 = vdupq_n_f32(w_vals[0]);
                  uint16x8_t b0 = vld1q_u16(r0);
                  uint16x8_t b1 = vld1q_u16(r0 + 8);
                  a0 = vmulq_f32(vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(b0), 16)), vw0);
                  a1 = vmulq_f32(vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(b0), 16)), vw0);
                  a2 = vmulq_f32(vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(b1), 16)), vw0);
                  a3 = vmulq_f32(vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(b1), 16)), vw0);
                  k = 1;
                } else {
                  const float* ap = acc_row + h;
                  a0 = vld1q_f32(ap);
                  a1 = vld1q_f32(ap + 4);
                  a2 = vld1q_f32(ap + 8);
                  a3 = vld1q_f32(ap + 12);
                }
                for (; k < cnt; ++k) {
                  const uint16_t* rk = r_ptrs[k] + h;
                  const float32x4_t vwk = vdupq_n_f32(w_vals[k]);
                  uint16x8_t b0 = vld1q_u16(rk);
                  uint16x8_t b1 = vld1q_u16(rk + 8);
                  a0 = vmlaq_f32(a0, vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(b0), 16)), vwk);
                  a1 = vmlaq_f32(a1, vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(b0), 16)), vwk);
                  a2 = vmlaq_f32(a2, vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(b1), 16)), vwk);
                  a3 = vmlaq_f32(a3, vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(b1), 16)), vwk);
                }
                if (is_last) {
                  uint16_t* op = out_row + h;
                  vst1q_u16(op, vcombine_u16(cv84x6::q4cpu::f32x4_to_bf16x4_tpu(a0),
                                             cv84x6::q4cpu::f32x4_to_bf16x4_tpu(a1)));
                  vst1q_u16(op + 8, vcombine_u16(cv84x6::q4cpu::f32x4_to_bf16x4_tpu(a2),
                                                 cv84x6::q4cpu::f32x4_to_bf16x4_tpu(a3)));
                } else {
                  float* ap = acc_row + h;
                  vst1q_f32(ap, a0);
                  vst1q_f32(ap + 4, a1);
                  vst1q_f32(ap + 8, a2);
                  vst1q_f32(ap + 12, a3);
                }
              }
#else
              for (int h = 0; h < kHidden; ++h) {
                float acc = is_first ? (bf16_to_f32(r_ptrs[0][h]) * w_vals[0]) : acc_row[h];
                for (int k = is_first ? 1 : 0; k < cnt; ++k) {
                  acc += bf16_to_f32(r_ptrs[k][h]) * w_vals[k];
                }
                if (is_last) out_row[h] = f32_to_bf16(acc);
                else acc_row[h] = acc;
              }
#endif
            } else {
              for (int h = 0; h < kHidden; ++h) {
                float acc = is_first ? 0.0f : acc_row[h];
                for (int k_idx = o0; k_idx < o1; ++k_idx) {
                  acc += bf16_to_f32(src_base[size_t(wv_slots[k_idx]) * kHidden + h]) * wv_w[k_idx];
                }
                if (is_last) out_row[h] = f32_to_bf16(acc);
                else acc_row[h] = acc;
              }
            }
          }
        };

        if (n_act >= 32 && cpu_nt > 1) {
          pool.run_n(cpu_nt, [&](int tid, int nt) {
            reduce_slice((n_act * tid) / nt, (n_act * (tid + 1)) / nt);
          });
        } else {
          reduce_slice(0, n_act);
        }
        return true;
      };

      bool in_flight = false;
      struct LaunchGuard {
        MoeLaunchWorker* w;
        bool* flag;
        ~LaunchGuard() {
          if (w && flag && *flag) {
            w->wait();
            *flag = false;
          }
        }
      } guard{&moe_launcher, &in_flight};

      auto submit_wave = [&](size_t wi, int bank) -> bool {
        if (moe_async_launch && moe_launcher.started) {
          const Wave* wp = &waves[wi];
          moe_launcher.submit([&, wp, bank]() -> bool {
            if (!launch_wave_only(*wp, bank)) return false;
            return bm_thread_sync(dev) == BM_SUCCESS;
          });
          in_flight = true;
          return true;
        }
        return launch_wave_only(waves[wi], bank);
      };
      auto wait_wave = [&]() -> bool {
        if (moe_async_launch && moe_launcher.started) {
          if (!in_flight) return true;
          bool ok = moe_launcher.wait();
          in_flight = false;
          return ok;
        }
        return sync_dev();
      };

      if (!gather_wave(waves[0], 0)) return false;
      if (!submit_wave(0, 0)) return false;
      if (waves.size() > 1) {
        if (!gather_wave(waves[1], 1)) return false;
      }
      for (size_t wi = 1; wi < waves.size(); ++wi) {
        const int cur_bank = int(wi & 1u);
        const int prev_bank = 1 - cur_bank;
        if (!wait_wave()) return false;
        if (!submit_wave(wi, cur_bank)) return false;
        if (!reduce_wave(waves[wi - 1], prev_bank)) return false;
        if (wi + 1 < waves.size()) {
          if (!gather_wave(waves[wi + 1], prev_bank)) return false;
        }
      }
      if (!wait_wave()) return false;
      if (!reduce_wave(waves.back(), int((waves.size() - 1) & 1u))) return false;
      for (int t = 0; t < vL; ++t) {
        if (pf_moe_tok_total[size_t(t)] == 0) {
          std::memset(dst_acc + size_t(t) * kHidden, 0, kHidden * 2u);
        }
      }
      cpu_dsb_sy();
    }

    // Weight-free residual add: res_out = res_shared + pf_moe_acc_buf
    const auto* add_net = pf_res_add_net;
    const auto& ast = add_net->stages[pf_st];
    const size_t rb = size_t(L) * kHidden * 2u;
    bm_tensor_t ains[2] = {
        make_t(res_shared, add_net->input_dtypes[0], ast.input_shapes[0]),
        make_t(view_mem(pf_moe_acc_buf, 0, rb), add_net->input_dtypes[1], ast.input_shapes[1]),
    };
    bm_tensor_t aout = make_t(res_out, add_net->output_dtypes[0], ast.output_shapes[0]);
    return launch(add_net, ains, &aout);
  }

  bool launch_pf_lin_layer(int lid, int pf_st, int pad_L, int valid_L,
                           bm_device_mem_t res_in, bm_device_mem_t res_out,
                           int cb_in, int cb_out) {
    const int s = lid / 4;
    const int lin_idx = s * kLinearPerStage + (lid % 4);
    const int L = pad_L;
    const int vL = std::min(valid_L, pad_L);
    const bool is_padded = (vL < L);
    bm_device_mem_t res_shared_view = view_mem(pf_res_shared_buf, 0, size_t(L) * kHidden * 2u);

    // 1) Pre-GDN
    {
      const auto* net = pf_pre_net[lid];
      const auto& st = net->stages[pf_st];
      bm_tensor_t ins[2] = {
          make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
          make_t(conv_buf[cb_in][lin_idx], net->input_dtypes[1], st.input_shapes[1]),
      };
      bm_tensor_t outs[7] = {
          make_t(view_mem(pf_gdn_q_buf, 0, size_t(L) * 16 * 128 * 2), net->output_dtypes[0], st.output_shapes[0]),
          make_t(view_mem(pf_gdn_k_buf, 0, size_t(L) * 16 * 128 * 2), net->output_dtypes[1], st.output_shapes[1]),
          make_t(view_mem(pf_gdn_v_buf, 0, size_t(L) * 32 * 128 * 2), net->output_dtypes[2], st.output_shapes[2]),
          make_t(view_mem(pf_gdn_g_buf, 0, size_t(L) * 32 * 2), net->output_dtypes[3], st.output_shapes[3]),
          make_t(view_mem(pf_gdn_beta_buf, 0, size_t(L) * 32 * 2), net->output_dtypes[4], st.output_shapes[4]),
          make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), net->output_dtypes[5], st.output_shapes[5]),
          make_t(conv_buf[cb_out][lin_idx], net->output_dtypes[6], st.output_shapes[6]),
      };
      if (!launch(net, ins, outs)) return false;
    }

    // 2) Weight-free 3D Schur-Apply GDN strictly over [0..vL) (zero padding rows enter GDN!)
    {
      const auto* gnet = pf_gdn_net;
      int gdn_queued = 0;
      for (int off = 0; off < vL;) {
        const int g_st = pick_pf_gdn_stage_le(vL - off);
        if (g_st < 0) return false;
        const int gL = pf_gdn_lens[size_t(g_st)];
        const auto& gst = gnet->stages[g_st];
        const int gC = gst.input_shapes[6].dims[0];
        const GdnMaskSet& gms = (gC == 4) ? pf_gdn_c4 : (gC == 16 ? pf_gdn_c16 : pf_gdn_c64);
        bm_tensor_t gins[10] = {
            make_t(view_mem(pf_gdn_q_buf, size_t(off) * 16 * 128 * 2, size_t(gL) * 16 * 128 * 2),
                   gnet->input_dtypes[0], gst.input_shapes[0]),
            make_t(view_mem(pf_gdn_k_buf, size_t(off) * 16 * 128 * 2, size_t(gL) * 16 * 128 * 2),
                   gnet->input_dtypes[1], gst.input_shapes[1]),
            make_t(view_mem(pf_gdn_v_buf, size_t(off) * 32 * 128 * 2, size_t(gL) * 32 * 128 * 2),
                   gnet->input_dtypes[2], gst.input_shapes[2]),
            make_t(view_mem(pf_gdn_g_buf, size_t(off) * 32 * 2, size_t(gL) * 32 * 2),
                   gnet->input_dtypes[3], gst.input_shapes[3]),
            make_t(view_mem(pf_gdn_beta_buf, size_t(off) * 32 * 2, size_t(gL) * 32 * 2),
                   gnet->input_dtypes[4], gst.input_shapes[4]),
            make_t(rec_buf[lin_idx], gnet->input_dtypes[5], gst.input_shapes[5]),
            make_t(gms.tril_t, gnet->input_dtypes[6], gst.input_shapes[6]),
            make_t(gms.tril_inc, gnet->input_dtypes[7], gst.input_shapes[7]),
            make_t(gms.block_masks, gnet->input_dtypes[8], gst.input_shapes[8]),
            make_t(gms.eye, gnet->input_dtypes[9], gst.input_shapes[9]),
        };
        bm_tensor_t gouts[2] = {
            make_t(view_mem(pf_gdn_core_buf, size_t(off) * 32 * 128 * 2, size_t(gL) * 32 * 128 * 2),
                   gnet->output_dtypes[0], gst.output_shapes[0]),
            make_t(pf_rec_tmp, gnet->output_dtypes[1], gst.output_shapes[1]),
        };
        if (!launch(gnet, gins, gouts)) return false;
        std::swap(rec_buf[lin_idx], pf_rec_tmp);
        std::swap(rec_vaddr[lin_idx], pf_rec_tmp_vaddr);
        off += gL;
        ++gdn_queued;
        if (off < vL && (gdn_queued & 7) == 0) {
          if (!sync_dev()) return false;
        }
      }
    }

    // 3) Post-GDN pre-MoE (`minicpmv47_pf_L{lid}_mid`)
    {
      const auto* mnet = pf_mid_net[lid];
      const auto& mst = mnet->stages[pf_st];
      const bool idx_is_32 = (mnet->output_dtypes[2] == BM_INT32 || mnet->output_dtypes[2] == BM_FLOAT32);
      const bool w_is_32 = (mnet->output_dtypes[3] == BM_FLOAT32);
      bm_tensor_t mins[3] = {
          make_t(res_in, mnet->input_dtypes[0], mst.input_shapes[0]),
          make_t(view_mem(pf_gdn_core_buf, 0, size_t(L) * 32 * 128 * 2), mnet->input_dtypes[1], mst.input_shapes[1]),
          make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), mnet->input_dtypes[2], mst.input_shapes[2]),
      };
      bm_tensor_t mouts[4] = {
          make_t(res_shared_view, mnet->output_dtypes[0], mst.output_shapes[0]),
          make_t(view_mem(pf_mm_buf, 0, size_t(L) * kHidden * 2), mnet->output_dtypes[1], mst.output_shapes[1]),
          make_t(view_mem(pf_tk_idx_buf, 0, size_t(L) * kTopK * (idx_is_32 ? 4u : 2u)),
                 mnet->output_dtypes[2], mst.output_shapes[2]),
          make_t(view_mem(pf_tk_w_buf, 0, size_t(L) * kTopK * (w_is_32 ? 4u : 2u)),
                 mnet->output_dtypes[3], mst.output_shapes[3]),
      };
      if (!launch(mnet, mins, mouts)) return false;
    }

    // 3b) Tail-state fixup when padded: overwrite conv_buf[cb_out][lin_idx] with final 4 real rows
    if (is_padded) {
      const int tail_L = 4;
      const int tail_st = pick_pf_len_stage(tail_L);
      if (tail_st < 0 || vL < tail_L) return false;
      const int tail_off = vL - tail_L;
      const auto* net = pf_pre_net[lid];
      const auto& tst = net->stages[tail_st];
      bm_tensor_t tins[2] = {
          make_t(view_mem(res_in, size_t(tail_off) * kHidden * 2u, size_t(tail_L) * kHidden * 2u),
                 net->input_dtypes[0], tst.input_shapes[0]),
          make_t(conv_buf[cb_in][lin_idx], net->input_dtypes[1], tst.input_shapes[1]),
      };
      bm_tensor_t touts[7] = {
          make_t(view_mem(pf_gdn_q_buf, 0, size_t(tail_L) * 16 * 128 * 2), net->output_dtypes[0], tst.output_shapes[0]),
          make_t(view_mem(pf_gdn_k_buf, 0, size_t(tail_L) * 16 * 128 * 2), net->output_dtypes[1], tst.output_shapes[1]),
          make_t(view_mem(pf_gdn_v_buf, 0, size_t(tail_L) * 32 * 128 * 2), net->output_dtypes[2], tst.output_shapes[2]),
          make_t(view_mem(pf_gdn_g_buf, 0, size_t(tail_L) * 32 * 2), net->output_dtypes[3], tst.output_shapes[3]),
          make_t(view_mem(pf_gdn_beta_buf, 0, size_t(tail_L) * 32 * 2), net->output_dtypes[4], tst.output_shapes[4]),
          make_t(view_mem(pf_gate_buf, 0, size_t(tail_L) * 4096 * 2), net->output_dtypes[5], tst.output_shapes[5]),
          make_t(conv_buf[cb_out][lin_idx], net->output_dtypes[6], tst.output_shapes[6]),
      };
      if (!launch(net, tins, touts)) return false;
    }

    return launch_pf_moe_and_add(lid, pf_st, L, vL, res_shared_view, res_out);
  }

  bool launch_pf_attn_layer(int s, int pf_st, int pos, int pad_L, int valid_L,
                            bm_device_mem_t res_in, bm_device_mem_t res_out) {
    const int alid = s * 4 + 3;
    const int L = pad_L;
    const int vL = std::min(valid_L, pad_L);
    const bool is_padded = (vL < L);
    const int total_kv = pos + vL;

    // 1) Pre-FA: direct write to hk_buf[s][pos:] when exact, scratch + D2D(vL) when padded
    {
      const auto* net = pf_pre_net[alid];
      const auto& st = net->stages[pf_st];
      bm_tensor_t ins[3] = {
          make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
          make_t(view_mem(pf_cos_buf, 0, size_t(L) * kRopeDim * 2u), net->input_dtypes[1], st.input_shapes[1]),
          make_t(view_mem(pf_sin_buf, 0, size_t(L) * kRopeDim * 2u), net->input_dtypes[2], st.input_shapes[2]),
      };
      bm_device_mem_t k_dst = is_padded ? view_mem(pf_k_tmp_buf, 0, size_t(L) * kKvRowBytes)
                                        : view_mem(hk_buf[s], size_t(pos) * kKvRowBytes, size_t(L) * kKvRowBytes);
      bm_device_mem_t v_dst = is_padded ? view_mem(pf_v_tmp_buf, 0, size_t(L) * kKvRowBytes)
                                        : view_mem(hv_buf[s], size_t(pos) * kKvRowBytes, size_t(L) * kKvRowBytes);
      bm_tensor_t outs[4] = {
          make_t(view_mem(pf_q_buf, 0, size_t(L) * kQDim * 2u), net->output_dtypes[0], st.output_shapes[0]),
          make_t(k_dst, net->output_dtypes[1], st.output_shapes[1]),
          make_t(v_dst, net->output_dtypes[2], st.output_shapes[2]),
          make_t(view_mem(pf_gate_buf, 0, size_t(L) * kQDim * 2u), net->output_dtypes[3], st.output_shapes[3]),
      };
      if (!launch(net, ins, outs)) return false;
      if (is_padded) {
        if (!sync_dev()) return false;
        if (bm_memcpy_d2d_byte(dev, hk_buf[s], size_t(pos) * kKvRowBytes,
                               pf_k_tmp_buf, 0, size_t(vL) * kKvRowBytes) != BM_SUCCESS ||
            bm_memcpy_d2d_byte(dev, hv_buf[s], size_t(pos) * kKvRowBytes,
                               pf_v_tmp_buf, 0, size_t(vL) * kKvRowBytes) != BM_SUCCESS) {
          hw_fault = true;
          failed = true;
          return false;
        }
        if (!sync_dev()) return false;
      }
    }

    // 2) Tiled static causal FAttention over contiguous hk_buf[s][0..mk) / hv_buf[s][0..mk)
    const auto* fa_net = pf_fa_net;
    const bool mask_is_f32 = (fa_net->input_dtypes[3] == BM_FLOAT32);
    const size_t mask_elem = mask_is_f32 ? 4u : 2u;
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);

    struct FaSlice {
      int off;
      int fa_st;
      int mq;
      int mk;
      int slice_valid;
    };
    std::vector<FaSlice> fa_slices;
    fa_slices.reserve(16);
    int max_mk_used = 0;
    for (int off = 0; off < vL;) {
      const int rem = vL - off;
      const int fa_st = pick_pf_fa_slice(rem, L - off, total_kv);
      if (fa_st < 0) return false;
      const int mq = pf_fa_configs[size_t(fa_st)].first;
      const int mk = pf_fa_configs[size_t(fa_st)].second;
      const int slice_valid = std::min(mq, rem);
      fa_slices.push_back(FaSlice{off, fa_st, mq, mk, slice_valid});
      max_mk_used = std::max(max_mk_used, mk);
      off += slice_valid;
    }
    if (!ensure_kv_capacity_and_zero(max_mk_used)) return false;

    auto fill_causal_mask = [&](void* dst_vaddr, int off, int mq, int mk, int slice_valid) {
      if (mask_is_f32) {
        std::vector<float> neg_row(size_t(mk), -1.0e9f);
        float* mp = static_cast<float*>(dst_vaddr);
        for (int r = 0; r < mq; ++r) {
          const int lim = (r < slice_valid) ? (pos + off + r) : 0;
          const int n_zero = std::min(mk, std::max(0, lim + 1));
          float* row = mp + size_t(r) * mk;
          if (n_zero > 0) std::memset(row, 0, size_t(n_zero) * 4u);
          if (n_zero < mk) std::memcpy(row + n_zero, neg_row.data(), size_t(mk - n_zero) * 4u);
        }
      } else {
        std::vector<uint16_t> neg_row(size_t(mk), bf_neg);
        uint16_t* mp = static_cast<uint16_t*>(dst_vaddr);
        for (int r = 0; r < mq; ++r) {
          const int lim = (r < slice_valid) ? (pos + off + r) : 0;
          const int n_zero = std::min(mk, std::max(0, lim + 1));
          uint16_t* row = mp + size_t(r) * mk;
          if (n_zero > 0) std::memset(row, 0, size_t(n_zero) * 2u);
          if (n_zero < mk) std::memcpy(row + n_zero, neg_row.data(), size_t(mk - n_zero) * 2u);
        }
      }
    };

    const bool use_multi_slot = (fa_slices.size() <= size_t(pf_fa_mask_slots) && pf_fa_mask_stride > 0);
    if (use_multi_slot) {
      const bool cache_hit = (fa_mask_c_pos == pos && fa_mask_c_vL == vL && fa_mask_c_L == L);
      if (!cache_hit) {
        uint8_t* base_v = static_cast<uint8_t*>(pf_fa_mask_vaddr);
        for (size_t si = 0; si < fa_slices.size(); ++si) {
          const auto& sl = fa_slices[si];
          fill_causal_mask(base_v + si * pf_fa_mask_stride, sl.off, sl.mq, sl.mk, sl.slice_valid);
        }
        cpu_dsb_sy();
        fa_mask_c_pos = pos;
        fa_mask_c_vL = vL;
        fa_mask_c_L = L;
      }
      for (size_t si = 0; si < fa_slices.size(); ++si) {
        const auto& sl = fa_slices[si];
        const auto& fa_s = fa_net->stages[sl.fa_st];
        const size_t mask_bytes = size_t(sl.mq) * sl.mk * mask_elem;
        bm_tensor_t fa_ins[4] = {
            make_t(view_mem(pf_q_buf, size_t(sl.off) * kQDim * 2u, size_t(sl.mq) * kQDim * 2u),
                   fa_net->input_dtypes[0], fa_s.input_shapes[0]),
            make_t(view_mem(hk_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                   fa_net->input_dtypes[1], fa_s.input_shapes[1]),
            make_t(view_mem(hv_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                   fa_net->input_dtypes[2], fa_s.input_shapes[2]),
            make_t(view_mem(pf_fa_mask_buf, si * pf_fa_mask_stride, mask_bytes),
                   fa_net->input_dtypes[3], fa_s.input_shapes[3]),
        };
        bm_tensor_t fa_out = make_t(view_mem(pf_fa_out_buf, size_t(sl.off) * kQDim * 2u, size_t(sl.mq) * kQDim * 2u),
                                    fa_net->output_dtypes[0], fa_s.output_shapes[0]);
        if (!launch(fa_net, fa_ins, &fa_out)) return false;
      }
    } else {
      fa_mask_c_pos = -1;
      for (size_t si = 0; si < fa_slices.size(); ++si) {
        const auto& sl = fa_slices[si];
        const auto& fa_s = fa_net->stages[sl.fa_st];
        if (si > 0 && !sync_dev()) return false;
        fill_causal_mask(pf_fa_mask_vaddr, sl.off, sl.mq, sl.mk, sl.slice_valid);
        cpu_dsb_sy();
        const size_t mask_bytes = size_t(sl.mq) * sl.mk * mask_elem;
        bm_tensor_t fa_ins[4] = {
            make_t(view_mem(pf_q_buf, size_t(sl.off) * kQDim * 2u, size_t(sl.mq) * kQDim * 2u),
                   fa_net->input_dtypes[0], fa_s.input_shapes[0]),
            make_t(view_mem(hk_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                   fa_net->input_dtypes[1], fa_s.input_shapes[1]),
            make_t(view_mem(hv_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                   fa_net->input_dtypes[2], fa_s.input_shapes[2]),
            make_t(view_mem(pf_fa_mask_buf, 0, mask_bytes),
                   fa_net->input_dtypes[3], fa_s.input_shapes[3]),
        };
        bm_tensor_t fa_out = make_t(view_mem(pf_fa_out_buf, size_t(sl.off) * kQDim * 2u, size_t(sl.mq) * kQDim * 2u),
                                    fa_net->output_dtypes[0], fa_s.output_shapes[0]);
        if (!launch(fa_net, fa_ins, &fa_out)) return false;
      }
    }

    // 3) Post-FA mid + MoE + residual add
    const auto* mnet = pf_mid_net[alid];
    const auto& mst = mnet->stages[pf_st];
    const bool idx_is_32 = (mnet->output_dtypes[2] == BM_INT32 || mnet->output_dtypes[2] == BM_FLOAT32);
    const bool w_is_32 = (mnet->output_dtypes[3] == BM_FLOAT32);
    bm_device_mem_t res_shared_view = view_mem(pf_res_shared_buf, 0, size_t(L) * kHidden * 2u);
    bm_tensor_t mins[3] = {
        make_t(res_in, mnet->input_dtypes[0], mst.input_shapes[0]),
        make_t(view_mem(pf_fa_out_buf, 0, size_t(L) * kQDim * 2u), mnet->input_dtypes[1], mst.input_shapes[1]),
        make_t(view_mem(pf_gate_buf, 0, size_t(L) * kQDim * 2u), mnet->input_dtypes[2], mst.input_shapes[2]),
    };
    bm_tensor_t mouts[4] = {
        make_t(res_shared_view, mnet->output_dtypes[0], mst.output_shapes[0]),
        make_t(view_mem(pf_mm_buf, 0, size_t(L) * kHidden * 2u), mnet->output_dtypes[1], mst.output_shapes[1]),
        make_t(view_mem(pf_tk_idx_buf, 0, size_t(L) * kTopK * (idx_is_32 ? 4u : 2u)),
               mnet->output_dtypes[2], mst.output_shapes[2]),
        make_t(view_mem(pf_tk_w_buf, 0, size_t(L) * kTopK * (w_is_32 ? 4u : 2u)),
               mnet->output_dtypes[3], mst.output_shapes[3]),
    };
    if (!launch(mnet, mins, mouts)) return false;
    return launch_pf_moe_and_add(alid, pf_st, L, vL, res_shared_view, res_out);
  }

  bool prefill_chunk(const int32_t* token_ids, int total_count, int tok_off,
                     const int32_t* pos3_opt, const int32_t* img_row_idx_opt,
                     const float* image_embeds_f32, int valid_L, int pad_L,
                     bool compute_logits, int* out_next, float* out_logits) {
    const int pos = length;
    const int pf_st = pick_pf_len_stage(pad_L);
    if (pf_st < 0) return false;

    // Pre-grow KV cache to cover next decode window too (eliminates decode step0 growth/zero spike!)
    const int total_after = pos + valid_L;
    int need_kv = total_after;
    const int next_dec_st = pick_decode_stage(0, total_after + 1);
    if (next_dec_st >= 0) need_kv = std::max(need_kv, stage_wins[0][size_t(next_dec_st)]);
    if (!ensure_kv_capacity_and_zero(need_kv)) return false;

    // 1) Fill input embeddings [1, pad_L, 2048] BF16 + M-RoPE [1, pad_L, 1, 64] BF16 into WC buffers
    uint16_t* x_dst = static_cast<uint16_t*>(pf_x_vaddr[0]);
    uint16_t* cos_dst = static_cast<uint16_t*>(pf_cos_vaddr);
    uint16_t* sin_dst = static_cast<uint16_t*>(pf_sin_vaddr);

    int32_t next_max_pos = max_pos;
    for (int i = 0; i < valid_L; ++i) {
      const int gi = tok_off + i;
      const int img_r = img_row_idx_opt ? img_row_idx_opt[gi] : -1;
      uint16_t* row = x_dst + size_t(i) * kHidden;
      if (img_r >= 0) {
        const float* src_e = image_embeds_f32 + size_t(img_r) * kHidden;
        for (int h = 0; h < kHidden; ++h) row[h] = f32_to_bf16(src_e[h]);
      } else {
        lookup_embed_bf16(token_ids[gi], row);
      }
      if (pos3_opt) {
        const int32_t pt = pos3_opt[0 * total_count + gi];
        const int32_t ph = pos3_opt[1 * total_count + gi];
        const int32_t pw = pos3_opt[2 * total_count + gi];
        mrope.compute_3d(pt, ph, pw, cos_dst + size_t(i) * kRopeDim, sin_dst + size_t(i) * kRopeDim);
        next_max_pos = std::max(next_max_pos, std::max(pt, std::max(ph, pw)));
      } else {
        const int32_t p = ++next_max_pos;
        mrope.compute_1d(p, cos_dst + size_t(i) * kRopeDim, sin_dst + size_t(i) * kRopeDim);
      }
    }
    if (pad_L > valid_L) {
      std::memset(x_dst + size_t(valid_L) * kHidden, 0, size_t(pad_L - valid_L) * kHidden * 2u);
      // Fill padded cos/sin with finite pos=0 values
      for (int i = valid_L; i < pad_L; ++i) {
        mrope.compute_1d(0, cos_dst + size_t(i) * kRopeDim, sin_dst + size_t(i) * kRopeDim);
      }
    }
    cpu_dsb_sy();

    const int cb_in = conv_bank;
    const int cb_out = 1 - cb_in;
    int cur = 0;
    const size_t x_bytes = size_t(pad_L) * kHidden * 2u;

    // 2) Run all 40 layers (30 GDN + 10 FA)
    for (int s = 0; s < kNumStages; ++s) {
      for (int j = 0; j < kLinearPerStage; ++j) {
        const int lid = s * 4 + j;
        if (!launch_pf_lin_layer(lid, pf_st, pad_L, valid_L,
                                 view_mem(pf_x_buf[cur], 0, x_bytes),
                                 view_mem(pf_x_buf[1 - cur], 0, x_bytes),
                                 cb_in, cb_out)) {
          return false;
        }
        cur = 1 - cur;
      }
      if (!launch_pf_attn_layer(s, pf_st, pos, pad_L, valid_L,
                                view_mem(pf_x_buf[cur], 0, x_bytes),
                                view_mem(pf_x_buf[1 - cur], 0, x_bytes))) {
        return false;
      }
      cur = 1 - cur;
    }

    // 3) Compute lm_head on the last valid token [valid_L - 1]
    if (compute_logits) {
      bm_device_mem_t last_row = view_mem(pf_x_buf[cur], size_t(valid_L - 1) * kHidden * 2u, kHidden * 2u);
      if (!launch_lm_head(last_row)) return false;
    }
    if (!sync_dev()) return false;

    conv_bank = cb_out;
    length = pos + valid_L;
    max_pos = next_max_pos;
    dec_mask_cached_win = 0;
    dec_mask_cached_pos = -1;

    if (compute_logits) {
      return read_logits_and_argmax(out_next, out_logits);
    }
    return true;
  }

  // --- Public Append (Prefill + Decode dispatcher) ---
  bool append(const int32_t* token_ids, int count,
              const int32_t* pos3_opt,
              const int32_t* img_row_idx_opt,
              const float* image_embeds_f32, int num_image_rows,
              int* out_next, float* out_logits) {
    if (failed || !token_ids || count <= 0 || length + count > capacity) return false;
    for (int i = 0; i < count; ++i) {
      if (token_ids[i] < 0 || token_ids[i] >= vocab_size) return false;
      if (img_row_idx_opt) {
        const int r = img_row_idx_opt[i];
        if (r >= 0 && (!image_embeds_f32 || r >= num_image_rows)) return false;
      }
    }

    if (count == 1) {
      int32_t p3[3];
      const int32_t* p3_ptr = nullptr;
      if (pos3_opt) {
        p3[0] = pos3_opt[0];
        p3[1] = pos3_opt[1];
        p3[2] = pos3_opt[2];
        p3_ptr = p3;
      }
      const float* ie = (img_row_idx_opt && img_row_idx_opt[0] >= 0)
                            ? (image_embeds_f32 + size_t(img_row_idx_opt[0]) * kHidden)
                            : nullptr;
      return decode_one(token_ids[0], p3_ptr, ie, /*compute_logits=*/true, out_next, out_logits);
    }

    int off = 0;
    if (has_batched_pf && count >= pf_lens.front()) {
      auto plan = plan_pf_chunks(count, length);
      int planned_total = 0;
      for (const auto& ch : plan) planned_total += ch.valid_L;
      const int rem = count - planned_total;
      if (!plan.empty()) {
        // Pre-grow & zero KV cache ONCE for the full prefill + immediate decode window (+ pf_fa
        // mk of the last chunk). Avoids repeated D2D KV copies and transient 2x peak ION spikes.
        const int final_after = length + count;
        int pre_need = final_after;
        const int dec_st = pick_decode_stage(0, final_after + 1);
        if (dec_st >= 0) pre_need = std::max(pre_need, stage_wins[0][size_t(dec_st)]);
        const auto& last_ch = plan.back();
        const int last_total_kv = length + planned_total;
        for (int foff = 0; foff < last_ch.valid_L;) {
          const int fst = pick_pf_fa_slice(last_ch.valid_L - foff, last_ch.pad_L - foff, last_total_kv);
          if (fst < 0) break;
          pre_need = std::max(pre_need, pf_fa_configs[size_t(fst)].second);
          const int step = std::min(pf_fa_configs[size_t(fst)].first, last_ch.valid_L - foff);
          if (step <= 0) break;
          foff += step;
        }
        if (!ensure_kv_capacity_and_zero(pre_need)) return false;
      }
      for (size_t ci = 0; ci < plan.size(); ++ci) {
        const auto& ch = plan[ci];
        const bool is_last_overall = (ci + 1 == plan.size() && rem == 0);
        if (!prefill_chunk(token_ids, count, off, pos3_opt, img_row_idx_opt, image_embeds_f32,
                           ch.valid_L, ch.pad_L, is_last_overall, out_next, out_logits)) {
          return false;
        }
        off += ch.valid_L;
      }
    }

    while (off < count) {
      int32_t p3[3];
      const int32_t* p3_ptr = nullptr;
      if (pos3_opt) {
        p3[0] = pos3_opt[0 * count + off];
        p3[1] = pos3_opt[1 * count + off];
        p3[2] = pos3_opt[2 * count + off];
        p3_ptr = p3;
      }
      const float* ie = (img_row_idx_opt && img_row_idx_opt[off] >= 0)
                            ? (image_embeds_f32 + size_t(img_row_idx_opt[off]) * kHidden)
                            : nullptr;
      const bool is_last = (off + 1 == count);
      if (!decode_one(token_ids[off], p3_ptr, ie, is_last, out_next, out_logits)) return false;
      ++off;
    }
    return true;
  }

  // --- Static Multi-Bucket 4-Core ViT Forward (`16x` / `4x`) ---
  bool run_vit(int mode, int valid_patches,
               const float* pixels_f32, const int32_t* pos_ids,
               const int32_t* reorder_index, const int32_t* window_index,
               float* out_embeds_f32) {
    if (failed || !pixels_f32 || !pos_ids || !reorder_index || !out_embeds_f32) return false;
    if (valid_patches <= 0 || valid_patches > vit_max_patches) return false;
    const bm_net_info_t* net = nullptr;
    const std::vector<std::pair<int, int>>* buckets = nullptr;
    if (mode == 16) {
      if ((valid_patches % 16) != 0 || !window_index || !vit_16x_net) return false;
      net = vit_16x_net;
      buckets = &vit_16x_buckets;
    } else if (mode == 4) {
      if ((valid_patches % 4) != 0 || !vit_4x_net) return false;
      net = vit_4x_net;
      buckets = &vit_4x_buckets;
    } else {
      return false;
    }

    int N = 0;
    int st_idx = -1;
    for (const auto& bk : *buckets) {
      if (bk.first >= valid_patches) {
        N = bk.first;
        st_idx = bk.second;
        break;
      }
    }
    if (st_idx < 0) return false;

    const auto& st = net->stages[st_idx];
    const int valid_post = (mode == 16) ? (valid_patches / 4) : valid_patches;
    const int N_post = (mode == 16) ? (N / 4) : N;
    const int valid_out = valid_patches / mode;
    const int N_out = N / mode;

    // 1) Copy & pad pixel_values [1, 3, 14, N*14] row-by-row (CRITICAL: preserve per-channel width!)
    const int src_w = valid_patches * kPatchSize;
    const int dst_w = N * kPatchSize;
    const int rows_3x14 = 3 * kPatchSize;
    const bool pix_is_bf16 = (net->input_dtypes[0] == BM_BFLOAT16);
    if (pix_is_bf16) {
      uint16_t* dst = static_cast<uint16_t*>(vit_pix_vaddr);
      for (int r = 0; r < rows_3x14; ++r) {
        const float* srow = pixels_f32 + size_t(r) * src_w;
        uint16_t* drow = dst + size_t(r) * dst_w;
        for (int c = 0; c < src_w; ++c) drow[c] = f32_to_bf16(srow[c]);
        if (dst_w > src_w) std::memset(drow + src_w, 0, size_t(dst_w - src_w) * 2u);
      }
    } else {
      float* dst = static_cast<float*>(vit_pix_vaddr);
      for (int r = 0; r < rows_3x14; ++r) {
        const float* srow = pixels_f32 + size_t(r) * src_w;
        float* drow = dst + size_t(r) * dst_w;
        std::memcpy(drow, srow, size_t(src_w) * 4u);
        if (dst_w > src_w) std::memset(drow + src_w, 0, size_t(dst_w - src_w) * 4u);
      }
    }

    // 2) Pad pos_ids [N]
    int32_t* pos_dst = static_cast<int32_t*>(vit_pos_vaddr);
    std::memcpy(pos_dst, pos_ids, size_t(valid_patches) * 4u);
    if (N > valid_patches) std::memset(pos_dst + valid_patches, 0, size_t(N - valid_patches) * 4u);

    // 3) Pad reorder_index [N_post] (identity indices for padded tail so valid rows are untouched)
    int32_t* reo_dst = static_cast<int32_t*>(vit_reorder_vaddr);
    std::memcpy(reo_dst, reorder_index, size_t(valid_post) * 4u);
    for (int i = valid_post; i < N_post; ++i) reo_dst[i] = i;

    // 4) Build mask_pre [1, 1, 1, N]
    const bool mpre_bf16 = (net->input_dtypes[3] == BM_BFLOAT16);
    if (mpre_bf16) {
      uint16_t* mp = static_cast<uint16_t*>(vit_mask_pre_vaddr);
      const uint16_t neg = f32_to_bf16(-10000.0f);
      std::memset(mp, 0, size_t(valid_patches) * 2u);
      for (int i = valid_patches; i < N; ++i) mp[i] = neg;
    } else {
      float* mp = static_cast<float*>(vit_mask_pre_vaddr);
      std::memset(mp, 0, size_t(valid_patches) * 4u);
      for (int i = valid_patches; i < N; ++i) mp[i] = -10000.0f;
    }

    // 5) Optional 16x inputs: window_index [N], mask_post [1, 1, 1, N_post]
    if (mode == 16) {
      int32_t* win_dst = static_cast<int32_t*>(vit_win_vaddr);
      std::memcpy(win_dst, window_index, size_t(valid_patches) * 4u);
      for (int i = valid_patches; i < N; ++i) win_dst[i] = i;

      const bool mpost_bf16 = (net->input_dtypes[5] == BM_BFLOAT16);
      if (mpost_bf16) {
        uint16_t* mp = static_cast<uint16_t*>(vit_mask_post_vaddr);
        const uint16_t neg = f32_to_bf16(-10000.0f);
        std::memset(mp, 0, size_t(valid_post) * 2u);
        for (int i = valid_post; i < N_post; ++i) mp[i] = neg;
      } else {
        float* mp = static_cast<float*>(vit_mask_post_vaddr);
        std::memset(mp, 0, size_t(valid_post) * 4u);
        for (int i = valid_post; i < N_post; ++i) mp[i] = -10000.0f;
      }
    }
    cpu_dsb_sy();

    const size_t pix_bytes = size_t(rows_3x14) * size_t(dst_w) * (pix_is_bf16 ? 2u : 4u);
    const size_t mpre_bytes = size_t(N) * (mpre_bf16 ? 2u : 4u);
    const bool out_bf16 = (net->output_dtypes[0] == BM_BFLOAT16);
    const size_t out_bytes = size_t(N_out) * kHidden * (out_bf16 ? 2u : 4u);

    bm_tensor_t ins[6];
    ins[0] = make_t(view_mem(vit_pix_buf, 0, pix_bytes), net->input_dtypes[0], st.input_shapes[0]);
    ins[1] = make_t(view_mem(vit_pos_buf, 0, size_t(N) * 4u), net->input_dtypes[1], st.input_shapes[1]);
    ins[2] = make_t(view_mem(vit_reorder_buf, 0, size_t(N_post) * 4u), net->input_dtypes[2], st.input_shapes[2]);
    ins[3] = make_t(view_mem(vit_mask_pre_buf, 0, mpre_bytes), net->input_dtypes[3], st.input_shapes[3]);
    if (mode == 16) {
      const bool mpost_bf16 = (net->input_dtypes[5] == BM_BFLOAT16);
      ins[4] = make_t(view_mem(vit_win_buf, 0, size_t(N) * 4u), net->input_dtypes[4], st.input_shapes[4]);
      ins[5] = make_t(view_mem(vit_mask_post_buf, 0, size_t(N_post) * (mpost_bf16 ? 2u : 4u)),
                      net->input_dtypes[5], st.input_shapes[5]);
    }
    bm_tensor_t out0 = make_t(view_mem(vit_out_buf, 0, out_bytes), net->output_dtypes[0], st.output_shapes[0]);
    if (!launch(net, ins, &out0) || !sync_dev()) return false;

    const size_t valid_out_bytes = size_t(valid_out) * kHidden * (out_bf16 ? 2u : 4u);
    if (bm_mem_invalidate_partial_device_mem(dev, &vit_out_buf, 0,
                                             static_cast<unsigned int>(valid_out_bytes)) != BM_SUCCESS) {
      return false;
    }
    const size_t elems = size_t(valid_out) * kHidden;
    if (out_bf16) {
      const uint16_t* src = static_cast<const uint16_t*>(vit_out_vaddr);
      for (size_t i = 0; i < elems; ++i) out_embeds_f32[i] = bf16_to_f32(src[i]);
    } else {
      std::memcpy(out_embeds_f32, vit_out_vaddr, elems * 4u);
    }
    return true;
  }

  // --- Host-RAM Prefix-Cache Snapshot / Restore ---
  size_t snapshot_bytes() const {
    const size_t conv_b = size_t(kNumLinear) * kConvDim * kConvK * 2u;
    const size_t rec_b = size_t(kNumLinear) * kRecElems * 2u;
    const size_t kv_b = size_t(kNumStages) * 2u * size_t(length) * kKvRowBytes;
    return sizeof(SnapshotHeader) + conv_b + rec_b + kv_b;
  }

  bool save_snapshot(uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
    if (failed || !dst) return false;
    const size_t need = snapshot_bytes();
    if (max_bytes < need) return false;
    SnapshotHeader hdr{};
    hdr.magic = kSnapMagic;
    hdr.version = kSnapVersion;
    hdr.length = length;
    hdr.max_pos = max_pos;
    hdr.conv_bank = 0;
    hdr.num_linear = kNumLinear;
    hdr.num_stages = kNumStages;
    std::memcpy(dst, &hdr, sizeof(hdr));
    size_t off = sizeof(hdr);

    const size_t one_stage_conv = size_t(kLinearPerStage) * kConvDim * kConvK * 2u;
    for (int s = 0; s < kNumStages; ++s) {
      if (bm_memcpy_d2s_partial(dev, dst + off, conv_stage_buf[conv_bank][s],
                                static_cast<unsigned int>(one_stage_conv)) != BM_SUCCESS) {
        return false;
      }
      off += one_stage_conv;
    }
    const size_t one_rec = size_t(kRecElems) * 2u;
    for (int i = 0; i < kNumLinear; ++i) {
      if (!read_cached(rec_buf[i], rec_vaddr[i], dst + off, one_rec)) return false;
      off += one_rec;
    }
    if (length > 0) {
      const size_t kv_b = size_t(length) * kKvRowBytes;
      for (int s = 0; s < kNumStages; ++s) {
        if (bm_memcpy_d2s_partial(dev, dst + off, view_mem(hk_buf[s], 0, kv_b),
                                  static_cast<unsigned int>(kv_b)) != BM_SUCCESS) {
          return false;
        }
        off += kv_b;
        if (bm_memcpy_d2s_partial(dev, dst + off, view_mem(hv_buf[s], 0, kv_b),
                                  static_cast<unsigned int>(kv_b)) != BM_SUCCESS) {
          return false;
        }
        off += kv_b;
      }
    }
    if (out_bytes) *out_bytes = off;
    return true;
  }

  bool restore_snapshot(const uint8_t* src, size_t bytes) {
    if (failed || !src || bytes < sizeof(SnapshotHeader)) return false;
    SnapshotHeader hdr{};
    std::memcpy(&hdr, src, sizeof(hdr));
    if (hdr.magic != kSnapMagic || hdr.version != kSnapVersion ||
        hdr.num_linear != kNumLinear || hdr.num_stages != kNumStages ||
        hdr.length < 0 || hdr.length > capacity) {
      return false;
    }
    const size_t one_stage_conv = size_t(kLinearPerStage) * kConvDim * kConvK * 2u;
    const size_t one_rec = size_t(kRecElems) * 2u;
    const size_t kv_b = size_t(hdr.length) * kKvRowBytes;
    const size_t expected =
        sizeof(SnapshotHeader) + size_t(kNumStages) * one_stage_conv +
        size_t(kNumLinear) * one_rec + size_t(kNumStages) * 2u * kv_b;
    if (bytes != expected) return false;

    dec_mask_cached_win = 0;
    dec_mask_cached_pos = -1;
    fa_mask_c_pos = -1;

    // Ensure KV capacity + zero tail for NaN immunity before loading restored rows
    int need_kv = std::max(hdr.length, initial_kv_cap());
    const int dec_st = pick_decode_stage(0, hdr.length + 1);
    if (dec_st >= 0) need_kv = std::max(need_kv, stage_wins[0][size_t(dec_st)]);
    length = 0;  // avoid copying old KV during grow
    if (!ensure_kv_capacity_and_zero(need_kv)) return false;

    size_t off = sizeof(hdr);
    for (int s = 0; s < kNumStages; ++s) {
      if (bm_memcpy_s2d_partial(dev, conv_stage_buf[0][s], const_cast<uint8_t*>(src + off),
                                static_cast<unsigned int>(one_stage_conv)) != BM_SUCCESS) {
        return false;
      }
      off += one_stage_conv;
    }
    for (int i = 0; i < kNumLinear; ++i) {
      std::memcpy(rec_vaddr[i], src + off, one_rec);
      if (!flush_cached(rec_buf[i], one_rec)) return false;
      off += one_rec;
    }
    if (hdr.length > 0) {
      for (int s = 0; s < kNumStages; ++s) {
        if (bm_memcpy_s2d_partial(dev, view_mem(hk_buf[s], 0, kv_b), const_cast<uint8_t*>(src + off),
                                  static_cast<unsigned int>(kv_b)) != BM_SUCCESS) {
          return false;
        }
        off += kv_b;
        if (bm_memcpy_s2d_partial(dev, view_mem(hv_buf[s], 0, kv_b), const_cast<uint8_t*>(src + off),
                                  static_cast<unsigned int>(kv_b)) != BM_SUCCESS) {
          return false;
        }
        off += kv_b;
      }
    }
    conv_bank = 0;
    length = hdr.length;
    max_pos = hdr.max_pos;
    return true;
  }
};

}  // namespace

extern "C" {

void* cv_mc47_open(const char* bmodel_path, int dev_id, int eos_id, int capacity) {
  if (!bmodel_path || !bmodel_path[0]) return nullptr;
  if (capacity < 64 || capacity > kMaxCapacity) return nullptr;

  std::unique_ptr<MiniCPMV47Engine> e(new (std::nothrow) MiniCPMV47Engine);
  if (!e) return nullptr;
  e->eos_id = eos_id;
  e->capacity = capacity;
  e->mrope.init(10000000.0, 11, 11, 10);

  if (bm_dev_request(&e->dev, dev_id) != BM_SUCCESS) return nullptr;
  e->rt = bmrt_create(e->dev);
  if (!e->rt) return nullptr;
  bmrt_set_flags(e->rt, BM_RUNTIME_SHARE_MEM);
  if (!bmrt_load_bmodel(e->rt, bmodel_path)) return nullptr;

  std::unordered_set<std::string> net_names;
  {
    const int num_nets = bmrt_get_network_number(e->rt);
    const char** raw = nullptr;
    bmrt_get_network_names(e->rt, &raw);
    if (raw) {
      for (int i = 0; i < num_nets; ++i) {
        if (raw[i]) net_names.emplace(raw[i]);
      }
      std::free(raw);
    }
  }
  auto req_net = [&](const std::string& name) -> const bm_net_info_t* {
    const bm_net_info_t* n = net_names.count(name) ? bmrt_get_network_info(e->rt, name.c_str()) : nullptr;
    if (!n) std::fprintf(stderr, "[mc47] missing required net: %s\n", name.c_str());
    return n;
  };
  auto opt_net = [&](const std::string& name) -> const bm_net_info_t* {
    return net_names.count(name) ? bmrt_get_network_info(e->rt, name.c_str()) : nullptr;
  };

  // 1) Load CPU W8 embedding table (`embed_w8.bin` beside bmodel)
  const std::string emb_path = dir_of_path(bmodel_path) + "/embed_w8.bin";
  if (!e->load_embed_w8(emb_path)) return nullptr;

  // 2) Required Decode shifted networks + LM head
  e->shift_head_net = req_net("minicpmv47_shift_head");
  e->shift_tail_net = req_net("minicpmv47_shift_tail");
  e->lm_head_net = req_net("minicpmv47_lm_head");
  if (!e->shift_head_net || e->shift_head_net->stage_num < 1 ||
      !e->shift_tail_net || e->shift_tail_net->stage_num < 1 ||
      !e->lm_head_net || e->lm_head_net->stage_num < 1) {
    return nullptr;
  }
  e->lm_chunk = e->lm_head_net->stages[0].output_shapes[0].dims[1];
  e->use_lm_argmax = (e->lm_head_net->output_num >= kLmChunks + 2);

  for (int s = 0; s < kNumStages - 1; ++s) {
    e->shift_stage_net[s] = req_net("minicpmv47_shift_stage_" + std::to_string(s));
    if (!e->shift_stage_net[s] || e->shift_stage_net[s]->stage_num < 1) return nullptr;
    for (int st = 0; st < e->shift_stage_net[s]->stage_num; ++st) {
      const int w = e->shift_stage_net[s]->stages[st].input_shapes[2].dims[1];
      e->stage_wins[s].push_back(w);
      if (s == 0) e->max_stage_win = std::max(e->max_stage_win, w);
    }
  }
  for (int st = 0; st < e->shift_tail_net->stage_num; ++st) {
    const int w = e->shift_tail_net->stages[st].input_shapes[2].dims[1];
    e->stage_wins[kNumStages - 1].push_back(w);
    e->max_stage_win = std::max(e->max_stage_win, w);
  }
  if (e->max_stage_win < 64) return nullptr;

  // 3) Batched static 4-core Prefill networks
  e->pf_gdn_net = opt_net("minicpmv47_pf_gdn");
  e->pf_res_add_net = opt_net("minicpmv47_pf_res_add");
  e->pf_fa_net = opt_net("minicpmv47_pf_fa");
  e->pf_expert_mlp_net = opt_net("minicpmv47_pf_expert_mlp");
  e->pf_expert_mlp_2x_net = opt_net("minicpmv47_pf_expert_mlp_2x");
  e->pf_expert_mlp_4x_net = opt_net("minicpmv47_pf_expert_mlp_4x");
  e->pf_row_gather_net = opt_net("minicpmv47_pf_row_gather");

  bool pf_ok = (e->pf_gdn_net && e->pf_res_add_net && e->pf_fa_net && e->pf_expert_mlp_net);
  for (int lid = 0; pf_ok && lid < kNumLayers; ++lid) {
    e->pf_pre_net[lid] = opt_net("minicpmv47_pf_L" + std::to_string(lid) + "_pre");
    e->pf_mid_net[lid] = opt_net("minicpmv47_pf_L" + std::to_string(lid) + "_mid");
    if (!e->pf_pre_net[lid] || !e->pf_mid_net[lid]) pf_ok = false;
  }

  if (pf_ok) {
    for (int st = 0; st < e->pf_pre_net[0]->stage_num; ++st) {
      const int L = e->pf_pre_net[0]->stages[st].input_shapes[0].dims[1];
      e->pf_lens.push_back(L);
      e->pf_max_len = std::max(e->pf_max_len, L);
    }
    for (int st = 0; st < e->pf_gdn_net->stage_num; ++st) {
      e->pf_gdn_lens.push_back(e->pf_gdn_net->stages[st].input_shapes[0].dims[1]);
    }
    for (int st = 0; st < e->pf_fa_net->stage_num; ++st) {
      const int mq = e->pf_fa_net->stages[st].input_shapes[0].dims[1];
      const int mk = e->pf_fa_net->stages[st].input_shapes[1].dims[1];
      e->pf_fa_configs.push_back({mq, mk});
      e->pf_fa_max_mq = std::max(e->pf_fa_max_mq, mq);
      e->pf_fa_max_mk = std::max(e->pf_fa_max_mk, mk);
    }
    auto extract_exp_M = [](const bm_shape_t& sh, int mult) -> int {
      if (sh.num_dims >= 3) return sh.dims[1];
      return (mult > 0) ? (sh.dims[0] / mult) : sh.dims[0];
    };
    e->exp_mlp_packed_scales = (e->pf_expert_mlp_net->input_num == 5);
    for (int st = 0; st < e->pf_expert_mlp_net->stage_num; ++st) {
      const int M = extract_exp_M(e->pf_expert_mlp_net->stages[st].input_shapes[0], 1);
      if (M > 0) {
        e->pf_exp_lens.push_back(M);
        e->pf_exp_max_len = std::max(e->pf_exp_max_len, M);
      }
    }
    if (e->pf_expert_mlp_2x_net) {
      for (int st = 0; st < e->pf_expert_mlp_2x_net->stage_num; ++st) {
        const int M = extract_exp_M(e->pf_expert_mlp_2x_net->stages[st].input_shapes[0], 2);
        if (M > 0) e->pf_exp_2x_lens.push_back(M);
      }
    }
    if (e->pf_expert_mlp_4x_net) {
      for (int st = 0; st < e->pf_expert_mlp_4x_net->stage_num; ++st) {
        const int M = extract_exp_M(e->pf_expert_mlp_4x_net->stages[st].input_shapes[0], 4);
        if (M > 0) e->pf_exp_4x_lens.push_back(M);
      }
    }
    if (e->pf_row_gather_net) {
      for (int st = 0; st < e->pf_row_gather_net->stage_num; ++st) {
        const int R = e->pf_row_gather_net->stages[st].input_shapes[1].dims[0];
        if (R > 0) e->pf_row_gather_lens.push_back(R);
      }
      std::sort(e->pf_row_gather_lens.begin(), e->pf_row_gather_lens.end());
    }

    // Resolve zero-copy unsplit mi=512 expert coeff_mem addresses from shift nets
    constexpr size_t kMinWBytes = 256u * 512u * 1024u;
    constexpr size_t kMinDwBytes = 256u * 2048u * 256u;
    constexpr size_t kMinSBytes = 256u * 16u * 512u * 2u;
    auto resolve_coeff_group = [&](const std::string& net_name, const std::vector<int>& lids) -> bool {
      int cnum = 0;
      const bm_coeff_info_t* ci = bmrt_get_coeff_info(e->rt, net_name.c_str(), 0, &cnum);
      if (!ci || cnum <= 0) return false;
      std::vector<uint64_t> gw, gs, uw, us, dw, ds;
      for (int i = 0; i < cnum; ++i) {
        const uint64_t addr = bm_mem_get_device_addr(ci[i].device_mem);
        const size_t sz = bm_mem_get_device_size(ci[i].device_mem);
        if (std::strcmp(ci[i].path, "tpu.Mlp.1") == 0 && sz >= kMinWBytes) gw.push_back(addr);
        else if (std::strcmp(ci[i].path, "tpu.Mlp.2") == 0 && sz >= kMinSBytes) gs.push_back(addr);
        else if (std::strcmp(ci[i].path, "tpu.Mlp.5") == 0 && sz >= kMinWBytes) uw.push_back(addr);
        else if (std::strcmp(ci[i].path, "tpu.Mlp.6") == 0 && sz >= kMinSBytes) us.push_back(addr);
        else if (std::strcmp(ci[i].path, "tpu.Mlp.9") == 0 && sz >= kMinDwBytes) dw.push_back(addr);
        else if (std::strcmp(ci[i].path, "tpu.Mlp.10") == 0 && sz >= kMinSBytes) ds.push_back(addr);
      }
      const size_t need = lids.size();
      if (gw.size() != need || gs.size() != need || uw.size() != need ||
          us.size() != need || dw.size() != need || ds.size() != need) {
        std::fprintf(stderr, "[mc47] %s coeff mismatch need=%zu gw=%zu gs=%zu uw=%zu us=%zu dw=%zu ds=%zu\n",
                     net_name.c_str(), need, gw.size(), gs.size(), uw.size(), us.size(), dw.size(), ds.size());
        return false;
      }
      for (size_t j = 0; j < need; ++j) {
        auto& d = e->layer_exp_coeff[lids[j]];
        d.gw = gw[j]; d.gs = gs[j]; d.uw = uw[j]; d.us = us[j]; d.dw = dw[j]; d.ds = ds[j];
      }
      return true;
    };
    if (!resolve_coeff_group("minicpmv47_shift_head", {0, 1, 2})) pf_ok = false;
    for (int s = 0; pf_ok && s < kNumStages - 1; ++s) {
      const int b = 4 * s + 3;
      if (!resolve_coeff_group("minicpmv47_shift_stage_" + std::to_string(s), {b, b + 1, b + 2, b + 3})) {
        pf_ok = false;
      }
    }
    if (pf_ok && !resolve_coeff_group("minicpmv47_shift_tail", {39})) pf_ok = false;
    e->has_batched_pf = pf_ok && e->exp_mlp_packed_scales;
  }

  // 4) Vision networks (`minicpmv47_vit_16x`, `minicpmv47_vit_4x`)
  e->vit_16x_net = opt_net("minicpmv47_vit_16x");
  e->vit_4x_net = opt_net("minicpmv47_vit_4x");
  if (e->vit_16x_net) {
    for (int st = 0; st < e->vit_16x_net->stage_num; ++st) {
      const int N = e->vit_16x_net->stages[st].input_shapes[1].dims[0];
      e->vit_16x_buckets.push_back({N, st});
      e->vit_max_patches = std::max(e->vit_max_patches, N);
    }
    std::sort(e->vit_16x_buckets.begin(), e->vit_16x_buckets.end());
  }
  if (e->vit_4x_net) {
    for (int st = 0; st < e->vit_4x_net->stage_num; ++st) {
      const int N = e->vit_4x_net->stages[st].input_shapes[1].dims[0];
      e->vit_4x_buckets.push_back({N, st});
      e->vit_max_patches = std::max(e->vit_max_patches, N);
    }
    std::sort(e->vit_4x_buckets.begin(), e->vit_4x_buckets.end());
  }

  // 5) Allocate shared engine ION scratch buffers
  bool ok = true;
  for (int b = 0; b < 2; ++b) {
    ok &= e->alloc_mapped(&e->dec_x_buf[b], &e->dec_x_vaddr[b], kHidden * 2u, /*cached=*/false);
    ok &= e->alloc(&e->dec_qg_buf[b], 2u * kQDim * 2u);
  }
  ok &= e->alloc_mapped(&e->dec_cos_buf, &e->dec_cos_vaddr, kRopeDim * 2u, /*cached=*/false);
  ok &= e->alloc_mapped(&e->dec_sin_buf, &e->dec_sin_vaddr, kRopeDim * 2u, /*cached=*/false);
  ok &= e->alloc_mapped(&e->dec_mask_buf, &e->dec_mask_vaddr, size_t(e->max_stage_win) * 2u, /*cached=*/false);

  for (int i = 0; i < kLmChunks; ++i) {
    ok &= e->alloc(&e->lm_out_buf[i], size_t(e->lm_chunk) * (opt_net("minicpmv47_cb_fa") ? 8u : 2u));
  }
  ok &= e->alloc_mapped(&e->lm_am_val_dev, &e->lm_am_val_vaddr, kLmChunks * 16u, /*cached=*/true);
  ok &= e->alloc_mapped(&e->lm_am_idx_dev, &e->lm_am_idx_vaddr, kLmChunks * 16u, /*cached=*/true);

  if (ok && e->has_batched_pf) {
    const size_t maxL = size_t(e->pf_max_len);
    for (int b = 0; b < 2; ++b) {
      ok &= e->alloc_mapped(&e->pf_x_buf[b], &e->pf_x_vaddr[b], maxL * kHidden * 2u, /*cached=*/false);
    }
    ok &= e->alloc(&e->pf_res_shared_buf, maxL * kHidden * 2u);
    ok &= e->alloc_mapped(&e->pf_cos_buf, &e->pf_cos_vaddr, maxL * kRopeDim * 2u, /*cached=*/false);
    ok &= e->alloc_mapped(&e->pf_sin_buf, &e->pf_sin_vaddr, maxL * kRopeDim * 2u, /*cached=*/false);
    ok &= e->alloc(&e->pf_gdn_q_buf, maxL * 16 * 128 * 2u);
    ok &= e->alloc(&e->pf_gdn_k_buf, maxL * 16 * 128 * 2u);
    ok &= e->alloc(&e->pf_gdn_v_buf, maxL * 32 * 128 * 2u);
    ok &= e->alloc(&e->pf_gdn_g_buf, maxL * 32 * 2u);
    ok &= e->alloc(&e->pf_gdn_beta_buf, maxL * 32 * 2u);
    ok &= e->alloc(&e->pf_gdn_core_buf, maxL * 32 * 128 * 2u);
    ok &= e->alloc(&e->pf_q_buf, maxL * kQDim * 2u);
    ok &= e->alloc(&e->pf_gate_buf, maxL * kQDim * 2u);
    ok &= e->alloc(&e->pf_fa_out_buf, maxL * kQDim * 2u);
    ok &= e->alloc(&e->pf_k_tmp_buf, maxL * kKvRowBytes);
    ok &= e->alloc(&e->pf_v_tmp_buf, maxL * kKvRowBytes);

    // GDN Schur-Apply static mask tables (C = 4, 16, 64)
    const bool gdn_is_f32 = (e->pf_gdn_net->input_dtypes[6] == BM_FLOAT32);
    const size_t gdn_elem = gdn_is_f32 ? 4u : 2u;
    auto upload_gdn_masks = [&](int C, MiniCPMV47Engine::GdnMaskSet& dst) -> bool {
      int n_steps = 0;
      for (int v = C; v > 1; v >>= 1) ++n_steps;
      const size_t mb = size_t(C) * size_t(C) * gdn_elem;
      const size_t bmb = size_t(n_steps) * mb;
      dst.C = C;
      bool loc = e->alloc(&dst.tril_t, mb) && e->alloc(&dst.tril_inc, mb) &&
                 e->alloc(&dst.block_masks, bmb) && e->alloc(&dst.eye, mb);
      if (!loc) return false;
      auto up = [&](bm_device_mem_t& m, auto pred) -> bool {
        if (gdn_is_f32) {
          std::vector<float> buf(size_t(C) * C, 0.0f);
          for (int r = 0; r < C; ++r)
            for (int c = 0; c < C; ++c) buf[size_t(r * C + c)] = pred(r, c) ? 1.0f : 0.0f;
          return bm_memcpy_s2d_partial(e->dev, m, buf.data(), static_cast<unsigned int>(mb)) == BM_SUCCESS;
        }
        const uint16_t one = f32_to_bf16(1.0f);
        std::vector<uint16_t> buf(size_t(C) * C, 0u);
        for (int r = 0; r < C; ++r)
          for (int c = 0; c < C; ++c) buf[size_t(r * C + c)] = pred(r, c) ? one : 0u;
        return bm_memcpy_s2d_partial(e->dev, m, buf.data(), static_cast<unsigned int>(mb)) == BM_SUCCESS;
      };
      loc &= up(dst.tril_t, [](int r, int c) { return r <= c; });
      loc &= up(dst.tril_inc, [](int r, int c) { return r >= c; });
      loc &= up(dst.eye, [](int r, int c) { return r == c; });
      if (gdn_is_f32) {
        std::vector<float> bm(size_t(n_steps) * C * C, 0.0f);
        for (int s = 0; s < n_steps; ++s)
          for (int r = 0; r < C; ++r)
            for (int c = 0; c < C; ++c)
              if (((r >> (s + 1)) == (c >> (s + 1))) && (((r >> s) & 1) == 1) && (((c >> s) & 1) == 0))
                bm[size_t((s * C + r) * C + c)] = 1.0f;
        loc &= (bm_memcpy_s2d_partial(e->dev, dst.block_masks, bm.data(), static_cast<unsigned int>(bmb)) == BM_SUCCESS);
      } else {
        const uint16_t one = f32_to_bf16(1.0f);
        std::vector<uint16_t> bm(size_t(n_steps) * C * C, 0u);
        for (int s = 0; s < n_steps; ++s)
          for (int r = 0; r < C; ++r)
            for (int c = 0; c < C; ++c)
              if (((r >> (s + 1)) == (c >> (s + 1))) && (((r >> s) & 1) == 1) && (((c >> s) & 1) == 0))
                bm[size_t((s * C + r) * C + c)] = one;
        loc &= (bm_memcpy_s2d_partial(e->dev, dst.block_masks, bm.data(), static_cast<unsigned int>(bmb)) == BM_SUCCESS);
      }
      return loc;
    };
    for (int st = 0; ok && st < e->pf_gdn_net->stage_num; ++st) {
      const int gC = e->pf_gdn_net->stages[st].input_shapes[6].dims[0];
      if (gC == 4 && e->pf_gdn_c4.C == 0) ok &= upload_gdn_masks(4, e->pf_gdn_c4);
      else if (gC == 16 && e->pf_gdn_c16.C == 0) ok &= upload_gdn_masks(16, e->pf_gdn_c16);
      else if (gC == 64 && e->pf_gdn_c64.C == 0) ok &= upload_gdn_masks(64, e->pf_gdn_c64);
    }

    const size_t fa_mask_elem = (e->pf_fa_net->input_dtypes[3] == BM_FLOAT32) ? 4u : 2u;
    size_t max_fa_mask_bytes = 0;
    for (const auto& cfg : e->pf_fa_configs) {
      max_fa_mask_bytes = std::max(max_fa_mask_bytes, size_t(cfg.first) * size_t(cfg.second) * fa_mask_elem);
    }
    e->pf_fa_mask_stride = align_4k(max_fa_mask_bytes);
    e->pf_fa_mask_slots = 4;
    ok &= e->alloc_mapped(&e->pf_fa_mask_buf, &e->pf_fa_mask_vaddr,
                          e->pf_fa_mask_stride * size_t(e->pf_fa_mask_slots), /*cached=*/false);

    ok &= e->alloc_mapped(&e->pf_mm_buf, &e->pf_mm_vaddr, maxL * kHidden * 2u, /*cached=*/true);
    ok &= e->alloc_mapped(&e->pf_tk_idx_buf, &e->pf_tk_idx_vaddr, maxL * kTopK * 4u, /*cached=*/true);
    ok &= e->alloc_mapped(&e->pf_tk_w_buf, &e->pf_tk_w_vaddr, maxL * kTopK * 4u, /*cached=*/true);
    ok &= e->alloc_mapped(&e->pf_moe_acc_buf, &e->pf_moe_acc_vaddr, maxL * kHidden * 2u, /*cached=*/false);
    if (ok) {
      std::memset(e->pf_moe_acc_vaddr, 0, maxL * kHidden * 2u);
      cpu_dsb_sy();
      std::vector<uint8_t> z_core(maxL * 32 * 128 * 2u, 0);
      ok &= (bm_memcpy_s2d_partial(e->dev, e->pf_gdn_core_buf, z_core.data(),
                                   static_cast<unsigned int>(z_core.size())) == BM_SUCCESS);
      std::vector<uint8_t> z_fa(maxL * kQDim * 2u, 0);
      ok &= (bm_memcpy_s2d_partial(e->dev, e->pf_fa_out_buf, z_fa.data(),
                                   static_cast<unsigned int>(z_fa.size())) == BM_SUCCESS);
    }

    const size_t bank_bytes = size_t(e->exp_bank_rows) * kHidden * 2u;
    for (int bk = 0; ok && bk < 2; ++bk) {
      ok &= e->alloc_mapped(&e->pf_exp_x_buf[bk], &e->pf_exp_x_vaddr[bk], bank_bytes, /*cached=*/false);
      ok &= e->alloc_mapped(&e->pf_exp_y_buf[bk], &e->pf_exp_y_vaddr[bk], bank_bytes, /*cached=*/true);
      if (e->pf_row_gather_net && !e->pf_row_gather_lens.empty()) {
        const size_t idx_b = size_t(std::max(e->exp_bank_rows, e->pf_row_gather_lens.back())) * 4u;
        ok &= e->alloc_mapped(&e->pf_row_gather_idx_buf[bk], &e->pf_row_gather_idx_vaddr[bk], idx_b,
                              /*cached=*/false);
      }
      if (ok) {
        std::memset(e->pf_exp_x_vaddr[bk], 0, bank_bytes);
      }
    }
    if (ok) {
      cpu_dsb_sy();
      const char* rg_env = std::getenv("CV_MC47_TPU_ROW_GATHER");
      if (rg_env && rg_env[0]) e->tpu_row_gather_mode = std::atoi(rg_env);
      const char* sync_env = std::getenv("CV_MC47_MOE_SYNC_LAUNCH");
      e->moe_async_launch = !(sync_env && std::strcmp(sync_env, "1") == 0);
      if (e->moe_async_launch) e->moe_launcher.init();
    }
  }

  // 6) Vision scratch buffers
  if (ok && e->vit_max_patches > 0) {
    const int Nmax = e->vit_max_patches;
    ok &= e->alloc_mapped(&e->vit_pix_buf, &e->vit_pix_vaddr,
                          size_t(3 * kPatchSize) * size_t(Nmax * kPatchSize) * 4u, /*cached=*/false);
    ok &= e->alloc_mapped(&e->vit_pos_buf, &e->vit_pos_vaddr, size_t(Nmax) * 4u, /*cached=*/false);
    ok &= e->alloc_mapped(&e->vit_reorder_buf, &e->vit_reorder_vaddr, size_t(Nmax) * 4u, /*cached=*/false);
    ok &= e->alloc_mapped(&e->vit_win_buf, &e->vit_win_vaddr, size_t(Nmax) * 4u, /*cached=*/false);
    ok &= e->alloc_mapped(&e->vit_mask_pre_buf, &e->vit_mask_pre_vaddr, size_t(Nmax) * 4u, /*cached=*/false);
    ok &= e->alloc_mapped(&e->vit_mask_post_buf, &e->vit_mask_post_vaddr, size_t(Nmax / 4) * 4u, /*cached=*/false);
    ok &= e->alloc_mapped(&e->vit_out_buf, &e->vit_out_vaddr, size_t(Nmax / 4) * kHidden * 4u, /*cached=*/true);
  }

  if (!ok) return nullptr;

  e->pool.init();
  if (!e->init_packed_expert_scales() || !e->init_batch(opt_net)) return nullptr;

  // Allocate permanent default SessionSlot 0 and activate it
  {
    std::unique_ptr<MiniCPMV47Engine::SessionSlot> slot0(new (std::nothrow) MiniCPMV47Engine::SessionSlot);
    if (!slot0 || !e->alloc_slot(*slot0)) return nullptr;
    e->slots.emplace(0, std::move(slot0));
    e->swap_slot_with_active(*e->slots[0]);
    e->active_slot_id = 0;
  }
  if (!e->reset()) return nullptr;

  // Warm up TPU decode kernels once at load time (eliminates cold first-token spike)
  {
    int dummy_tok = 0;
    const int warm_tok = (e->eos_id >= 0 && e->eos_id < e->vocab_size) ? e->eos_id : 0;
    if (!e->decode_one(warm_tok, nullptr, nullptr, /*compute_logits=*/true, &dummy_tok, nullptr) ||
        !e->reset()) {
      return nullptr;
    }
  }
  return e.release();
}

void cv_mc47_close(void* handle) { delete static_cast<MiniCPMV47Engine*>(handle); }

bool cv_mc47_supports_batch(void* handle) {
  return handle && static_cast<MiniCPMV47Engine*>(handle)->batch_fa;
}

bool cv_mc47_step_batch(void* handle, const int32_t* ids, const int32_t* tokens, int n, int32_t* next) {
  return handle && static_cast<MiniCPMV47Engine*>(handle)->step_batch(ids, tokens, n, next);
}

int cv_mc47_net_count(void* handle) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e ? bmrt_get_network_number(e->rt) : 0;
}

const char* cv_mc47_net_name(void* handle, int index) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e ? bmrt_get_network_name(e->rt, index) : nullptr;
}

int cv_mc47_vit_max_patches(void* handle) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e ? e->vit_max_patches : 0;
}

bool cv_mc47_reset(void* handle) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e && e->reset();
}

int cv_mc47_length(void* handle) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e ? e->length : 0;
}

int cv_mc47_max_pos(void* handle) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e ? e->max_pos : -1;
}

bool cv_mc47_vit_forward(
    void* handle, int mode, int valid_patches,
    const float* pixels_f32, const int32_t* pos_ids,
    const int32_t* reorder_index, const int32_t* window_index,
    float* out_embeds_f32) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e && e->run_vit(mode, valid_patches, pixels_f32, pos_ids, reorder_index, window_index, out_embeds_f32);
}

bool cv_mc47_append(
    void* handle, const int32_t* token_ids, int count,
    const int32_t* pos3_opt,
    const int32_t* img_row_idx_opt,
    const float* image_embeds_f32, int num_image_rows,
    int* out_next_token, float* out_logits_opt) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e && e->append(token_ids, count, pos3_opt, img_row_idx_opt, image_embeds_f32, num_image_rows,
                        out_next_token, out_logits_opt);
}

size_t cv_mc47_snapshot_size(void* handle) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e ? e->snapshot_bytes() : 0u;
}

bool cv_mc47_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e && e->save_snapshot(dst, max_bytes, out_bytes);
}

bool cv_mc47_snapshot_restore(void* handle, const uint8_t* src, size_t bytes) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e && e->restore_snapshot(src, bytes);
}

int cv_mc47_session_create(void* handle) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e ? e->create_session() : -1;
}

bool cv_mc47_session_destroy(void* handle, int slot_id) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e && e->destroy_session(slot_id);
}

bool cv_mc47_session_select(void* handle, int slot_id) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e && e->select_session(slot_id);
}

size_t cv_mc47_session_state_bytes(void* handle) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e ? e->slot_base_ion_bytes() : 0u;
}

size_t cv_mc47_kv_bytes_per_token(void* handle) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e ? e->kv_bytes_per_token() : 0u;
}

size_t cv_mc47_linear_state_bytes(void* handle) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e ? e->linear_state_bytes() : 0u;
}

}  // extern "C"
