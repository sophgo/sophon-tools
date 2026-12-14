// Native 4-core static fused Qwen3.6-35B-A3B (128K MoE + Vision) engine:
// - Single-burst 12-launch shifted Decode (shift_head + shift_stage_0..8 + shift_tail + lm_head)
//   using Even/Odd 4-core Split-K FlashDecoding (`top.FAttentionLse` + 3-way FP32 LSE merge),
//   zero mid-token bm_thread_sync, lazy 128K ION KV cache, and hardware sliding zeroing (NaN-proof).
// - Zero-copy batched 4-core static Prefill: 1D DP pad single-chunk (L in 4..2048), 3D Schur-Apply
//   GDN (C=min(L,32)), 4-core M-tiled causal FA (`qwen36_pf_fa_causal`, up to 64K zero-mask) with
//   explicit-mask tiled `qwen36_pf_fa` fallback up to 128K, 18-IO 4x/2x/1x packed-scale A16MatMul
//   MoE with async double-buffered CPU/TPU wave overlap + TPU row gather, and weight-free res_add.
// - Static multi-bucket 4-core BF16 Qwen3.5 ViT (`vit`, with legacy dynamic fallback).
// - File-backed MAP_SHARED mmap CPU BF16/W8 token embedding + Interleaved 3D M-RoPE.
// - O10 multi-slot zero-copy ION sessions + Host-RAM prefix-cache snapshot/restore.

#include "cv84x6_embed_table.h"
#include "cv84x6_lm_head.h"
#include "qwen36_moe_fast_engine.h"
#include "cv84x6_static_vit.h"
#include "cv84x6_vit_guard.h"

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
#include <map>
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

using cv84x6::q36m::bf16_to_f32;
using cv84x6::q36m::cpu_dsb_sy;
using cv84x6::q36m::f32_to_bf16;
using cv84x6::q36m::fill_splitk_mask_half_bf16;
using cv84x6::q36m::kSnapMagic;
using cv84x6::q36m::kSnapVersion;
using cv84x6::q36m::make_splitk_mask_plan;
using cv84x6::q36m::MRopeTable;
using cv84x6::q36m::SplitKMaskPlan;

thread_local std::string g_last_err;

void set_err(const std::string& msg) {
  g_last_err = msg;
  std::fprintf(stderr, "[q36m] %s\n", msg.c_str());
}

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
constexpr int kDefaultVocab = 248320;
constexpr int kLmChunks = 4;
constexpr int kLmChunk = kDefaultVocab / kLmChunks;       // 62080
constexpr int kNumExperts = 256;
constexpr int kTopK = 8;
constexpr int kMaxCapacity = 262144;
constexpr size_t kPageSize = 4096u;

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

struct Qwen36MoeEngine {
  bm_handle_t dev = nullptr;
  void* rt = nullptr;
  int eos_id = 248044;
  int capacity = 131072;
  int vocab_size = kDefaultVocab;
  int lm_chunk = kLmChunk;
  bool use_lm_argmax = true;
  bool failed = false;
  bool hw_fault = false;
  std::string dump_hidden_dir;
  int dump_step_idx = 0;

  // Network descriptors
  const bm_net_info_t* shift_head_net = nullptr;
  const bm_net_info_t* shift_stage_net[kNumStages - 1]{};
  const bm_net_info_t* shift_tail_net = nullptr;
  const bm_net_info_t* lm_head_net = nullptr;

  const bm_net_info_t* pf_pre_net[kNumLayers]{};
  const bm_net_info_t* pf_mid_net[kNumLayers]{};
  const bm_net_info_t* pf_gdn_net = nullptr;
  const bm_net_info_t* pf_res_add_net = nullptr;
  const bm_net_info_t* pf_fa_causal_net = nullptr;
  const bm_net_info_t* pf_fa_net = nullptr;
  const bm_net_info_t* pf_expert_mlp_net = nullptr;
  const bm_net_info_t* pf_expert_mlp_2x_net = nullptr;
  const bm_net_info_t* pf_expert_mlp_4x_net = nullptr;
  const bm_net_info_t* pf_row_gather_net = nullptr;

  const bm_net_info_t* vit_net = nullptr;
  cv84x6_vit::StaticVitSpec vit_spec{};
  int vit_max_patches = 0;
  int vit_patch_dim = 0;

  // Discovered stage tables
  std::vector<int> stage_wins[kNumStages];
  int max_stage_win = 0;
  bool splitk_decode = true;  // 14-input shift_stage & 8-input shift_tail (Even/Odd Split-K)
  std::vector<int> pf_lens;
  int pf_max_len = 0;
  std::vector<int> pf_gdn_lens;
  std::map<std::pair<int, int>, int> pf_fa_causal_map;  // (mq, mk) -> stage_idx
  std::vector<std::pair<int, int>> pf_fa_configs;       // (mq, mk)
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

  cv84x6::EmbedTable embed;
  MRopeTable mrope{};

  // Expert coeff_mem addresses (resolved once at open from shift_head/stage/tail)
  struct LayerExpertCoeffAddrs {
    uint64_t gw = 0, gs = 0, uw = 0, us = 0, dw = 0, ds = 0;
  };
  LayerExpertCoeffAddrs layer_exp_coeff[kNumLayers]{};
  static constexpr size_t kPackedScaleExpertElems = 49152u;
  static constexpr size_t kPackedScaleExpertBytes = kPackedScaleExpertElems * 2u;   // 96 KiB
  static constexpr size_t kPackedScaleLayerBytes = 256u * kPackedScaleExpertBytes;  // 24 MiB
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

  // Engine-owned global ION allocations
  std::vector<bm_device_mem_t> owned_mems;
  std::vector<MappedDevMem> owned_mapped;

  // Shared Decode scratch buffers
  bm_device_mem_t dec_x_buf[2]{};
  void* dec_x_vaddr[2]{};
  bm_device_mem_t dec_qg_buf[2]{};
  bm_device_mem_t dec_cos_buf{};
  void* dec_cos_vaddr = nullptr;
  bm_device_mem_t dec_sin_buf{};
  void* dec_sin_vaddr = nullptr;
  bm_device_mem_t dec_mask_buf{};
  void* dec_mask_vaddr = nullptr;
  bm_device_mem_t dec_cur_mask_zero_buf{};
  bm_device_mem_t dec_cur_mask_neg_buf{};
  int dec_mask_cached_win = 0;
  int dec_mask_cached_pos = -1;

  struct DecodeBatch {
    const bm_net_info_t* layers[kNumLayers]{};
    const bm_net_info_t* pre[kNumStages]{};
    const bm_net_info_t* lm = nullptr;
  } cb[2];
  const bm_net_info_t* cb_fa = nullptr;
  bm_device_mem_t cb_mask{}, cb_pad{};
  void *cb_mask_ptr = nullptr, *cb_att_ptr = nullptr;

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
    int bm_steps = 0;
    bm_device_mem_t tril_t{};
    bm_device_mem_t tril_inc{};
    bm_device_mem_t block_masks{};
    bm_device_mem_t eye{};
  };
  std::unordered_map<int, GdnMaskSet> pf_gdn_masks;  // keyed by C (4, 16, 32, 64)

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
  int tpu_row_gather_mode = 2;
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

  // Static multi-bucket / legacy dynamic 4-core BF16 Qwen3.5 ViT scratch buffers
  bm_device_mem_t vit_in_px{};
  bm_device_mem_t vit_in_pid{};
  bm_device_mem_t vit_in_pidx{};
  bm_device_mem_t vit_in_pw{};
  bm_device_mem_t vit_in_mask{};
  bm_device_mem_t vit_out{};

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
  ~Qwen36MoeEngine() {
    moe_launcher.shutdown();
    pool.shutdown();
    embed.close();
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
      try {
        bmrt_destroy(rt);
      } catch (...) {
      }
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
      set_err("bm_malloc_device_byte failed (" + std::to_string(bytes) + " B)");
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
      set_err("bm_malloc_device_byte mapped failed (" + std::to_string(sz) + " B)");
      return false;
    }
    if ((out->u.device.device_addr & (kPageSize - 1u)) != 0) {
      bm_free_device(dev, *out);
      *out = bm_device_mem_t{};
      set_err("Device allocation not 4K-aligned");
      return false;
    }
    unsigned long long va = 0;
    bm_status_t st = cached ? bm_mem_mmap_device_mem(dev, out, &va)
                            : bm_mem_mmap_device_mem_no_cache(dev, out, &va);
    if (st != BM_SUCCESS || va == 0) {
      bm_free_device(dev, *out);
      *out = bm_device_mem_t{};
      set_err("bm_mem_mmap_device_mem failed");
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
      set_err(std::string("bmrt_launch_tensor_ex failed: ") + (net->name ? net->name : "?"));
      hw_fault = true;
      failed = true;
    }
    return ok;
  }

  bool sync_dev() {
    if (hw_fault || failed) return false;
    if (bm_thread_sync(dev) != BM_SUCCESS) {
      set_err("bm_thread_sync failed");
      hw_fault = true;
      failed = true;
      return false;
    }
    return true;
  }

  void maybe_dump_hidden(const char* tag, bm_device_mem_t buf, int row_idx = 0) {
    if (dump_hidden_dir.empty()) return;
    if (bm_thread_sync(dev) != BM_SUCCESS) return;
    uint16_t raw[kHidden]{};
    bm_device_mem_t row = view_mem(buf, size_t(row_idx) * kHidden * 2u, kHidden * 2u);
    if (bm_memcpy_d2s_partial(dev, raw, row, kHidden * 2u) != BM_SUCCESS) return;
    float f32[kHidden];
    for (int i = 0; i < kHidden; ++i) f32[i] = bf16_to_f32(raw[i]);
    std::string fn = dump_hidden_dir + "/step" + std::to_string(dump_step_idx) + "_" + tag + ".bin";
    if (FILE* f = std::fopen(fn.c_str(), "wb")) {
      std::fwrite(f32, sizeof(float), kHidden, f);
      std::fclose(f);
    }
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
    return std::min(cap_max, 2304);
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
        set_err("zero_kv_range bm_memset_device_ext failed");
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

  bool ensure_kv_capacity_and_zero(int need_rows) {
    if (failed) return false;
    const int cap_max = std::max(64, std::max(capacity, max_stage_win));
    const int req = std::min(cap_max, std::max(need_rows, 64));
    if (kv_cap < req) {
      int target = std::max(initial_kv_cap(), req);
      // Prefer exact compiled window sizes (avoids overshooting 65792 -> 131072 during 64K decode!)
      int chosen_win = -1;
      if (!stage_wins[0].empty()) {
        for (int w : stage_wins[0]) {
          if (w >= req) {
            chosen_win = w;
            break;
          }
        }
      }
      if (chosen_win >= req && chosen_win <= cap_max) {
        target = chosen_win;
      } else {
        target = std::max(initial_kv_cap(), 2304);
        while (target < req && target < cap_max) {
          target = (target >= cap_max / 2) ? cap_max : (target * 2);
        }
        if (target < req) target = req;
      }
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
          set_err("KV grow malloc failed (" + std::to_string(alloc_b) + " B/layer)");
          return false;
        }
      }
      if (length > 0 && kv_cap > 0) {
        const size_t copy_b = size_t(length) * kKvRowBytes;
        for (int s = 0; s < kNumStages; ++s) {
          if (bm_memcpy_d2d_byte(dev, new_hk[s], 0, hk_buf[s], 0, copy_b) != BM_SUCCESS ||
              bm_memcpy_d2d_byte(dev, new_hv[s], 0, hv_buf[s], 0, copy_b) != BM_SUCCESS) {
            cleanup_new();
            set_err("KV grow d2d copy failed");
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
      for (int i = lo; i < hi; ++i) std::memset(sl.rec_vaddr[i], 0, kRecElems * 2u);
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
    if (it_cur != slots.end()) swap_slot_with_active(*it_cur->second);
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

  // --- Pre-interleaved W4BF16 expert scales (0x4100, scale) for 18-IO 4x MoE ---
  bool init_packed_expert_scales() {
    if (!has_batched_pf || !exp_mlp_packed_scales) return true;
    const char* env = std::getenv("CV_Q36M_PACKED_SCALES");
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
        for (int lid = 0; lid < kNumLayers; ++lid) owned_mems.push_back(pf_exp_packed_scales_ion[lid]);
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
    for (size_t i = 0; i < ws.size(); ++i) {
      if (ws[i] >= need_kv) return static_cast<int>(i);
    }
    return -1;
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

  int pick_pf_fa_causal_stage(int mq, int mk) const {
    auto it = pf_fa_causal_map.find({mq, mk});
    return (it == pf_fa_causal_map.end()) ? -1 : it->second;
  }

  // On CV84X6 4-core Qwen3.6 (kv_heads=2), explicit-mask `qwen36_pf_fa` maps
  // KV heads onto cores 0/1 while cores 2/3 hold 128B dummy ops. When
  // mk / mq > 4160 (e.g., mq=4 at mk>=24832 or mq=16 at mk>=98560), active
  // cores 0/1 exceed ~14.5 MB BDC and split into >=2 command groups while idle
  // cores 2/3 stay at 1 group (`glens=[2..8, 2..8, 1, 1]`), deadlocking the
  // 4-core mailbox. Always skip such asymmetric multi-group stages and promote
  // `mq` up to a single-group stage (mq=16 for mk<=65792, mq=64 up to 131072).
  static constexpr int kPfFaMaxMkPerMq = 4160;
  static bool is_pf_fa_stage_safe(int mq, int mk) {
    return mq >= 64 || int64_t(mk) <= int64_t(mq) * kPfFaMaxMkPerMq;
  }

  int pick_pf_fa_slice(int rem_valid, int rem_buf, int total_kv) const {
    int best = -1;
    int best_cov = -1;
    int best_mk = INT_MAX;
    for (size_t i = 0; i < pf_fa_configs.size(); ++i) {
      const int mq = pf_fa_configs[i].first;
      const int mk = pf_fa_configs[i].second;
      if (mk < total_kv || mq > rem_buf) continue;
      if (!is_pf_fa_stage_safe(mq, mk)) continue;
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
    if (valid_L == pad_L && pick_pf_fa_causal_stage(pad_L, total_kv) >= 0) return true;
    if (!pf_fa_net || pf_fa_configs.empty()) return false;
    const int buf_limit = std::max(pad_L, pf_max_len);
    int off = 0;
    while (off < valid_L) {
      const int st = pick_pf_fa_slice(valid_L - off, buf_limit - off, total_kv);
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

  // --- LM Head ---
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

  // --- Even/Odd 4-core Split-K Decode mask updater (0 or 2 bytes per step!) ---
  void update_decode_mask(int win, int pos) {
    uint16_t* mp = static_cast<uint16_t*>(dec_mask_vaddr);
    if (splitk_decode) {
      if (dec_mask_cached_win == win && dec_mask_cached_pos + 1 == pos) {
        // When pos is odd (2m+1), pair m=(pos/2) becomes newly complete -> unmask mp[m].
        // When pos is even (2m), full_pairs is unchanged -> 0 bytes written!
        if ((pos & 1) == 1) {
          const int pair_idx = pos / 2;
          if (pair_idx < win / 2) {
            mp[pair_idx] = 0u;
            cpu_dsb_sy();
          }
        }
        dec_mask_cached_pos = pos;
        return;
      }
      fill_splitk_mask_half_bf16(mp, win, pos);
      cpu_dsb_sy();
      dec_mask_cached_win = win;
      dec_mask_cached_pos = pos;
      return;
    }
    // Non-splitk fallback
    if (dec_mask_cached_win == win && dec_mask_cached_pos + 1 == pos) {
      mp[pos] = 0u;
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

  // --- Single-burst 12-launch Even/Odd Split-K Decode ---
  bool decode_one(int32_t tok, const int32_t* pos3_one, const uint16_t* img_embed_bf16_opt,
                  bool compute_logits, int* out_next, float* out_logits) {
    if (failed || length >= capacity) return false;
    const int pos = length;
    const int st_idx = pick_decode_stage(0, pos + 1);
    if (st_idx < 0) return false;
    const int win = stage_wins[0][size_t(st_idx)];
    if (!ensure_kv_capacity_and_zero(win)) return false;

    // 1) Write input hidden [1, 1, 2048] BF16 into WC dec_x_buf[0]
    uint16_t* x_dst = static_cast<uint16_t*>(dec_x_vaddr[0]);
    if (img_embed_bf16_opt) {
      std::memcpy(x_dst, img_embed_bf16_opt, kHidden * 2u);
    } else {
      embed.lookup_bf16(tok, x_dst);
    }

    // 2) Compute Interleaved 3D M-RoPE cos/sin [1, 1, 1, 64] BF16
    int32_t next_max_pos = max_pos;
    if (pos3_one) {
      const int32_t pt = pos3_one[0], ph = pos3_one[1], pw = pos3_one[2];
      mrope.compute_3d_bf16(pt, ph, pw, static_cast<uint16_t*>(dec_cos_vaddr),
                            static_cast<uint16_t*>(dec_sin_vaddr));
      next_max_pos = std::max(next_max_pos, std::max(pt, std::max(ph, pw)));
    } else {
      const int32_t p = max_pos + 1;
      mrope.compute_1d_bf16(p, static_cast<uint16_t*>(dec_cos_vaddr),
                            static_cast<uint16_t*>(dec_sin_vaddr));
      next_max_pos = p;
    }

    // 3) Update Split-K mask_half [1, 1, 1, win/2] BF16 (0 or 2 bytes) + dsb
    update_decode_mask(win, pos);
    cpu_dsb_sy();

    const int cb_in = conv_bank;
    const int cb_out = 1 - cb_in;
    const SplitKMaskPlan skp = make_splitk_mask_plan(win, pos);
    const bm_device_mem_t cur_mask_dev = skp.cur_active ? dec_cur_mask_zero_buf : dec_cur_mask_neg_buf;
    const size_t cur_kv_off = size_t(pos) * kKvRowBytes;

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
          make_t(view_mem(hk_buf[0], cur_kv_off, kKvRowBytes), net->output_dtypes[3], st.output_shapes[3]),
          make_t(view_mem(hv_buf[0], cur_kv_off, kKvRowBytes), net->output_dtypes[4], st.output_shapes[4]),
      };
      if (!launch(net, ins, outs)) return false;
      maybe_dump_hidden("dec_L02", dec_x_buf[1]);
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
      bm_tensor_t outs[5] = {
          make_t(dec_x_buf[1 - x_in], net->output_dtypes[0], st.output_shapes[0]),
          make_t(conv_stage_buf[cb_out][s + 1], net->output_dtypes[1], st.output_shapes[1]),
          make_t(dec_qg_buf[1 - qg_in], net->output_dtypes[2], st.output_shapes[2]),
          make_t(view_mem(hk_buf[s + 1], cur_kv_off, kKvRowBytes), net->output_dtypes[3], st.output_shapes[3]),
          make_t(view_mem(hv_buf[s + 1], cur_kv_off, kKvRowBytes), net->output_dtypes[4], st.output_shapes[4]),
      };
      if (splitk_decode) {
        bm_tensor_t ins[14] = {
            make_t(dec_x_buf[x_in], net->input_dtypes[0], st.input_shapes[0]),
            make_t(dec_qg_buf[qg_in], net->input_dtypes[1], st.input_shapes[1]),
            make_t(view_mem(hk_buf[s], 0, size_t(s_win) * kKvRowBytes), net->input_dtypes[2], st.input_shapes[2]),
            make_t(view_mem(hv_buf[s], 0, size_t(s_win) * kKvRowBytes), net->input_dtypes[3], st.input_shapes[3]),
            make_t(view_mem(dec_mask_buf, 0, size_t(s_win / 2) * 2u), net->input_dtypes[4], st.input_shapes[4]),
            make_t(view_mem(hk_buf[s], cur_kv_off, kKvRowBytes), net->input_dtypes[5], st.input_shapes[5]),
            make_t(view_mem(hv_buf[s], cur_kv_off, kKvRowBytes), net->input_dtypes[6], st.input_shapes[6]),
            make_t(view_mem(cur_mask_dev, 0, 2u), net->input_dtypes[7], st.input_shapes[7]),
            make_t(conv_stage_buf[cb_in][s + 1], net->input_dtypes[8], st.input_shapes[8]),
            make_t(rec_buf[l_next + 0], net->input_dtypes[9], st.input_shapes[9]),
            make_t(rec_buf[l_next + 1], net->input_dtypes[10], st.input_shapes[10]),
            make_t(rec_buf[l_next + 2], net->input_dtypes[11], st.input_shapes[11]),
            make_t(dec_cos_buf, net->input_dtypes[12], st.input_shapes[12]),
            make_t(dec_sin_buf, net->input_dtypes[13], st.input_shapes[13]),
        };
        if (!launch(net, ins, outs)) return false;
      } else {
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
        if (!launch(net, ins, outs)) return false;
      }
      x_in = 1 - x_in;
      qg_in = 1 - qg_in;
      if (!dump_hidden_dir.empty()) {
        char tag[32];
        std::snprintf(tag, sizeof(tag), "dec_L%02d", 4 * (s + 1) + 2);
        maybe_dump_hidden(tag, dec_x_buf[x_in]);
      }
    }

    {
      const auto* net = shift_tail_net;
      const int t_st = pick_decode_stage(kNumStages - 1, pos + 1);
      if (t_st < 0) return false;
      const int t_win = stage_wins[kNumStages - 1][size_t(t_st)];
      const auto& st = net->stages[t_st];
      bm_tensor_t out0 = make_t(dec_x_buf[1 - x_in], net->output_dtypes[0], st.output_shapes[0]);
      if (splitk_decode) {
        bm_tensor_t ins[8] = {
            make_t(dec_x_buf[x_in], net->input_dtypes[0], st.input_shapes[0]),
            make_t(dec_qg_buf[qg_in], net->input_dtypes[1], st.input_shapes[1]),
            make_t(view_mem(hk_buf[kNumStages - 1], 0, size_t(t_win) * kKvRowBytes),
                   net->input_dtypes[2], st.input_shapes[2]),
            make_t(view_mem(hv_buf[kNumStages - 1], 0, size_t(t_win) * kKvRowBytes),
                   net->input_dtypes[3], st.input_shapes[3]),
            make_t(view_mem(dec_mask_buf, 0, size_t(t_win / 2) * 2u), net->input_dtypes[4], st.input_shapes[4]),
            make_t(view_mem(hk_buf[kNumStages - 1], cur_kv_off, kKvRowBytes),
                   net->input_dtypes[5], st.input_shapes[5]),
            make_t(view_mem(hv_buf[kNumStages - 1], cur_kv_off, kKvRowBytes),
                   net->input_dtypes[6], st.input_shapes[6]),
            make_t(view_mem(cur_mask_dev, 0, 2u), net->input_dtypes[7], st.input_shapes[7]),
        };
        if (!launch(net, ins, &out0)) return false;
      } else {
        bm_tensor_t ins[5] = {
            make_t(dec_x_buf[x_in], net->input_dtypes[0], st.input_shapes[0]),
            make_t(dec_qg_buf[qg_in], net->input_dtypes[1], st.input_shapes[1]),
            make_t(view_mem(hk_buf[kNumStages - 1], 0, size_t(t_win) * kKvRowBytes),
                   net->input_dtypes[2], st.input_shapes[2]),
            make_t(view_mem(hv_buf[kNumStages - 1], 0, size_t(t_win) * kKvRowBytes),
                   net->input_dtypes[3], st.input_shapes[3]),
            make_t(view_mem(dec_mask_buf, 0, size_t(t_win) * 2u), net->input_dtypes[4], st.input_shapes[4]),
        };
        if (!launch(net, ins, &out0)) return false;
      }
      x_in = 1 - x_in;
      maybe_dump_hidden("dec_L39", dec_x_buf[x_in]);
    }

    if (compute_logits) {
      if (!launch_lm_head(dec_x_buf[x_in])) return false;
    }
    if (!sync_dev()) return false;

    conv_bank = cb_out;
    length = pos + 1;
    max_pos = next_max_pos;
    if (!dump_hidden_dir.empty()) ++dump_step_idx;

    if (compute_logits) {
      return read_logits_and_argmax(out_next, out_logits);
    }
    return true;
  }

  // The active slot lives outside the map. Park it in slot 0 before borrowing
  // descriptors so that KV growth cannot invalidate a submitted row.
  bool step_batch(const int32_t* ids, const int32_t* tokens, int count, int32_t* result) {
    if (failed || !ids || !tokens || !result || count < 1 || count > 4 || !cb_fa) return false;
    SessionSlot* rows[4]{};
    for (int i = 0; i < count; ++i) {
      const auto it = slots.find(ids[i]);
      if (ids[i] <= 0 || it == slots.end() || tokens[i] < 0 || tokens[i] >= vocab_size) return false;
      for (int j = 0; j < i; ++j) if (ids[i] == ids[j]) return false;
      rows[i] = it->second.get();
    }
    if (count == 1) {
      return select_session(ids[0]) && decode_one(tokens[0], nullptr, nullptr, true, result, nullptr);
    }
    const int batch = count == 2 ? 2 : 4;
    const auto& nets = cb[batch == 2 ? 0 : 1];
    int stages[4]{};
    for (int i = 0; i < count; ++i) {
      if (!select_session(ids[i]) || length >= capacity) return false;
      stages[i] = pick_decode_stage(0, length + 1);
      if (stages[i] < 0) return false;
      const int win = stage_wins[0][stages[i]];
      if (!ensure_kv_capacity_and_zero(win)) return false;
      embed.lookup_bf16(tokens[i], static_cast<uint16_t*>(pf_x_vaddr[0]) + i * kHidden);
      mrope.compute_1d_bf16(max_pos + 1, static_cast<uint16_t*>(pf_cos_vaddr) + i * kRopeDim,
                            static_cast<uint16_t*>(pf_sin_vaddr) + i * kRopeDim);
      fill_splitk_mask_half_bf16(static_cast<uint16_t*>(cb_mask_ptr) + i * max_stage_win / 2, win, length);
    }
    if (!select_session(0)) return false;
    constexpr size_t conv_bytes = kConvDim * kConvK * 2u;
    constexpr size_t att_bytes = kQDim * 2u;
    if (count < batch) {
      // Padding owns no session. Never use a real row as a dummy recurrent state.
      std::memset(static_cast<uint16_t*>(pf_x_vaddr[0]) + count * kHidden, 0, kHidden * 2u);
      std::memset(static_cast<uint16_t*>(pf_cos_vaddr) + count * kRopeDim, 0, kRopeDim * 2u);
      std::memset(static_cast<uint16_t*>(pf_sin_vaddr) + count * kRopeDim, 0, kRopeDim * 2u);
      std::memset(static_cast<uint8_t*>(cb_att_ptr) + count * att_bytes, 0, att_bytes);
    }
    cpu_dsb_sy();

    auto run = [&](const bm_net_info_t* net, int stage, const bm_device_mem_t* in,
                   const bm_device_mem_t* out) {
      const auto& st = net->stages[stage];
      bm_tensor_t ins[9], outs[10];
      for (int i = 0; i < net->input_num; ++i)
        ins[i] = make_t(in[i], net->input_dtypes[i], st.input_shapes[i]);
      for (int i = 0; i < net->output_num; ++i)
        outs[i] = make_t(out[i], net->output_dtypes[i], st.output_shapes[i]);
      return launch(net, ins, outs);
    };
    int cur = 0;
    for (int lid = 0; lid < kNumLayers; ++lid) {
      const int s = lid / 4;
      bm_device_mem_t in[9] = {pf_x_buf[cur]};
      bm_device_mem_t out[10] = {pf_x_buf[1 - cur]};
      // TopK is consumed inside each graph. Reuse the aligned scratch base:
      // a 64-byte offset on this IO tag stalls the next GDN on CV84X6.
      const auto routes = view_mem(pf_tk_idx_buf, 0, 64u);
      if (lid % 4 != 3) {
        const int l = 3 * s + lid % 4;
        for (int i = 0; i < batch; ++i) {
          auto* r = rows[i];
          in[1 + i*2] = r ? r->conv_buf[r->conv_bank][l] : view_mem(cb_pad, 0, conv_bytes);
          in[2 + i*2] = r ? r->rec_buf[l] : view_mem(cb_pad, 2 * conv_bytes, kRecElems * 2u);
          out[1 + i] = r ? r->conv_buf[1 - r->conv_bank][l] : view_mem(cb_pad, conv_bytes, conv_bytes);
        }
        out[batch + 1] = routes;
        if (!run(nets.layers[lid], 0, in, out)) return false;
      } else {
        bm_device_mem_t pre_in[] = {in[0], pf_cos_buf, pf_sin_buf};
        bm_device_mem_t pre_out[10] = {pf_q_buf, pf_gate_buf};
        for (int i = 0; i < batch; ++i) {
          auto* r = rows[i];
          const size_t offset = r ? size_t(r->length) * kKvRowBytes : 0;
          pre_out[2+i*2] = r ? view_mem(r->hk_buf[s], offset, kKvRowBytes) : pf_k_tmp_buf;
          pre_out[3+i*2] = r ? view_mem(r->hv_buf[s], offset, kKvRowBytes) : pf_v_tmp_buf;
        }
        if (!run(nets.pre[s], 0, pre_in, pre_out)) return false;
        for (int i = 0; i < count; ++i) {
          auto* r = rows[i];
          const int win = stage_wins[0][stages[i]];
          bm_device_mem_t fa_in[] = {
              view_mem(pf_q_buf, i * att_bytes, att_bytes), r->hk_buf[s], r->hv_buf[s],
              view_mem(cb_mask, size_t(i) * max_stage_win, win), pre_out[2+i*2], pre_out[3+i*2],
              (r->length & 1) ? dec_cur_mask_neg_buf : dec_cur_mask_zero_buf};
          auto fa_out = view_mem(pf_fa_out_buf, i * att_bytes, att_bytes);
          if (!run(cb_fa, stages[i], fa_in, &fa_out)) return false;
        }
        in[1] = pf_fa_out_buf;
        in[2] = pf_gate_buf;
        out[1] = routes;
        if (!run(nets.layers[lid], 0, in, out)) return false;
      }
      cur = 1 - cur;
    }
    bm_device_mem_t lm_out[] = {lm_out_buf[0], lm_out_buf[1], lm_out_buf[2], lm_out_buf[3],
                                lm_am_val_dev, lm_am_idx_dev};
    if (!run(nets.lm, 0, &pf_x_buf[cur], lm_out) || !sync_dev()) return false;
    float vals[4][kLmChunks];
    int32_t indices[4][kLmChunks];
    if (!read_cached(lm_am_val_dev, lm_am_val_vaddr, vals, count * sizeof(vals[0])) ||
        !read_cached(lm_am_idx_dev, lm_am_idx_vaddr, indices, count * sizeof(indices[0]))) {
      failed = true;  // Recurrent state was mutated in place. Do not retry this token.
      return false;
    }
    for (int i = 0; i < count; ++i) {
      const int best = std::max_element(vals[i], vals[i] + kLmChunks) - vals[i];
      result[i] = best * lm_chunk + indices[i][best];
      rows[i]->conv_bank ^= 1;
      ++rows[i]->length;
      ++rows[i]->max_pos;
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

    const char* pad_env = std::getenv("CV_Q36M_PF_PAD_SINGLE");
    const bool can_pad = !(pad_env && std::strcmp(pad_env, "0") == 0);
    const int min_L = pf_lens.front();
    const int max_L = pf_lens.back();

    auto chunk_feasible = [&](int cur_pos, int valid_L, int pad_L) -> bool {
      if (cur_pos + valid_L > capacity) return false;
      return can_tile_causal_fa(valid_L, pad_L, cur_pos + valid_L);
    };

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
                  vst1q_u16(op, vcombine_u16(cv84x6::q36m::f32x4_to_bf16x4_tpu(a0),
                                             cv84x6::q36m::f32x4_to_bf16x4_tpu(a1)));
                  vst1q_u16(op + 8, vcombine_u16(cv84x6::q36m::f32x4_to_bf16x4_tpu(a2),
                                                 cv84x6::q36m::f32x4_to_bf16x4_tpu(a3)));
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

    const auto* add_net = pf_res_add_net;
    const auto& ast = add_net->stages[pf_st];
    const size_t rb = size_t(L) * kHidden * 2u;
    bm_tensor_t ains[2] = {
        make_t(res_shared, add_net->input_dtypes[0], ast.input_shapes[0]),
        make_t(view_mem(pf_moe_acc_buf, 0, rb), add_net->input_dtypes[1], ast.input_shapes[1]),
    };
    bm_tensor_t aout = make_t(res_out, add_net->output_dtypes[0], ast.output_shapes[0]);
    if (!launch(add_net, ains, &aout)) return false;
    if (!dump_hidden_dir.empty()) {
      char tag[32];
      std::snprintf(tag, sizeof(tag), "pf_L%02d", lid);
      maybe_dump_hidden(tag, res_out, vL - 1);
    }
    return true;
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

    // 2) Weight-free 3D Schur-Apply GDN strictly over [0..vL) (ping-pong for L > max_gdn_len)
    {
      const auto* gnet = pf_gdn_net;
      int gdn_queued = 0;
      for (int off = 0; off < vL;) {
        const int g_st = pick_pf_gdn_stage_le(vL - off);
        if (g_st < 0) return false;
        const int gL = pf_gdn_lens[size_t(g_st)];
        const auto& gst = gnet->stages[g_st];
        const int gC = gst.input_shapes[6].dims[0];
        auto it_m = pf_gdn_masks.find(gC);
        if (it_m == pf_gdn_masks.end()) return false;
        const GdnMaskSet& gms = it_m->second;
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

    // 3) Post-GDN pre-MoE (`qwen36_pf_L{lid}_mid`)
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

    const int causal_st = (!is_padded && pf_fa_causal_net) ? pick_pf_fa_causal_stage(L, total_kv) : -1;

    struct FaSlice {
      int off, fa_st, mq, mk, slice_valid;
    };
    std::vector<FaSlice> fa_slices;
    if (causal_st < 0) {
      fa_slices.reserve(16);
      const int buf_limit = std::max(L, pf_max_len);
      int max_mk_used = 0;
      for (int off = 0; off < vL;) {
        const int rem = vL - off;
        const int fa_st = pick_pf_fa_slice(rem, buf_limit - off, total_kv);
        if (fa_st < 0) return false;
        const int mq = pf_fa_configs[size_t(fa_st)].first;
        const int mk = pf_fa_configs[size_t(fa_st)].second;
        const int slice_valid = std::min(mq, rem);
        fa_slices.push_back(FaSlice{off, fa_st, mq, mk, slice_valid});
        max_mk_used = std::max(max_mk_used, mk);
        off += slice_valid;
      }
      // Grow KV before launching pf_pre_net so hk_buf/hv_buf are never reallocated mid-layer.
      if (kv_cap < max_mk_used) {
        if (!sync_dev() || !ensure_kv_capacity_and_zero(max_mk_used)) return false;
      }
    }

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

    // 2) Fast path: 4-core M-tiled causal FA (`qwen36_pf_fa_causal`, mask_size=128, zero mask transfer)
    if (causal_st >= 0) {
      const auto* cnet = pf_fa_causal_net;
      const auto& cst = cnet->stages[causal_st];
      bm_tensor_t cins[3] = {
          make_t(view_mem(pf_q_buf, 0, size_t(L) * kQDim * 2u), cnet->input_dtypes[0], cst.input_shapes[0]),
          make_t(view_mem(hk_buf[s], 0, size_t(total_kv) * kKvRowBytes), cnet->input_dtypes[1], cst.input_shapes[1]),
          make_t(view_mem(hv_buf[s], 0, size_t(total_kv) * kKvRowBytes), cnet->input_dtypes[2], cst.input_shapes[2]),
      };
      bm_tensor_t cout0 = make_t(view_mem(pf_fa_out_buf, 0, size_t(L) * kQDim * 2u),
                                 cnet->output_dtypes[0], cst.output_shapes[0]);
      if (!launch(cnet, cins, &cout0)) return false;
    } else {
      // Fallback: tiled explicit-mask static causal FAttention over contiguous hk_buf[s][0..mk)
      const auto* fa_net = pf_fa_net;
      const bool mask_is_f32 = (fa_net->input_dtypes[3] == BM_FLOAT32);
      const size_t mask_elem = mask_is_f32 ? 4u : 2u;
      const uint16_t bf_neg = f32_to_bf16(-10000.0f);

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

  template <typename ImgRowFn>
  bool prefill_chunk(const int32_t* token_ids, int total_count, int tok_off,
                     const int32_t* pos3_opt, ImgRowFn&& img_row_for,
                     int valid_L, int pad_L,
                     bool compute_logits, int* out_next, float* out_logits) {
    const int pos = length;
    const int pf_st = pick_pf_len_stage(pad_L);
    if (pf_st < 0) return false;

    const int total_after = pos + valid_L;
    int need_kv = total_after;
    const int next_dec_st = pick_decode_stage(0, total_after + 1);
    if (next_dec_st >= 0) need_kv = std::max(need_kv, stage_wins[0][size_t(next_dec_st)]);
    if (pf_fa_net && !pf_fa_configs.empty()) {
      const int buf_limit = std::max(pad_L, pf_max_len);
      const int fst = pick_pf_fa_slice(valid_L, buf_limit, total_after);
      if (fst >= 0) need_kv = std::max(need_kv, pf_fa_configs[size_t(fst)].second);
    }
    if (!ensure_kv_capacity_and_zero(need_kv)) return false;

    uint16_t* x_dst = static_cast<uint16_t*>(pf_x_vaddr[0]);
    uint16_t* cos_dst = static_cast<uint16_t*>(pf_cos_vaddr);
    uint16_t* sin_dst = static_cast<uint16_t*>(pf_sin_vaddr);

    int32_t next_max_pos = max_pos;
    for (int i = 0; i < valid_L; ++i) {
      const int gi = tok_off + i;
      const uint16_t* img_row = img_row_for(gi);
      uint16_t* row = x_dst + size_t(i) * kHidden;
      if (img_row) {
        std::memcpy(row, img_row, kHidden * 2u);
      } else {
        embed.lookup_bf16(token_ids[gi], row);
      }
      if (pos3_opt) {
        const int32_t pt = pos3_opt[0 * total_count + gi];
        const int32_t ph = pos3_opt[1 * total_count + gi];
        const int32_t pw = pos3_opt[2 * total_count + gi];
        mrope.compute_3d_bf16(pt, ph, pw, cos_dst + size_t(i) * kRopeDim, sin_dst + size_t(i) * kRopeDim);
        next_max_pos = std::max(next_max_pos, std::max(pt, std::max(ph, pw)));
      } else {
        const int32_t p = ++next_max_pos;
        mrope.compute_1d_bf16(p, cos_dst + size_t(i) * kRopeDim, sin_dst + size_t(i) * kRopeDim);
      }
    }
    if (pad_L > valid_L) {
      std::memset(x_dst + size_t(valid_L) * kHidden, 0, size_t(pad_L - valid_L) * kHidden * 2u);
      for (int i = valid_L; i < pad_L; ++i) {
        mrope.compute_1d_bf16(0, cos_dst + size_t(i) * kRopeDim, sin_dst + size_t(i) * kRopeDim);
      }
    }
    cpu_dsb_sy();

    const int cb_in = conv_bank;
    const int cb_out = 1 - cb_in;
    int cur = 0;
    const size_t x_bytes = size_t(pad_L) * kHidden * 2u;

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
    if (!dump_hidden_dir.empty()) ++dump_step_idx;

    if (compute_logits) {
      return read_logits_and_argmax(out_next, out_logits);
    }
    return true;
  }

  // --- Public Append (Prefill + Decode dispatcher) ---
  bool append(const int32_t* token_ids, int count,
              const int32_t* pos3_opt,
              int num_images, const int32_t* img_offsets,
              const int32_t* img_counts, const uint16_t* img_embeds_bf16,
              int* out_next, float* out_logits) {
    if (hw_fault || failed) {
      set_err("Engine latched in hardware fault state; reload required");
      return false;
    }
    if (!token_ids || count <= 0 || count > capacity - length || num_images < 0 || num_images > count ||
        (num_images > 0 && (!img_offsets || !img_counts || !img_embeds_bf16))) {
      set_err("Invalid append arguments or context capacity exceeded");
      return false;
    }
    for (int i = 0; i < count; ++i) {
      if (token_ids[i] < 0 || token_ids[i] >= vocab_size) {
        set_err("Token id out of range");
        return false;
      }
    }

    // Ultra-fast single-token pure text Decode fast path
    if (count == 1 && num_images == 0 && pos3_opt == nullptr) {
      return decode_one(token_ids[0], nullptr, nullptr, /*compute_logits=*/true, out_next, out_logits);
    }

    struct ImgSpan {
      int start, end;
      const uint16_t* base;
    };
    std::vector<ImgSpan> spans;
    spans.reserve(size_t(std::max(0, num_images)));
    size_t img_cursor = 0;
    for (int i = 0; i < num_images; ++i) {
      const int off = img_offsets[i];
      const int cnt = img_counts[i];
      if (off < 0 || cnt < 0 || cnt > count - off) {
        set_err("Image span out of token bounds");
        return false;
      }
      spans.push_back(ImgSpan{off, off + cnt, img_embeds_bf16 + img_cursor * kHidden});
      img_cursor += size_t(cnt);
    }
    auto img_row_for = [&](int tok_idx) -> const uint16_t* {
      for (const auto& sp : spans) {
        if (tok_idx >= sp.start && tok_idx < sp.end) {
          return sp.base + size_t(tok_idx - sp.start) * kHidden;
        }
      }
      return nullptr;
    };

    // Pre-grow KV once for the entire prompt + next decode window + pf_fa mk (eliminates mid-prefill d2d reallocs)
    {
      const int final_after = length + count;
      int need_kv = final_after;
      const int dec_st = pick_decode_stage(0, final_after + 1);
      if (dec_st >= 0) need_kv = std::max(need_kv, stage_wins[0][size_t(dec_st)]);
      if (has_batched_pf && pf_fa_net && !pf_fa_configs.empty()) {
        const int fst = pick_pf_fa_slice(std::min(count, pf_max_len), pf_max_len, final_after);
        if (fst >= 0) need_kv = std::max(need_kv, pf_fa_configs[size_t(fst)].second);
      }
      if (!ensure_kv_capacity_and_zero(need_kv)) return false;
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
      return decode_one(token_ids[0], p3_ptr, img_row_for(0), /*compute_logits=*/true, out_next, out_logits);
    }

    int off = 0;
    if (has_batched_pf && count >= pf_lens.front()) {
      auto plan = plan_pf_chunks(count, length);
      int planned_total = 0;
      for (const auto& ch : plan) planned_total += ch.valid_L;
      const int rem = count - planned_total;
      for (size_t ci = 0; ci < plan.size(); ++ci) {
        const auto& ch = plan[ci];
        const bool is_last_overall = (ci + 1 == plan.size() && rem == 0);
        if (!prefill_chunk(token_ids, count, off, pos3_opt, img_row_for,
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
      const bool is_last = (off + 1 == count);
      if (!decode_one(token_ids[off], p3_ptr, img_row_for(off), is_last, out_next, out_logits)) return false;
      ++off;
    }
    return true;
  }

  // --- Static Multi-Bucket / Legacy Dynamic 4-Core BF16 Qwen3.5 ViT Forward ---
  bool run_vit(int num_patches, const float* pixels, const int32_t* pos_ids,
               const int32_t* pos_idx, const float* pos_weight, uint16_t* out_bf16) {
    if (hw_fault || failed || !vit_net || !pixels || !pos_ids || !pos_idx || !pos_weight || !out_bf16) {
      set_err((hw_fault || failed) ? "Engine latched in hardware fault state; reload required"
                                   : "Invalid vit arguments or vit network unavailable");
      return false;
    }
    if (num_patches <= 0 || num_patches > vit_max_patches || (num_patches % 4) != 0) {
      set_err("Invalid vit num_patches: " + std::to_string(num_patches));
      return false;
    }
    const auto pre_mbox = cv84x6_vit::read_mbox_health();
    if (pre_mbox.available && (pre_mbox.degraded || pre_mbox.crashed_core_mask != 0)) {
      set_err(cv84x6_vit::format_mbox_fault("pre-launch", pre_mbox, pre_mbox));
      hw_fault = true;
      failed = true;
      return false;
    }

    const int merged = num_patches / 4;
    if (vit_spec.is_static) {
      int bucket_n = 0;
      const int stage_idx = vit_spec.select_stage(num_patches, &bucket_n);
      if (stage_idx < 0 || bucket_n <= 0) {
        set_err("No static vit bucket fits num_patches=" + std::to_string(num_patches));
        return false;
      }
      cv84x6_vit::StaticVitPackedHost packed{};
      if (!cv84x6_vit::pack_static_vit_inputs(vit_spec, bucket_n, num_patches,
                                              pixels, pos_ids, pos_idx, pos_weight, &packed)) {
        set_err("Failed to pack static vit inputs");
        return false;
      }
      const size_t pid_b = packed.pid.size() * sizeof(int32_t);
      const size_t pidx_b = packed.pidx.size() * sizeof(int32_t);
      const size_t bucket_out_elems = size_t(bucket_n / 4) * size_t(vit_spec.out_hidden);
      const size_t out_elem_b = cv84x6_vit::vit_dtype_bytes(vit_spec.out_dtype);
      const size_t bucket_out_b = bucket_out_elems * out_elem_b;
      const size_t valid_out_elems = size_t(merged) * size_t(vit_spec.out_hidden);
      const size_t valid_out_b = valid_out_elems * out_elem_b;

      const bool sentinel_ok = (vit_spec.out_dtype != BM_BFLOAT16) ||
                               cv84x6_vit::write_vit_out_sentinel(dev, vit_out, valid_out_elems);
      if (bm_memcpy_s2d_partial(dev, vit_in_px, packed.px_bytes.data(),
                                static_cast<unsigned int>(packed.px_bytes.size())) != BM_SUCCESS ||
          bm_memcpy_s2d_partial(dev, vit_in_pid, packed.pid.data(),
                                static_cast<unsigned int>(pid_b)) != BM_SUCCESS ||
          bm_memcpy_s2d_partial(dev, vit_in_pidx, packed.pidx.data(),
                                static_cast<unsigned int>(pidx_b)) != BM_SUCCESS ||
          bm_memcpy_s2d_partial(dev, vit_in_pw, packed.pw_bytes.data(),
                                static_cast<unsigned int>(packed.pw_bytes.size())) != BM_SUCCESS ||
          bm_memcpy_s2d_partial(dev, vit_in_mask, packed.mask_bytes.data(),
                                static_cast<unsigned int>(packed.mask_bytes.size())) != BM_SUCCESS ||
          !sentinel_ok) {
        set_err("static vit s2d copy failed");
        return false;
      }

      bm_tensor_t ins[5]{};
      bm_tensor_t out0{};
      cv84x6_vit::bind_static_vit_tensors(
          vit_net, stage_idx,
          vit_in_px, packed.px_bytes.size(),
          vit_in_pid, pid_b,
          vit_in_pidx, pidx_b,
          vit_in_pw, packed.pw_bytes.size(),
          vit_in_mask, packed.mask_bytes.size(),
          vit_out, bucket_out_b,
          ins, &out0);

      if (!sync_dev()) return false;
      if (!bmrt_launch_tensor_ex(rt, vit_net->name, ins, 5, &out0, 1, true, false)) {
        set_err("bmrt_launch_tensor_ex failed for static vit");
        hw_fault = true;
        failed = true;
        return false;
      }
      if (!sync_dev()) return false;

      const auto post_mbox = cv84x6_vit::read_mbox_health();
      if (post_mbox.available &&
          (post_mbox.degraded || post_mbox.crashed_core_mask != 0 || post_mbox.fails > pre_mbox.fails)) {
        set_err(cv84x6_vit::format_mbox_fault("post-launch", pre_mbox, post_mbox));
        hw_fault = true;
        failed = true;
        return false;
      }

      std::vector<uint8_t> raw_out(valid_out_b);
      if (bm_memcpy_d2s_partial(dev, raw_out.data(), vit_out,
                                static_cast<unsigned int>(valid_out_b)) != BM_SUCCESS) {
        set_err("static vit d2s copy failed");
        hw_fault = true;
        failed = true;
        return false;
      }
      if (vit_spec.out_dtype == BM_BFLOAT16 &&
          cv84x6_vit::is_vit_out_sentinel_untouched(
              reinterpret_cast<const uint16_t*>(raw_out.data()), valid_out_elems)) {
        set_err("static vit output sentinel untouched");
        hw_fault = true;
        failed = true;
        return false;
      }
      if (!cv84x6_vit::crop_static_vit_output(vit_spec, num_patches, raw_out.data(), out_bf16)) {
        set_err("static vit output crop failed");
        return false;
      }
      return true;
    }

    // Legacy 4-input dynamic ViT fallback (guarded by 4-layer cv84x6_vit_guard.h).
    // Guard Bmruntime::launch_ir()'s transient output_shape_mem alloc against C906 map_to_kaddr() >= 0x1800000000.
    uint64_t probe_addr = 0;
    if (!cv84x6_vit::probe_c906_mapped_ddr_headroom(dev, &probe_addr)) {
      char buf[192];
      std::snprintf(buf, sizeof(buf),
                    "vit refused: ION headroom probe 0x%llx crosses C906 map_to_kaddr() ceiling 0x1800000000",
                    static_cast<unsigned long long>(probe_addr));
      set_err(buf);
      return false;
    }
    const size_t px_b = size_t(num_patches) * size_t(vit_patch_dim) * sizeof(float);
    const size_t pid_b = size_t(num_patches) * 2u * sizeof(int32_t);
    const size_t pidx_b = size_t(num_patches) * 4u * sizeof(int32_t);
    const size_t pw_b = size_t(num_patches) * 4u * sizeof(float);
    const size_t out_b = size_t(merged) * size_t(kHidden) * sizeof(uint16_t);

    // Stage caller buffers in C++ heap memory (CV84X6 bmlib s2d/d2s rejects some Python/ctypes pages).
    std::vector<float> st_px(size_t(num_patches) * size_t(vit_patch_dim));
    std::vector<int32_t> st_pid(size_t(num_patches) * 2u);
    std::vector<int32_t> st_pidx(size_t(num_patches) * 4u);
    std::vector<float> st_pw(size_t(num_patches) * 4u);
    std::memcpy(st_px.data(), pixels, px_b);
    std::memcpy(st_pid.data(), pos_ids, pid_b);
    std::memcpy(st_pidx.data(), pos_idx, pidx_b);
    std::memcpy(st_pw.data(), pos_weight, pw_b);

    if (bm_memcpy_s2d_partial(dev, vit_in_px, st_px.data(), static_cast<unsigned int>(px_b)) != BM_SUCCESS ||
        bm_memcpy_s2d_partial(dev, vit_in_pid, st_pid.data(), static_cast<unsigned int>(pid_b)) != BM_SUCCESS ||
        bm_memcpy_s2d_partial(dev, vit_in_pidx, st_pidx.data(), static_cast<unsigned int>(pidx_b)) != BM_SUCCESS ||
        bm_memcpy_s2d_partial(dev, vit_in_pw, st_pw.data(), static_cast<unsigned int>(pw_b)) != BM_SUCCESS ||
        !cv84x6_vit::write_vit_out_sentinel(dev, vit_out, size_t(merged) * size_t(kHidden))) {
      set_err("vit s2d copy failed");
      return false;
    }

    bm_tensor_t ins[4]{};
    auto set_in = [](bm_tensor_t& t, bm_data_type_t dt, bm_device_mem_t m, std::initializer_list<int> dims) {
      t.dtype = dt;
      t.st_mode = BM_STORE_1N;
      t.device_mem = m;
      t.shape.num_dims = static_cast<int>(dims.size());
      int i = 0;
      for (int d : dims) t.shape.dims[i++] = d;
    };
    set_in(ins[0], vit_net->input_dtypes[0], vit_in_px, {num_patches, vit_patch_dim});
    set_in(ins[1], vit_net->input_dtypes[1], vit_in_pid, {num_patches, 2});
    set_in(ins[2], vit_net->input_dtypes[2], vit_in_pidx, {num_patches, 4});
    set_in(ins[3], vit_net->input_dtypes[3], vit_in_pw, {num_patches, 4, 1});

    bm_tensor_t out0{};
    out0.dtype = vit_net->output_dtypes[0];
    out0.st_mode = BM_STORE_1N;
    out0.device_mem = vit_out;
    out0.shape = vit_net->stages[0].output_shapes[0];

    if (!sync_dev()) return false;
    if (!bmrt_launch_tensor_ex(rt, vit_net->name, ins, 4, &out0, 1, true, false)) {
      set_err("bmrt_launch_tensor_ex failed for vit");
      hw_fault = true;
      failed = true;
      return false;
    }
    if (!sync_dev()) return false;
    const auto post_mbox = cv84x6_vit::read_mbox_health();
    if (post_mbox.available &&
        (post_mbox.degraded || post_mbox.crashed_core_mask != 0 || post_mbox.fails > pre_mbox.fails)) {
      set_err(cv84x6_vit::format_mbox_fault("post-launch", pre_mbox, post_mbox));
      hw_fault = true;
      failed = true;
      return false;
    }
    if (!cv84x6_vit::is_vit_out_shape_valid(out0.shape, vit_max_patches / 4, kHidden)) {
      set_err("vit returned invalid output shape (possible silent dynamic launch timeout)");
      hw_fault = true;
      failed = true;
      return false;
    }
    std::vector<uint16_t> st_out(size_t(merged) * size_t(kHidden));
    if (bm_memcpy_d2s_partial(dev, st_out.data(), vit_out, static_cast<unsigned int>(out_b)) != BM_SUCCESS) {
      set_err("vit d2s copy failed");
      hw_fault = true;
      failed = true;
      return false;
    }
    if (cv84x6_vit::is_vit_out_sentinel_untouched(st_out.data(), st_out.size())) {
      set_err("vit output sentinel untouched; sg_api_dynamic_fullnet silently timed out or crashed");
      hw_fault = true;
      failed = true;
      return false;
    }
    std::memcpy(out_bf16, st_out.data(), out_b);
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

    const int prev_len = length;
    int need_kv = std::max(hdr.length, initial_kv_cap());
    const int dec_st = pick_decode_stage(0, hdr.length + 1);
    if (dec_st >= 0) need_kv = std::max(need_kv, stage_wins[0][size_t(dec_st)]);
    length = 0;
    if (!ensure_kv_capacity_and_zero(need_kv)) return false;
    // Also zero any stale rows left over when restoring a shorter snapshot into a longer slot
    const int stale_end = std::min(kv_cap, std::max(prev_len, need_kv));
    if (stale_end > hdr.length) {
      if (!zero_kv_range(hk_buf, hv_buf, hdr.length, stale_end)) return false;
      kv_zeroed_end = std::max(kv_zeroed_end, stale_end);
    }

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

const char* cv_q36m_last_error(void) { return g_last_err.c_str(); }

void* cv_q36m_open(const char* bmodel_path, int dev_id, int eos_id, int capacity) {
  g_last_err.clear();
  if (!bmodel_path || !bmodel_path[0]) {
    set_err("Empty bmodel_path");
    return nullptr;
  }
  if (capacity < 64 || capacity > kMaxCapacity) {
    set_err("Invalid capacity: " + std::to_string(capacity));
    return nullptr;
  }

  std::unique_ptr<Qwen36MoeEngine> e(new (std::nothrow) Qwen36MoeEngine);
  if (!e) return nullptr;
  e->eos_id = eos_id;
  e->capacity = capacity;
  e->mrope.init(kRopeDim, 10000000.0, {11, 11, 10});
  if (const char* d = std::getenv("CV_Q36M_DUMP_HIDDEN_DIR")) {
    if (d[0]) e->dump_hidden_dir = d;
  }

  if (bm_dev_request(&e->dev, dev_id) != BM_SUCCESS) {
    set_err("bm_dev_request failed");
    return nullptr;
  }
  e->rt = bmrt_create(e->dev);
  if (!e->rt) {
    set_err("bmrt_create failed");
    return nullptr;
  }
  bmrt_set_flags(e->rt, BM_RUNTIME_SHARE_MEM);
  if (!bmrt_load_bmodel(e->rt, bmodel_path)) {
    set_err(std::string("bmrt_load_bmodel failed: ") + bmodel_path);
    return nullptr;
  }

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
    if (!n) set_err("Missing required network: " + name);
    return n;
  };
  auto opt_net = [&](const std::string& name) -> const bm_net_info_t* {
    return net_names.count(name) ? bmrt_get_network_info(e->rt, name.c_str()) : nullptr;
  };

  const auto emb_path = cv84x6::table_path(dir_of_path(bmodel_path));
  if (!e->embed.load(emb_path, e->dev, kDefaultVocab, kHidden, std::getenv("CV_Q36M_EMBED_MEM"), true, 4)) {
    set_err("Cannot load embedding table: " + emb_path);
    return nullptr;
  }
  e->vocab_size = e->embed.vocab_size();

  // 2) Required Decode shifted networks + LM head
  e->shift_head_net = req_net("qwen36_shift_head");
  e->shift_tail_net = req_net("qwen36_shift_tail");
  e->lm_head_net = req_net("qwen36_lm_head");
  if (!e->shift_head_net || e->shift_head_net->stage_num < 1 ||
      !e->shift_tail_net || e->shift_tail_net->stage_num < 1 ||
      !e->lm_head_net || e->lm_head_net->stage_num < 1) {
    return nullptr;
  }
  e->splitk_decode = (e->shift_tail_net->input_num == 8);
  if (!cv84x6::valid_lm_head(e->lm_head_net, 1, kHidden, 0, true)) return nullptr;
  e->lm_chunk = e->lm_head_net->stages[0].output_shapes[0].dims[1];
  if (e->lm_chunk > kLmChunk || e->vocab_size > kLmChunks * e->lm_chunk) return nullptr;
  e->use_lm_argmax = (e->lm_head_net->output_num >= kLmChunks + 2);

  for (int s = 0; s < kNumStages - 1; ++s) {
    e->shift_stage_net[s] = req_net("qwen36_shift_stage_" + std::to_string(s));
    if (!e->shift_stage_net[s] || e->shift_stage_net[s]->stage_num < 1) return nullptr;
    if (e->splitk_decode && e->shift_stage_net[s]->input_num != 14) {
      set_err("Expected 14 inputs for Split-K shift_stage_" + std::to_string(s));
      return nullptr;
    }
    for (int st = 0; st < e->shift_stage_net[s]->stage_num; ++st) {
      e->stage_wins[s].push_back(e->shift_stage_net[s]->stages[st].input_shapes[2].dims[1]);
    }
    if (s == 0) e->max_stage_win = e->stage_wins[0].back();
  }
  for (int st = 0; st < e->shift_tail_net->stage_num; ++st) {
    e->stage_wins[kNumStages - 1].push_back(e->shift_tail_net->stages[st].input_shapes[2].dims[1]);
  }
  if (e->max_stage_win < 64) {
    set_err("Invalid max_stage_win");
    return nullptr;
  }

  // 3) Batched static 4-core Prefill networks
  e->pf_gdn_net = opt_net("qwen36_pf_gdn");
  e->pf_res_add_net = opt_net("qwen36_pf_res_add");
  e->pf_fa_causal_net = opt_net("qwen36_pf_fa_causal");
  e->pf_fa_net = opt_net("qwen36_pf_fa");
  e->pf_expert_mlp_net = opt_net("qwen36_pf_expert_mlp");
  e->pf_expert_mlp_2x_net = opt_net("qwen36_pf_expert_mlp_2x");
  e->pf_expert_mlp_4x_net = opt_net("qwen36_pf_expert_mlp_4x");
  e->pf_row_gather_net = opt_net("qwen36_pf_row_gather");

  bool pf_ok = (e->pf_gdn_net && e->pf_res_add_net && e->pf_fa_net && e->pf_expert_mlp_net);
  for (int lid = 0; pf_ok && lid < kNumLayers; ++lid) {
    e->pf_pre_net[lid] = opt_net("qwen36_pf_L" + std::to_string(lid) + "_pre");
    e->pf_mid_net[lid] = opt_net("qwen36_pf_L" + std::to_string(lid) + "_mid");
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
    if (e->pf_fa_causal_net) {
      for (int st = 0; st < e->pf_fa_causal_net->stage_num; ++st) {
        const int mq = e->pf_fa_causal_net->stages[st].input_shapes[0].dims[1];
        const int mk = e->pf_fa_causal_net->stages[st].input_shapes[1].dims[1];
        e->pf_fa_causal_map[{mq, mk}] = st;
      }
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
        set_err(net_name + " expert coeff count mismatch");
        return false;
      }
      for (size_t j = 0; j < need; ++j) {
        auto& d = e->layer_exp_coeff[lids[j]];
        d.gw = gw[j]; d.gs = gs[j]; d.uw = uw[j]; d.us = us[j]; d.dw = dw[j]; d.ds = ds[j];
      }
      return true;
    };
    if (!resolve_coeff_group("qwen36_shift_head", {0, 1, 2})) pf_ok = false;
    for (int s = 0; pf_ok && s < kNumStages - 1; ++s) {
      const int b = 4 * s + 3;
      if (!resolve_coeff_group("qwen36_shift_stage_" + std::to_string(s), {b, b + 1, b + 2, b + 3})) {
        pf_ok = false;
      }
    }
    if (pf_ok && !resolve_coeff_group("qwen36_shift_tail", {39})) pf_ok = false;
    e->has_batched_pf = pf_ok && e->exp_mlp_packed_scales;
  }

  // Optional static continuous-batching inventory.
  if (const auto* fa = opt_net("qwen36_cb_fa")) {
    if (!e->splitk_decode || !e->has_batched_pf || e->pf_max_len < 80 ||
        fa->input_num != 7 || fa->output_num != 1 ||
        fa->stage_num != static_cast<int>(e->stage_wins[0].size())) return nullptr;
    for (int i = 0; i < fa->stage_num; ++i) {
      if (fa->stages[i].input_shapes[1].dims[1] != e->stage_wins[0][i]) return nullptr;
    }
    e->cb_fa = fa;
    for (int batch : {2, 4}) {
      auto& nets = e->cb[batch == 2 ? 0 : 1];
      const std::string suffix = "_b" + std::to_string(batch);
      auto check = [&](const bm_net_info_t* n, int inputs, int outputs) {
        return n && n->input_num == inputs && n->output_num == outputs && n->stage_num == 1 &&
               n->stages[0].input_shapes[0].dims[1] == batch;
      };
      nets.lm = req_net("qwen36_lm_head" + suffix);
      if (!cv84x6::valid_lm_head(nets.lm, batch, kHidden, e->lm_chunk, false, true)) return nullptr;
      for (int lid = 0; lid < kNumLayers; ++lid) {
        const auto tag = (lid < 10 ? "0" : "") + std::to_string(lid) + suffix;
        if (lid % 4 == 3) {
          nets.pre[lid/4] = req_net("qwen36_cb_pre_" + tag);
          nets.layers[lid] = req_net("qwen36_cb_post_" + tag);
          if (!check(nets.pre[lid/4], 3, 2 + 2*batch) || !check(nets.layers[lid], 3, 2)) return nullptr;
        } else {
          nets.layers[lid] = req_net("qwen36_cb_gdn_" + tag);
          if (!check(nets.layers[lid], 1 + 2*batch, batch + 2)) return nullptr;
        }
      }
    }
  }

  // 4) Static multi-bucket / legacy dynamic 4-core BF16 Qwen3.5 ViT (`vit`)
  e->vit_net = opt_net("vit");
  if (e->vit_net) {
    e->vit_spec = cv84x6_vit::inspect_qwen35_vit(e->vit_net);
    e->vit_max_patches = e->vit_spec.max_patches;
    e->vit_patch_dim = e->vit_spec.patch_dim;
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
  ok &= e->alloc(&e->dec_cur_mask_zero_buf, kPageSize);
  ok &= e->alloc(&e->dec_cur_mask_neg_buf, kPageSize);
  if (ok) {
    uint16_t z_val = 0u;
    uint16_t neg_val = f32_to_bf16(-10000.0f);
    ok &= (bm_memcpy_s2d_partial(e->dev, e->dec_cur_mask_zero_buf, &z_val, 2u) == BM_SUCCESS);
    ok &= (bm_memcpy_s2d_partial(e->dev, e->dec_cur_mask_neg_buf, &neg_val, 2u) == BM_SUCCESS);
  }

  const size_t decode_rows = e->cb_fa ? 4 : 1;
  if (e->cb_fa) {
    ok &= e->alloc_mapped(&e->cb_mask, &e->cb_mask_ptr, 4u * e->max_stage_win, false);
    void* pad = nullptr;
    const size_t bytes = kRecElems * 2u + kConvDim * kConvK * 4u;
    ok &= e->alloc_mapped(&e->cb_pad, &pad, bytes, false);
    if (ok) std::memset(pad, 0, bytes);
  }
  for (int i = 0; i < kLmChunks; ++i) {
    ok &= e->alloc(&e->lm_out_buf[i], decode_rows * size_t(e->lm_chunk) * 2u);
  }
  ok &= e->alloc_mapped(&e->lm_am_val_dev, &e->lm_am_val_vaddr, decode_rows * kLmChunks * 4u, /*cached=*/true);
  ok &= e->alloc_mapped(&e->lm_am_idx_dev, &e->lm_am_idx_vaddr, decode_rows * kLmChunks * 4u, /*cached=*/true);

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
    if (e->cb_fa)
      ok &= e->alloc_mapped(&e->pf_fa_out_buf, &e->cb_att_ptr, maxL * kQDim * 2u, false);
    else
      ok &= e->alloc(&e->pf_fa_out_buf, maxL * kQDim * 2u);
    ok &= e->alloc(&e->pf_k_tmp_buf, maxL * kKvRowBytes);
    ok &= e->alloc(&e->pf_v_tmp_buf, maxL * kKvRowBytes);

    // GDN Schur-Apply static mask tables (dynamically reads C and bm_steps from BModel!)
    const bool gdn_is_f32 = (e->pf_gdn_net->input_dtypes[6] == BM_FLOAT32);
    const size_t gdn_elem = gdn_is_f32 ? 4u : 2u;
    auto upload_gdn_masks = [&](int C, int bm_steps, Qwen36MoeEngine::GdnMaskSet& dst) -> bool {
      const size_t mb = size_t(C) * size_t(C) * gdn_elem;
      const size_t bmb = size_t(bm_steps) * mb;
      dst.C = C;
      dst.bm_steps = bm_steps;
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
        std::vector<float> bm(size_t(bm_steps) * C * C, 0.0f);
        for (int s = 0; s < bm_steps; ++s)
          for (int r = 0; r < C; ++r)
            for (int c = 0; c < C; ++c)
              if (((r >> (s + 1)) == (c >> (s + 1))) && (((r >> s) & 1) == 1) && (((c >> s) & 1) == 0))
                bm[size_t((s * C + r) * C + c)] = 1.0f;
        loc &= (bm_memcpy_s2d_partial(e->dev, dst.block_masks, bm.data(), static_cast<unsigned int>(bmb)) == BM_SUCCESS);
      } else {
        const uint16_t one = f32_to_bf16(1.0f);
        std::vector<uint16_t> bm(size_t(bm_steps) * C * C, 0u);
        for (int s = 0; s < bm_steps; ++s)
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
      const int gSteps = e->pf_gdn_net->stages[st].input_shapes[8].dims[0];
      if (!e->pf_gdn_masks.count(gC)) {
        Qwen36MoeEngine::GdnMaskSet gms{};
        ok &= upload_gdn_masks(gC, gSteps, gms);
        if (ok) e->pf_gdn_masks.emplace(gC, gms);
      }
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
      ok &= (bm_memcpy_s2d_partial(e->dev, e->pf_q_buf, z_fa.data(),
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
      if (ok) std::memset(e->pf_exp_x_vaddr[bk], 0, bank_bytes);
    }
    if (ok) {
      cpu_dsb_sy();
      const char* rg_env = std::getenv("CV_Q36M_TPU_ROW_GATHER");
      if (rg_env && rg_env[0]) e->tpu_row_gather_mode = std::atoi(rg_env);
      const char* sync_env = std::getenv("CV_Q36M_MOE_SYNC_LAUNCH");
      e->moe_async_launch = !(sync_env && std::strcmp(sync_env, "1") == 0);
      if (e->moe_async_launch) e->moe_launcher.init();
    }
  }

  // 6) Qwen3.5 ViT buffers (zeroed on alloc so recycled 0x7FC0 ION never leaks into Gather)
  if (ok && e->vit_net && e->vit_max_patches > 0) {
    const size_t np = size_t(e->vit_max_patches);
    const size_t px_elem_b = e->vit_spec.is_static
                                 ? cv84x6_vit::vit_dtype_bytes(e->vit_spec.px_dtype)
                                 : sizeof(float);
    const size_t pw_elem_b = e->vit_spec.is_static
                                 ? cv84x6_vit::vit_dtype_bytes(e->vit_spec.pw_dtype)
                                 : sizeof(float);
    const size_t out_elem_b = e->vit_spec.is_static
                                  ? cv84x6_vit::vit_dtype_bytes(e->vit_spec.out_dtype)
                                  : sizeof(uint16_t);
    const size_t px_bytes = np * size_t(e->vit_patch_dim) * px_elem_b;
    const size_t pid_bytes = np * 2u * sizeof(int32_t);
    const size_t pidx_bytes = np * 4u * sizeof(int32_t);
    const size_t pw_bytes = np * 4u * pw_elem_b;
    const size_t out_bytes = (np / 4u) * size_t(kHidden) * out_elem_b;
    ok &= e->alloc(&e->vit_in_px, px_bytes);
    ok &= e->alloc(&e->vit_in_pid, pid_bytes);
    ok &= e->alloc(&e->vit_in_pidx, pidx_bytes);
    ok &= e->alloc(&e->vit_in_pw, pw_bytes);
    if (e->vit_spec.is_static) {
      const size_t mask_bytes = np * cv84x6_vit::vit_dtype_bytes(e->vit_spec.mask_dtype);
      ok &= e->alloc(&e->vit_in_mask, mask_bytes);
    }
    ok &= e->alloc(&e->vit_out, out_bytes);
    if (ok && !e->vit_spec.is_static &&
        (!cv84x6_vit::addr_in_c906_mapped_ddr(e->vit_in_px.u.device.device_addr, e->vit_in_px.size) ||
         !cv84x6_vit::addr_in_c906_mapped_ddr(e->vit_in_pid.u.device.device_addr, e->vit_in_pid.size) ||
         !cv84x6_vit::addr_in_c906_mapped_ddr(e->vit_in_pidx.u.device.device_addr, e->vit_in_pidx.size) ||
         !cv84x6_vit::addr_in_c906_mapped_ddr(e->vit_in_pw.u.device.device_addr, e->vit_in_pw.size) ||
         !cv84x6_vit::addr_in_c906_mapped_ddr(e->vit_out.u.device.device_addr, e->vit_out.size))) {
      set_err("ViT ION allocation crossed C906 map_to_kaddr() 0x1800000000 ceiling");
      ok = false;
    }
    if (ok) {
      uint8_t zero = 0;
      ok &= (bm_memset_device_ext(e->dev, &zero, 1, e->vit_in_px) == BM_SUCCESS);
      ok &= (bm_memset_device_ext(e->dev, &zero, 1, e->vit_in_pid) == BM_SUCCESS);
      ok &= (bm_memset_device_ext(e->dev, &zero, 1, e->vit_in_pidx) == BM_SUCCESS);
      ok &= (bm_memset_device_ext(e->dev, &zero, 1, e->vit_in_pw) == BM_SUCCESS);
      if (e->vit_spec.is_static) {
        ok &= (bm_memset_device_ext(e->dev, &zero, 1, e->vit_in_mask) == BM_SUCCESS);
      }
      ok &= (bm_memset_device_ext(e->dev, &zero, 1, e->vit_out) == BM_SUCCESS);
      ok &= e->sync_dev();
    }
  }

  if (!ok) return nullptr;

  e->pool.init();
  if (!e->init_packed_expert_scales()) return nullptr;

  // Allocate permanent default SessionSlot 0 and activate it
  {
    std::unique_ptr<Qwen36MoeEngine::SessionSlot> slot0(new (std::nothrow) Qwen36MoeEngine::SessionSlot);
    if (!slot0 || !e->alloc_slot(*slot0)) return nullptr;
    e->slots.emplace(0, std::move(slot0));
    e->swap_slot_with_active(*e->slots[0]);
    e->active_slot_id = 0;
  }
  if (!e->reset()) return nullptr;

  // Warm up TPU decode kernels once at load time (skipping dump_hidden during warmup)
  {
    std::string saved_dump = std::move(e->dump_hidden_dir);
    e->dump_hidden_dir.clear();
    int dummy_tok = 0;
    const int warm_tok = (e->eos_id >= 0 && e->eos_id < e->vocab_size) ? e->eos_id : 0;
    const bool warm_ok =
        e->decode_one(warm_tok, nullptr, nullptr, /*compute_logits=*/true, &dummy_tok, nullptr) && e->reset();
    e->dump_hidden_dir = std::move(saved_dump);
    if (!warm_ok) return nullptr;
  }
  return e.release();
}

void cv_q36m_close(void* handle) { delete static_cast<Qwen36MoeEngine*>(handle); }

int cv_q36m_net_count(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? bmrt_get_network_number(e->rt) : 0;
}

const char* cv_q36m_net_name(void* handle, int index) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? bmrt_get_network_name(e->rt, index) : nullptr;
}

int cv_q36m_hidden_size(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? kHidden : 0;
}

int cv_q36m_vocab_size(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? e->vocab_size : 0;
}

int cv_q36m_capacity(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? e->capacity : 0;
}

int cv_q36m_has_vision(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return (e && e->vit_net && e->vit_max_patches > 0) ? 1 : 0;
}

int cv_q36m_vit_max_patches(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? e->vit_max_patches : 0;
}

bool cv_q36m_reset(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e && e->reset();
}

int cv_q36m_length(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? e->length : 0;
}

int cv_q36m_max_pos(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? e->max_pos : -1;
}

bool cv_q36m_vit(void* handle, int num_patches,
                 const float* pixels, const int32_t* pos_ids,
                 const int32_t* pos_idx, const float* pos_weight,
                 uint16_t* out_bf16) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e && e->run_vit(num_patches, pixels, pos_ids, pos_idx, pos_weight, out_bf16);
}

bool cv_q36m_append(void* handle,
                    const int32_t* token_ids, int count,
                    const int32_t* pos3_opt,
                    int num_images, const int32_t* img_offsets,
                    const int32_t* img_counts, const uint16_t* img_embeds_bf16,
                    int* out_next_token, float* out_logits_opt) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e && e->append(token_ids, count, pos3_opt, num_images, img_offsets, img_counts,
                        img_embeds_bf16, out_next_token, out_logits_opt);
}

size_t cv_q36m_snapshot_size(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? e->snapshot_bytes() : 0u;
}

bool cv_q36m_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e && e->save_snapshot(dst, max_bytes, out_bytes);
}

bool cv_q36m_snapshot_restore(void* handle, const uint8_t* src, size_t bytes) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e && e->restore_snapshot(src, bytes);
}

int cv_q36m_session_create(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? e->create_session() : -1;
}

bool cv_q36m_session_destroy(void* handle, int slot_id) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e && e->destroy_session(slot_id);
}

bool cv_q36m_session_select(void* handle, int slot_id) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e && e->select_session(slot_id);
}

bool cv_q36m_supports_batch(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e && e->cb_fa;
}

bool cv_q36m_step_batch(void* handle, const int32_t* slots, const int32_t* tokens,
                        int count, int32_t* result) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e && e->step_batch(slots, tokens, count, result);
}

size_t cv_q36m_session_state_bytes(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? e->slot_base_ion_bytes() : 0u;
}

size_t cv_q36m_kv_bytes_per_token(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? e->kv_bytes_per_token() : 0u;
}

size_t cv_q36m_linear_state_bytes(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? e->linear_state_bytes() : 0u;
}

}  // extern "C"
