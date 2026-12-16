// Zero-copy pipelined static fused MiniCPM-V-4.7-35B-A3B engine:
// - Single-burst 12-launch shifted Decode (shift_head + shift_stage_0..8 + shift_tail + lm_head)
//   with zero mid-token bm_thread_sync and direct 128K lazy ION KV cache + sliding zeroing (NaN-proof).
// - Zero-copy batched static Prefill: 1D DP pad single-chunk (L in 4..2048), 3D Schur-Apply
//   GDN (L in 4..1024), tiled static Causal FA up to 128K, 18-IO 4x/2x/1x packed-scale A16MatMul MoE
//   with async double-buffered CPU/TPU wave overlap + TPU row gather, and weight-free residual add.
// - Static BF16 multi-bucket ViT (`minicpmv47_vit_16x` / `minicpmv47_vit_4x`, N <= 1280).
// - CPU BF16/W8 token embedding + Canvas 3D M-RoPE (`mrope_section=[11,11,10]`).
// - O10 multi-slot zero-copy ION sessions + Host-RAM prefix-cache snapshot/restore.

#include "cv84x6_device.h"
#include "cv84x6_embed_table.h"
#include "cv84x6_experts.h"
#include "cv84x6_expert_routing.h"
#include "cv84x6_prefill.h"
#include "cv84x6_shifted_sessions.h"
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

using cv84x6::q4cpu::bf16_to_f32;
using cv84x6::q4cpu::cpu_dsb_sy;
using cv84x6::q4cpu::f32_to_bf16;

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
constexpr int kPaddedVocab = 248320;
constexpr int kNumExperts = 256;
constexpr int kTopK = 8;
constexpr int kPatchSize = 14;
constexpr int kMaxCapacity = 262144;
constexpr size_t kPageSize = 4096u;

constexpr uint32_t kSnapMagic = 0x3734434Du;  // "MC47"
constexpr uint32_t kSnapVersion = 1u;

inline constexpr size_t align_4k(size_t n) {
  return (n == 0) ? kPageSize : ((n + kPageSize - 1u) & ~(kPageSize - 1u));
}

inline double now_us() {
  using clk = std::chrono::steady_clock;
  return std::chrono::duration<double, std::micro>(clk::now().time_since_epoch()).count();
}

using cv84x6::shifted::view_mem;

using cv84x6::make_t;

inline std::string dir_of_path(const char* path) {
  std::string s(path ? path : "");
  size_t pos = s.find_last_of('/');
  return (pos == std::string::npos) ? std::string(".") : s.substr(0, pos);
}

using cv84x6::read_ion_npu_free_bytes;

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

struct MiniCPMV47Engine : cv84x6::ShiftedExperts<kNumLayers, kTopK>,
                          cv84x6::shifted::Sessions<MiniCPMV47Engine> {
  static constexpr cv84x6::shifted::Geometry geometry{
      kSnapMagic, kSnapVersion, kNumStages, kLinearPerStage,
      kConvDim * kConvK * 2u, kRecElems * 2u, kKvRowBytes};
  auto& recurrent_memory() { return rec_stage_buf; }
  auto& recurrent_mapping() { return rec_stage_vaddr; }
  bool unpack_snapshot() const { return true; }
  void discard_packed_pages() {}
  static void kv_error(const std::string&) {}
  void invalidate_masks() {
    dec_mask_cached_win = 0;
    dec_mask_cached_pos = -1;
    fa_mask_c_pos = -1;
  }

  int eos_id = 248044;
  int capacity = 131072;
  bool failed = false;
  bool hw_fault = false;
  bool profile = false;

  // Network descriptors
  const bm_net_info_t* shift_head_net = nullptr;
  const bm_net_info_t* shift_stage_net[kNumStages - 1]{};
  const bm_net_info_t* shift_tail_net = nullptr;

  const bm_net_info_t* pf_pre_net[kNumLayers]{};
  const bm_net_info_t* pf_mid_net[kNumLayers]{};
  const bm_net_info_t* pf_gdn_net = nullptr;
  const bm_net_info_t* pf_res_add_net = nullptr;
  const bm_net_info_t* pf_fa_net = nullptr;
  const bm_net_info_t* pf_fa_causal_net = nullptr;
  const bm_net_info_t* pf_expert_mlp_net = nullptr;
  const bm_net_info_t* pf_expert_mlp_2x_net = nullptr;
  const bm_net_info_t* pf_expert_mlp_4x_net = nullptr;

  const bm_net_info_t* vit_16x_net = nullptr;
  const bm_net_info_t* vit_4x_net = nullptr;

  // Discovered stage tables
  std::vector<int> stage_wins[kNumStages];
  int max_stage_win = 0;
  std::vector<int> pf_lens;
  int pf_max_len = 0;
  std::vector<int> pf_gdn_lens;
  std::vector<std::pair<int, int>> pf_fa_configs;  // (mq, mk)
  std::vector<cv84x6::mc47::PrefillFaStage> pf_fa_stages;
  std::map<std::pair<int, int>, int> pf_fa_causal_map;  // (mq, mk) -> stage_idx
  int pf_fa_max_mq = 0;
  int pf_fa_max_mk = 0;
  std::vector<int> pf_exp_lens;
  int pf_exp_max_len = 0;
  std::vector<int> pf_exp_2x_lens;
  std::vector<int> pf_exp_4x_lens;
  cv84x6::mc47::ExpertStages pf_exp_stages{};
  cv84x6::experts::StageIndex expert_index;
  std::vector<int> pf_row_gather_lens;
  bool exp_mlp_direct_coeff = false;
  bool has_batched_pf = false;

  std::vector<std::pair<int, int>> vit_16x_buckets;  // (patches, stage_idx), sorted asc
  std::vector<std::pair<int, int>> vit_4x_buckets;   // (patches, stage_idx), sorted asc
  int vit_max_patches = 0;

  cv84x6::EmbedTable embed;
  CanvasMRopeCpu mrope{};

  // Expert coeff_mem addresses (resolved once at open from shift_head/stage/tail)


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
  cv84x6::mc47::PrefillMask pf_fa_mask_state[4]{};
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
  GdnMaskSet pf_gdn_c4{}, pf_gdn_c16{}, pf_gdn_c32{}, pf_gdn_c64{};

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
  bm_device_mem_t rec_stage_buf[kNumStages]{};
  void* rec_stage_vaddr[kNumStages]{};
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
    bm_device_mem_t rec_stage_buf[kNumStages]{};
    void* rec_stage_vaddr[kNumStages]{};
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
      bmrt_destroy(rt);
      rt = nullptr;
    }
    dev = nullptr;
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

  bool launch(const bm_net_info_t* net, const bm_tensor_t* ins, bm_tensor_t* outs) {
    if (hw_fault || failed) return false;
    bool ok = plan_.launch(rt, net->name, ins, net->input_num, outs, net->output_num, true, true);
    if (!ok) {
      hw_fault = true;
      failed = true;
    }
    return ok;
  }

  bool sync_dev() {
    if (hw_fault || failed) return false;
    if (plan_.sync(dev) != BM_SUCCESS) {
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
    const size_t one_rec = size_t(kRecElems) * 2u;
    for (int s = 0; s < kNumStages; ++s) {
      ok &= alloc_mapped_raw(sl.slot_mapped, &sl.rec_stage_buf[s], &sl.rec_stage_vaddr[s],
                             size_t(kLinearPerStage) * one_rec, /*cached=*/true);
      for (int j = 0; j < kLinearPerStage; ++j) {
        const int idx = s * kLinearPerStage + j;
        sl.rec_buf[idx] = view_mem(sl.rec_stage_buf[s], size_t(j) * one_rec, one_rec);
        sl.rec_vaddr[idx] = sl.rec_stage_vaddr[s]
                                ? static_cast<uint8_t*>(sl.rec_stage_vaddr[s]) + size_t(j) * one_rec
                                : nullptr;
      }
    }
    ok &= alloc_mapped_raw(sl.slot_mapped, &sl.pf_rec_tmp, &sl.pf_rec_tmp_vaddr, one_rec, /*cached=*/true);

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
    for (int s = 0; s < kNumStages; ++s) {
      if (!flush_cached(sl.rec_stage_buf[s], size_t(kLinearPerStage) * kRecElems * 2u)) return false;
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
    for (int s = 0; s < kNumStages; ++s) {
      std::swap(rec_stage_buf[s], sl.rec_stage_buf[s]);
      std::swap(rec_stage_vaddr[s], sl.rec_stage_vaddr[s]);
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

  bool reset() {
    if (failed) return false;
    invalidate_masks();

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
    for (int s = 0; s < kNumStages; ++s) {
      if (!flush_cached(rec_stage_buf[s], size_t(kLinearPerStage) * kRecElems * 2u)) return false;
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

  // --- Pre-interleaved W4BF16 expert scales (0x4100, scale) for 18-IO 4x MoE ---
  bool init_packed_expert_scales() {
    if (!has_batched_pf || !exp_mlp_packed_scales) return true;
    return pack_scales("CV_MC47_PACKED_SCALES", pool, owned_mems,
                       [this](auto* mem, void** ptr, size_t bytes, bool cached) {
                         return alloc_mapped(mem, ptr, bytes, cached);
                       });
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

  int pick_pf_fa_causal_stage(int mq, int mk) const {
    auto it = pf_fa_causal_map.find({mq, mk});
    return (it == pf_fa_causal_map.end()) ? -1 : it->second;
  }

  int pick_pf_fa_slice(int rem_valid, int rem_pad, int total_kv) const {
    return cv84x6::mc47::select_prefill_fa(pf_fa_stages, rem_valid, rem_pad, total_kv);
  }

  bool can_tile_causal_fa(int valid_L, int pad_L, int total_kv) const {
    if (valid_L == pad_L && pick_pf_fa_causal_stage(pad_L, total_kv) >= 0) return true;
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
  bool launch_lm_head(bm_device_mem_t hidden) {
    return project(hidden, [this](auto net, auto in, auto out) { return launch(net, in, out); });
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
      embed.lookup_bf16(tok, x_dst);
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

  static constexpr int kMaxBatch = 8;
  int max_batch = 1;
  struct BatchGraphs {
    const bm_net_info_t* pre[kNumStages]{};
    const bm_net_info_t* mid[kNumLayers]{};
    const bm_net_info_t* seg[kNumStages]{};
    const bm_net_info_t* tail = nullptr;
    const bm_net_info_t* lm = nullptr;
    bool has_segments = false;
    bool has_per_layer = false;
  } cb[kMaxBatch + 1];
  const bm_net_info_t* cb_fa[kMaxBatch + 1]{};
  const bm_net_info_t* batch_fa = nullptr;
  struct BatchBuffer {
    bm_device_mem_t mem{};
    void* ptr = nullptr;
    uint16_t* data() const { return static_cast<uint16_t*>(ptr); }
  } indices, masks;
  bm_device_mem_t cb_seg_buf{};
  bm_device_mem_t pad_conv{}, pad_next{}, pad_rec{}, pad_k{}, pad_v{};
  bm_device_mem_t pad_conv3{}, pad_next3{}, pad_rec3{};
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
                       const std::vector<int>& out) {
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
      if (net->output_dtypes[i] != BM_BFLOAT16 || !fits(stage.output_shapes[i], out[i])) return false;
    }
    return true;
  }

  template<class Lookup>
  bool init_batch(Lookup find) {
    batch_fa = find("minicpmv47_cb_fa");
    cb_fa[1] = batch_fa;
    if (!batch_fa) {
      max_batch = 1;
      return true;
    }
    if (!has_batched_pf || batch_fa->stage_num != int(stage_wins[0].size())) return false;
    for (int st = 0; st < batch_fa->stage_num; ++st) {
      int w = stage_wins[0][st];
      if (!batch_io(batch_fa, st, {kQDim, w * kKvRowElems, w * kKvRowElems, w}, {kQDim})) return false;
    }
    for (int b = 2; b <= kMaxBatch; ++b) {
      auto* fnet = find("minicpmv47_cb_fa_b" + std::to_string(b));
      if (!fnet) continue;
      if (fnet->stage_num != int(stage_wins[0].size())) return false;
      for (int st = 0; st < fnet->stage_num; ++st) {
        int w = stage_wins[0][st];
        std::vector<int> fin{b * kQDim, b * w};
        for (int i = 0; i < b; ++i) fin.insert(fin.end(), {w * kKvRowElems, w * kKvRowElems});
        if (!batch_io(fnet, st, fin, {b * kQDim})) return false;
      }
      cb_fa[b] = fnet;
    }

    max_batch = 1;
    for (int b = 2; b <= kMaxBatch; ++b) {
      const auto suffix = "_b" + std::to_string(b);
      auto* lm = find("minicpmv47_cb_lm" + suffix);
      if (!lm) continue;
      auto& g = cb[b];
      const int h = b * kHidden, q = b * kQDim;
      if (!cv84x6::valid_lm_head(lm, b, kHidden, lm_chunk, false, true)) return false;
      g.lm = lm;

      std::vector<int> pre_out{q, q};
      for (int i = 0; i < b; ++i) pre_out.insert(pre_out.end(), {kKvRowElems, kKvRowElems});

      // Check fused segment graphs (`minicpmv47_cb_segment_{0..9}_b{b}` + tail `cb_L39_b{b}`)
      bool seg_ok = true;
      const bool merged_pre = (b <= 4);
      auto* tail_net = find("minicpmv47_cb_L39" + suffix);
      if (!batch_io(tail_net, 0, {h, q, q}, {h, b * kTopK})) seg_ok = false;
      for (int s = 0; seg_ok && s < kNumStages; ++s) {
        auto* snet = find("minicpmv47_cb_segment_" + std::to_string(s) + suffix);
        std::vector<int> sin{s == 0 ? h : 5 * h};
        std::vector<int> sout{h};
        for (int i = 0; i < b; ++i) {
          sin.insert(sin.end(), {kLinearPerStage * kConvK * kConvDim, kLinearPerStage * kRecElems});
          sout.push_back(kLinearPerStage * kConvK * kConvDim);
        }
        if (merged_pre) {
          sin.insert(sin.end(), {b * kRopeDim, b * kRopeDim});
          sout.insert(sout.end(), pre_out.begin(), pre_out.end());
        } else {
          auto* pnet = find("minicpmv47_cb_L" + std::to_string(4 * s + 3) + "_pre" + suffix);
          if (!batch_io(pnet, 0, {h, b * kRopeDim, b * kRopeDim}, pre_out)) seg_ok = false;
          g.pre[s] = pnet;
        }
        if (!batch_io(snet, 0, sin, sout)) seg_ok = false;
        g.seg[s] = snet;
      }
      if (seg_ok) {
        g.tail = tail_net;
        g.has_segments = true;
      }

      // Check legacy per-layer graphs (`cb_L{0..39}_b{b}` + `cb_L{4s+3}_pre_b{b}`)
      bool per_ok = true;
      std::vector<int> linear_in{h}, linear_out{h, b * kTopK};
      for (int i = 0; i < b; ++i) {
        linear_in.insert(linear_in.end(), {kConvK * kConvDim, kRecElems});
        linear_out.push_back(kConvK * kConvDim);
      }
      for (int lid = 0; per_ok && lid < kNumLayers; ++lid) {
        std::string name = "minicpmv47_cb_L" + std::to_string(lid);
        auto* net = find(name + suffix);
        if (lid % 4 == 3) {
          auto* pre = find(name + "_pre" + suffix);
          if (!batch_io(pre, 0, {h, b * kRopeDim, b * kRopeDim}, pre_out) ||
              !batch_io(net, 0, {h, q, q}, {h, b * kTopK})) {
            per_ok = false;
          } else {
            g.pre[lid / 4] = pre;
          }
        } else if (!batch_io(net, 0, linear_in, linear_out)) {
          per_ok = false;
        }
        g.mid[lid] = net;
      }
      g.has_per_layer = per_ok;
      if (!g.has_segments && !g.has_per_layer) return false;
      max_batch = b;
    }
    if (max_batch < 2) return false;

    auto map = [&](BatchBuffer& buf, size_t bytes, bool cached = true) {
      return alloc_mapped(&buf.mem, &buf.ptr, bytes, cached);
    };
    const size_t mb = size_t(max_batch);
    if (!map(indices, kNumLayers * route_stride) ||
        !map(masks, mb * size_t(max_stage_win) * 2u, false) ||
        !alloc(&cb_seg_buf, 5u * mb * row_bytes) ||
        !alloc(&pad_conv, kConvK * kConvDim * 2u) || !alloc(&pad_next, kConvK * kConvDim * 2u) ||
        !alloc(&pad_rec, kRecElems * 2u) ||
        !alloc(&pad_conv3, size_t(kLinearPerStage) * kConvK * kConvDim * 2u) ||
        !alloc(&pad_next3, size_t(kLinearPerStage) * kConvK * kConvDim * 2u) ||
        !alloc(&pad_rec3, size_t(kLinearPerStage) * kRecElems * 2u) ||
        !alloc(&pad_k, kKvRowBytes) || !alloc(&pad_v, kKvRowBytes))
      return false;
    int zero = 0;
    for (auto mem : {pad_conv, pad_rec, pad_conv3, pad_rec3})
      if (bm_memset_device_ext(dev, &zero, 1, mem) != BM_SUCCESS) return false;
    return sync_dev();
  }

  bool batch_launch(const bm_net_info_t* net, int st, const bm_device_mem_t* src,
                    const bm_device_mem_t* dst) {
    bm_tensor_t ins[20], outs[20];
    if (net->input_num > 20 || net->output_num > 20) return false;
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
    if (trace_batch) { submit_us += now_us() - t; ++submits; }
    // Stay below the 16-entry hardware mailbox and bound outstanding work.
    if (++in_flight >= 10 || sync_batch) {
      in_flight = 0;
      if (!sync_dev()) return false;
    }
    return true;
  }

  bool step_batch(const int32_t* ids, const int32_t* tokens, int n, int32_t* next) {
    if (!batch_fa || failed || !ids || !tokens || !next || n < 1 || n > max_batch) return false;
    if (n == 1) {
      if (ids[0] <= 0 || !slots.count(ids[0]) || tokens[0] < 0 || tokens[0] >= vocab_size) return false;
      int nxt = 0;
      if (!select_session(ids[0]) || !decode_one(tokens[0], nullptr, nullptr, true, &nxt, nullptr))
        return false;
      next[0] = nxt;
      return true;
    }
    int b = 0;
    for (int cand = n; cand <= max_batch; ++cand) {
      if (cb[cand].lm && (cb[cand].has_segments || cb[cand].has_per_layer)) {
        b = cand;
        break;
      }
    }
    if (b < 2) return false;
    auto& g = cb[b];
    const char* no_seg_env = std::getenv("CV_MC47_NO_SEGMENTS");
    const bool use_segments = g.has_segments && !(no_seg_env && std::strcmp(no_seg_env, "1") == 0);
    if (!use_segments && !g.has_per_layer) return false;

    for (int i = 0; i < n; ++i) {
      if (ids[i] <= 0 || !slots.count(ids[i]) || tokens[i] < 0 || tokens[i] >= vocab_size) return false;
      for (int j = 0; j < i; ++j) if (ids[j] == ids[i]) return false;
    }

    int orig_st[kMaxBatch]{}, orig_win[kMaxBatch]{};
    int order[kMaxBatch]{};
    for (int i = 0; i < n; ++i) {
      order[i] = i;
      if (!select_session(ids[i]) || length >= capacity) return false;
      orig_st[i] = pick_decode_stage(0, length + 1);
      if (orig_st[i] < 0) return false;
      orig_win[i] = stage_wins[0][size_t(orig_st[i])];
      if (!ensure_kv_capacity_and_zero(orig_win[i])) return false;
    }
    // Group lanes with identical decode windows contiguously so packed `cb_fa_b{k}`
    // runs zero-copy even for alternating/heterogeneous contexts.
    std::stable_sort(order, order + n, [&](int a, int c) { return orig_win[a] < orig_win[c]; });

    int st[kMaxBatch]{}, win[kMaxBatch]{};
    SessionSlot* lanes[kMaxBatch]{};
    for (int i = 0; i < n; ++i) {
      const int oi = order[i];
      st[i] = orig_st[oi];
      win[i] = orig_win[oi];
      if (!select_session(ids[oi])) return false;
      embed.lookup_bf16(tokens[oi], static_cast<uint16_t*>(pf_x_vaddr[0]) + size_t(i) * kHidden);
      mrope.compute_1d(max_pos + 1, static_cast<uint16_t*>(pf_cos_vaddr) + size_t(i) * kRopeDim,
                       static_cast<uint16_t*>(pf_sin_vaddr) + size_t(i) * kRopeDim);
      lanes[i] = slots.at(ids[oi]).get();
    }
    // Return all active slots to the table before taking any ION views.
    if (!select_session(0)) return false;

    bool has_packed_fa[kMaxBatch + 1]{};
    const char* no_pfa = std::getenv("CV_MC47_NO_PACKED_FA");
    const bool allow_pfa = !(no_pfa && std::strcmp(no_pfa, "1") == 0);
    for (int k = 2; k <= kMaxBatch; ++k) has_packed_fa[k] = allow_pfa && (cb_fa[k] != nullptr);
    const auto fa_groups = cv84x6::mc47::pack_cb_window_groups(st, win, n, has_packed_fa, kMaxBatch);

    // Fill masks contiguously per FA window group so packed `cb_fa_b{g}` reads [1, g, 1, w] zero-copy.
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);
    for (const auto& grp : fa_groups) {
      uint16_t* base_m = masks.data() + size_t(grp.start) * size_t(max_stage_win);
      for (int k = 0; k < grp.count; ++k) {
        const auto* sl = lanes[grp.start + k];
        uint16_t* row = base_m + size_t(k) * size_t(grp.win);
        std::fill_n(row, sl->length + 1, uint16_t(0));
        std::fill(row + sl->length + 1, row + grp.win, bf_neg);
      }
    }
    if (n < b) {
      const size_t pad_cnt = size_t(b - n);
      std::memset(static_cast<uint16_t*>(pf_x_vaddr[0]) + size_t(n) * kHidden, 0, pad_cnt * row_bytes);
      for (void* ptr : {pf_cos_vaddr, pf_sin_vaddr})
        std::memset(static_cast<uint16_t*>(ptr) + size_t(n) * kRopeDim, 0, pad_cnt * kRopeDim * 2u);
    }
    cpu_dsb_sy();
    submit_us = gdn_us = attn_us = fa_us = 0;
    unique = submits = in_flight = 0;
    sync_batch = std::getenv("CV_MC47_BATCH_SYNC") != nullptr;
    trace_batch = std::getenv("CV_MC47_BATCH_PROFILE") != nullptr;
    const double begin = now_us();

    auto launch_stage_fa = [&](int s, bm_device_mem_t q_src, bm_device_mem_t fa_dst) -> bool {
      if (trace_batch && !sync_dev()) return false;
      const double fa_start = trace_batch ? now_us() : 0;
      for (const auto& grp : fa_groups) {
        if (grp.count >= 2 && cb_fa[grp.count]) {
          bm_device_mem_t fin[2 + 2 * kMaxBatch];
          fin[0] = view_mem(q_src, size_t(grp.start) * kQDim * 2u, size_t(grp.count) * kQDim * 2u);
          fin[1] = view_mem(masks.mem, size_t(grp.start) * size_t(max_stage_win) * 2u,
                            size_t(grp.count) * size_t(grp.win) * 2u);
          for (int k = 0; k < grp.count; ++k) {
            const auto* sl = lanes[grp.start + k];
            fin[2 + 2 * k] = view_mem(sl->hk_buf[s], 0, size_t(grp.win) * kKvRowBytes);
            fin[3 + 2 * k] = view_mem(sl->hv_buf[s], 0, size_t(grp.win) * kKvRowBytes);
          }
          auto fdst = view_mem(fa_dst, size_t(grp.start) * kQDim * 2u, size_t(grp.count) * kQDim * 2u);
          if (!batch_launch(cb_fa[grp.count], grp.stage, fin, &fdst)) return false;
        } else {
          for (int k = 0; k < grp.count; ++k) {
            const int idx_l = grp.start + k;
            const auto* sl = lanes[idx_l];
            bm_device_mem_t fin[4] = {
                view_mem(q_src, size_t(idx_l) * kQDim * 2u, kQDim * 2u),
                view_mem(sl->hk_buf[s], 0, size_t(grp.win) * kKvRowBytes),
                view_mem(sl->hv_buf[s], 0, size_t(grp.win) * kKvRowBytes),
                view_mem(masks.mem, (size_t(grp.start) * size_t(max_stage_win) + size_t(k) * size_t(grp.win)) * 2u,
                         size_t(grp.win) * 2u),
            };
            auto fdst = view_mem(fa_dst, size_t(idx_l) * kQDim * 2u, kQDim * 2u);
            if (!batch_launch(batch_fa, grp.stage, fin, &fdst)) return false;
          }
        }
      }
      if (trace_batch) {
        if (!sync_dev()) return false;
        fa_us += now_us() - fa_start;
      }
      return true;
    };

    bm_device_mem_t x_final{};
    if (use_segments) {
      const bool merged_pre = (b <= 4);
      const size_t x_bytes = size_t(b) * row_bytes;
      const size_t q_bytes = size_t(b) * kQDim * 2u;
      const bm_device_mem_t seg_x = view_mem(cb_seg_buf, 0, x_bytes);
      const bm_device_mem_t seg_fa = view_mem(cb_seg_buf, x_bytes, q_bytes);
      const bm_device_mem_t seg_gate = view_mem(cb_seg_buf, x_bytes + q_bytes, q_bytes);
      const bm_device_mem_t seg_packed = view_mem(cb_seg_buf, 0, 5u * x_bytes);
      const bm_device_mem_t q_view = view_mem(pf_q_buf, 0, q_bytes);
      const bm_device_mem_t cos_view = view_mem(pf_cos_buf, 0, size_t(b) * kRopeDim * 2u);
      const bm_device_mem_t sin_view = view_mem(pf_sin_buf, 0, size_t(b) * kRopeDim * 2u);

      for (int s = 0; s < kNumStages; ++s) {
        bm_device_mem_t sins[20], souts[20];
        int ni = 0, no = 0;
        sins[ni++] = (s == 0) ? view_mem(pf_x_buf[0], 0, x_bytes) : seg_packed;
        for (int i = 0; i < b; ++i) {
          const auto* sl = lanes[i];
          sins[ni++] = sl ? sl->conv_stage_buf[sl->conv_bank][s] : pad_conv3;
          sins[ni++] = sl ? sl->rec_stage_buf[s] : pad_rec3;
        }
        if (merged_pre) {
          sins[ni++] = cos_view;
          sins[ni++] = sin_view;
        }
        souts[no++] = seg_x;
        for (int i = 0; i < b; ++i) {
          const auto* sl = lanes[i];
          souts[no++] = sl ? sl->conv_stage_buf[1 - sl->conv_bank][s] : pad_next3;
        }
        if (merged_pre) {
          souts[no++] = q_view;
          souts[no++] = seg_gate;
          for (int i = 0; i < b; ++i) {
            const auto* sl = lanes[i];
            souts[no++] = sl ? view_mem(sl->hk_buf[s], size_t(sl->length) * kKvRowBytes, kKvRowBytes) : pad_k;
            souts[no++] = sl ? view_mem(sl->hv_buf[s], size_t(sl->length) * kKvRowBytes, kKvRowBytes) : pad_v;
          }
        }
        if (!batch_launch(g.seg[s], 0, sins, souts)) return false;

        if (!merged_pre) {
          bm_device_mem_t pin[3] = {seg_x, cos_view, sin_view};
          bm_device_mem_t pout[2 + 2 * kMaxBatch];
          pout[0] = q_view;
          pout[1] = seg_gate;
          for (int i = 0; i < b; ++i) {
            const auto* sl = lanes[i];
            pout[2 + 2 * i] = sl ? view_mem(sl->hk_buf[s], size_t(sl->length) * kKvRowBytes, kKvRowBytes) : pad_k;
            pout[3 + 2 * i] = sl ? view_mem(sl->hv_buf[s], size_t(sl->length) * kKvRowBytes, kKvRowBytes) : pad_v;
          }
          if (!batch_launch(g.pre[s], 0, pin, pout)) return false;
        }
        if (!launch_stage_fa(s, q_view, seg_fa)) return false;
      }

      // Tail L39 post-FA
      bm_device_mem_t tins[3] = {seg_x, seg_fa, seg_gate};
      bm_device_mem_t touts[2] = {
          view_mem(pf_x_buf[1], 0, x_bytes),
          view_mem(indices.mem, 39u * route_stride, size_t(b) * kTopK * 2u),
      };
      if (!batch_launch(g.tail, 0, tins, touts)) return false;
      x_final = touts[0];
    } else {
      for (int lid = 0; lid < kNumLayers; ++lid) {
        const double start = trace_batch ? now_us() : 0;
        int s = lid / 4;
        bm_device_mem_t inputs[20] = {view_mem(pf_x_buf[lid % 2], 0, size_t(b) * row_bytes)};
        bm_device_mem_t outputs[20] = {
            view_mem(pf_x_buf[1 - lid % 2], 0, size_t(b) * row_bytes),
            view_mem(indices.mem, size_t(lid) * route_stride, size_t(b) * kTopK * 2u),
        };
        if (lid % 4 == 3) {
          bm_device_mem_t pre_in[] = {inputs[0], view_mem(pf_cos_buf, 0, size_t(b) * kRopeDim * 2u),
                                      view_mem(pf_sin_buf, 0, size_t(b) * kRopeDim * 2u)};
          bm_device_mem_t pre_out[2 + 2 * kMaxBatch];
          pre_out[0] = view_mem(pf_q_buf, 0, size_t(b) * kQDim * 2u);
          pre_out[1] = view_mem(pf_gate_buf, 0, size_t(b) * kQDim * 2u);
          for (int i = 0; i < b; ++i) {
            auto* sl = lanes[i];
            pre_out[2 + 2 * i] = sl ? view_mem(sl->hk_buf[s], size_t(sl->length) * kKvRowBytes, kKvRowBytes) : pad_k;
            pre_out[3 + 2 * i] = sl ? view_mem(sl->hv_buf[s], size_t(sl->length) * kKvRowBytes, kKvRowBytes) : pad_v;
          }
          if (!batch_launch(g.pre[s], 0, pre_in, pre_out)) return false;
          if (!launch_stage_fa(s, pre_out[0], view_mem(pf_fa_out_buf, 0, size_t(b) * kQDim * 2u))) return false;
          inputs[1] = view_mem(pf_fa_out_buf, 0, size_t(b) * kQDim * 2u);
          inputs[2] = pre_out[1];
        } else {
          int l = 3 * s + lid % 4;
          for (int i = 0; i < b; ++i) {
            auto* sl = lanes[i];
            inputs[1 + 2 * i] = sl ? sl->conv_buf[sl->conv_bank][l] : pad_conv;
            inputs[2 + 2 * i] = sl ? sl->rec_buf[l] : pad_rec;
            outputs[2 + i] = sl ? sl->conv_buf[1 - sl->conv_bank][l] : pad_next;
          }
        }
        if (!batch_launch(g.mid[lid], 0, inputs, outputs)) return false;
        if (trace_batch) {
          if (!sync_dev()) return false;
          (lid % 4 == 3 ? attn_us : gdn_us) += now_us() - start;
        }
      }
      x_final = view_mem(pf_x_buf[0], 0, size_t(b) * row_bytes);
    }

    const double lm_start = now_us();
    const size_t lm_chunk_b = size_t(b) * size_t(lm_chunk) * 2u;
    bm_device_mem_t lm_out[cv84x6::kMaxCores + 2];
    for (int j = 0; j < shards; ++j) lm_out[j] = view_mem(lm_out_buf[j], 0, lm_chunk_b);
    lm_out[shards] = view_mem(lm_am_val_dev, 0, winner_bytes(b));
    lm_out[shards + 1] = view_mem(lm_am_idx_dev, 0, winner_bytes(b));
    if (!batch_launch(g.lm, 0, &x_final, lm_out) || !sync_dev()) return false;
    float values[kMaxBatch * cv84x6::kMaxCores]{};
    int32_t idx[kMaxBatch * cv84x6::kMaxCores]{};
    if (!read_cached(lm_am_val_dev, lm_am_val_vaddr, values, winner_bytes(n)) ||
        !read_cached(lm_am_idx_dev, lm_am_idx_vaddr, idx, winner_bytes(n))) return false;
    for (int i = 0; i < n; ++i) {
      int tok = winner(values, idx, i);
      if (tok < 0 || tok >= vocab_size) return false;
      next[order[i]] = tok;
      auto* sl = lanes[i];
      ++sl->length;
      ++sl->max_pos;
      sl->conv_bank ^= 1;
    }
    if (trace_batch) {
      double end = now_us();
      std::fprintf(stderr, "MC47,%d,%d,%d,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f\n",
                   n, unique, submits, gdn_us, attn_us - fa_us, fa_us, end - lm_start, submit_us, end - begin);
    }
    return true;
  }

  // --- Batched static Prefill ---
  std::vector<cv84x6::shifted::PfChunk> plan_pf_chunks(int total_count, int start_pos) const {
    if (!has_batched_pf) return {};
    const char* pad = std::getenv("CV_MC47_PF_PAD_SINGLE");
    const bool can_pad = !pad || std::strcmp(pad, "0") != 0;
    return cv84x6::shifted::plan_chunks(pf_lens, total_count, start_pos, can_pad,
        [&](int pos, int valid, int padded) {
          return pos + valid <= capacity && can_tile_causal_fa(valid, padded, pos + valid);
        });
  }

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

    using cv84x6::mc47::ExpJob;
    using cv84x6::mc47::ExpSlice;
    using Wave = cv84x6::mc47::ExpertWave;
    std::vector<Wave> waves;
    std::vector<ExpJob> jobs;
    const int* hit_tok = nullptr;

    const bool tpu_rg_avail =
        (pf_row_gather_net != nullptr && !pf_row_gather_lens.empty() &&
         pf_row_gather_net->stages[0].input_shapes[0].dims[0] == pf_max_len &&
         pf_row_gather_lens.front() <= exp_bank_rows);
    const bool use_tpu_gath_all = (tpu_row_gather_mode == 2 && tpu_rg_avail);
    const bool use_tpu_gath_w0 = (tpu_row_gather_mode == 1 && tpu_rg_avail);
    const int rg_max_rows =
        tpu_rg_avail ? std::min(exp_bank_rows, pf_row_gather_lens.back()) : exp_bank_rows;

    auto run_plan = [&]() -> bool {
      hit_tok = routing.group(vL, pf_tk_idx_vaddr, pf_tk_w_vaddr, idx_is_i32, idx_is_f32, w_is_f32);
      const auto& exp_cnt = routing.count;
      const auto& exp_off = routing.offset;
      const int n_stages = static_cast<int>(pf_exp_lens.size());
      std::vector<std::vector<ExpSlice>> buckets(static_cast<size_t>(n_stages));
      for (int e = 0; e < kNumExperts; ++e) {
        const int c = exp_cnt[e];
        if (c <= 0) continue;
        int pos = 0;
        while (pos < c) {
          const int chunk = std::min(c - pos, pf_exp_max_len);
          const int st = cv84x6::mc47::expert_stage(pf_exp_lens, chunk, /*group=*/exp_mlp_direct_coeff);
          const int st_fb = (st >= 0) ? st : pick_pf_exp_stage(chunk);
          if (st_fb < 0) return false;
          buckets[size_t(st_fb)].push_back(ExpSlice{e, exp_off[e] + pos, chunk, 0, 0});
          pos += chunk;
        }
      }

      jobs.reserve(kNumExperts);
      if (exp_mlp_direct_coeff) {
        std::vector<ExpSlice> ordered;
        ordered.reserve(kNumExperts);
        for (int st = n_stages - 1; st >= 0; --st) {
          const auto& bvec = buckets[size_t(st)];
          ordered.insert(ordered.end(), bvec.begin(), bvec.end());
        }
        if (!ordered.empty()) {
          jobs = cv84x6::mc47::expert_jobs(ordered, pf_exp_stages, expert_index);
          if (jobs.empty()) return false;
        }
      } else {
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
      }

      auto append_job = [](Wave& wv, ExpJob jb) { wv.append(jb); };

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
          const int wave_cap = want_tpu_rg ? rg_max_rows : exp_bank_rows;
          if (exp_mlp_direct_coeff) waves[wi].repack(pf_exp_stages, wave_cap, expert_index);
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
      static_assert(kHidden == kExpertHidden && kNumExperts == 256);
      auto submit = [&](const bm_net_info_t* net, const bm_tensor_t* in, bm_tensor_t* out) {
        return launch(net, in, out);
      };
      auto reduce_wave = [&](const Wave& wv, int bank) -> bool {
        const size_t inv_bytes = size_t(wv.used_rows) * kHidden * 2u;
        if (bm_mem_invalidate_partial_device_mem(dev, &pf_exp_y_buf[bank], 0,
                                                 static_cast<unsigned int>(inv_bytes)) != BM_SUCCESS) {
          return false;
        }
        return routing.reduce<kHidden>(wv, vL,
            static_cast<const uint16_t*>(pf_exp_y_vaddr[bank]), acc_ptr, dst_acc, pool, cpu_nt);
      };

      auto fence = [&](bool offloaded) {
        // Even a partial submission may have left a gather in flight.
        if (offloaded || failed || hw_fault) return plan_.sync(dev) == BM_SUCCESS;
        return sync_dev();
      };
      if (!run_waves(lid, vL, waves, hit_tok, submit, reduce_wave, fence)) return false;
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
    // Keep rec_buf[lin_idx] permanently inside contiguous rec_stage_buf[s] for cb_segment.
    {
      const auto* gnet = pf_gdn_net;
      bm_device_mem_t cur_rec = rec_buf[lin_idx];
      bm_device_mem_t nxt_rec = pf_rec_tmp;
      int gdn_queued = 0;
      for (int off = 0; off < vL;) {
        const int g_st = pick_pf_gdn_stage_le(vL - off);
        if (g_st < 0) return false;
        const int gL = pf_gdn_lens[size_t(g_st)];
        const auto& gst = gnet->stages[g_st];
        const int gC = gst.input_shapes[6].dims[0];
        const GdnMaskSet& gms = (gC == 4) ? pf_gdn_c4
                                : (gC == 16 ? pf_gdn_c16 : (gC == 32 ? pf_gdn_c32 : pf_gdn_c64));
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
            make_t(cur_rec, gnet->input_dtypes[5], gst.input_shapes[5]),
            make_t(gms.tril_t, gnet->input_dtypes[6], gst.input_shapes[6]),
            make_t(gms.tril_inc, gnet->input_dtypes[7], gst.input_shapes[7]),
            make_t(gms.block_masks, gnet->input_dtypes[8], gst.input_shapes[8]),
            make_t(gms.eye, gnet->input_dtypes[9], gst.input_shapes[9]),
        };
        bm_tensor_t gouts[2] = {
            make_t(view_mem(pf_gdn_core_buf, size_t(off) * 32 * 128 * 2, size_t(gL) * 32 * 128 * 2),
                   gnet->output_dtypes[0], gst.output_shapes[0]),
            make_t(nxt_rec, gnet->output_dtypes[1], gst.output_shapes[1]),
        };
        if (!launch(gnet, gins, gouts)) return false;
        std::swap(cur_rec, nxt_rec);
        off += gL;
        ++gdn_queued;
        if (off < vL && (gdn_queued & 7) == 0) {
          if (!sync_dev()) return false;
        }
      }
      if (gdn_queued & 1) {
        if (!sync_dev()) return false;
        const int stage_s = lin_idx / kLinearPerStage;
        const int stage_j = lin_idx % kLinearPerStage;
        const size_t one_rec = size_t(kRecElems) * 2u;
        if (bm_memcpy_d2d_byte(dev, rec_stage_buf[stage_s], size_t(stage_j) * one_rec,
                               pf_rec_tmp, 0, one_rec) != BM_SUCCESS) {
          hw_fault = true;
          failed = true;
          return false;
        }
        if (!sync_dev()) return false;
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

    // 2) Fast path: M-tiled causal FA (`minicpmv47_pf_fa_causal`, zero mask transfer)
    const int causal_st = (!is_padded && pf_fa_causal_net) ? pick_pf_fa_causal_stage(L, total_kv) : -1;
    if (causal_st >= 0) {
      if (!ensure_kv_capacity_and_zero(total_kv)) return false;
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
    // 2b) Tiled static causal FAttention over contiguous hk_buf[s][0..mk) / hv_buf[s][0..mk)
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
    fa_slices.reserve(32);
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

    auto update_mask_slot = [&](int slot, void* dst_vaddr, int off, int mq, int mk, int slice_valid) -> bool {
      if (mask_is_f32) {
        return pf_fa_mask_state[slot].update(static_cast<float*>(dst_vaddr), mq, mk, pos + off, slice_valid, -1.0e9f);
      }
      return pf_fa_mask_state[slot].update(static_cast<uint16_t*>(dst_vaddr), mq, mk, pos + off, slice_valid, bf_neg);
    };

    const bool use_multi_slot = (fa_slices.size() <= size_t(pf_fa_mask_slots) && pf_fa_mask_stride > 0);
    if (use_multi_slot) {
      bool touched = false;
      uint8_t* base_v = static_cast<uint8_t*>(pf_fa_mask_vaddr);
      for (size_t si = 0; si < fa_slices.size(); ++si) {
        const auto& sl = fa_slices[si];
        touched |= update_mask_slot(int(si), base_v + si * pf_fa_mask_stride, sl.off, sl.mq, sl.mk, sl.slice_valid);
      }
      if (touched) cpu_dsb_sy();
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
      for (size_t si = 0; si < fa_slices.size(); ++si) {
        const auto& sl = fa_slices[si];
        const auto& fa_s = fa_net->stages[sl.fa_st];
        if (si > 0 && !sync_dev()) return false;
        if (update_mask_slot(0, pf_fa_mask_vaddr, sl.off, sl.mq, sl.mk, sl.slice_valid)) cpu_dsb_sy();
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
        embed.lookup_bf16(token_ids[gi], row);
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
    if (failed || !token_ids || count <= 0 || count > capacity - length) return false;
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

  // --- Static Multi-Bucket ViT Forward (`16x` / `4x`) ---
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


};

}  // namespace

extern "C" {

void* cv_mc47_open(const char* bmodel_path, int dev_id, int eos_id, int capacity) {
  return cv_mc47_open_with_cores(bmodel_path, dev_id, eos_id, capacity, nullptr, 0, 0);
}

void* cv_mc47_open_with_cores(const char* bmodel_path, int dev_id, int eos_id,
                              int capacity, const int* ids, int count, int declared) {
  if (!bmodel_path || !bmodel_path[0]) return nullptr;
  if (capacity < 64 || capacity > kMaxCapacity) return nullptr;

  std::unique_ptr<MiniCPMV47Engine> e(new (std::nothrow) MiniCPMV47Engine);
  if (!e) return nullptr;
  e->eos_id = eos_id;
  e->capacity = capacity;
  e->mrope.init(10000000.0, 11, 11, 10);

  e->dev = cv84x6::open_device(dev_id, e->plan_, {ids, count, declared});
  if (!e->dev) {
    return nullptr;
  }
  e->rt = bmrt_create(e->dev);
  if (!e->rt) return nullptr;
  bmrt_set_flags(e->rt, BM_RUNTIME_SHARE_MEM);
  if (!bmrt_load_bmodel(e->rt, bmodel_path)) return nullptr;

  std::unordered_set<std::string> net_names;
  if (!e->plan_.inspect(e->rt, [&](const char* name, const bm_net_info_t*) {
        net_names.emplace(name);
      }, cv84x6::LaunchPlan::Legacy::Vision)) {
    return nullptr;
  }
  auto req_net = [&](const std::string& name) -> const bm_net_info_t* {
    const bm_net_info_t* n = net_names.count(name) ? bmrt_get_network_info(e->rt, name.c_str()) : nullptr;
    if (!n) std::fprintf(stderr, "[mc47] missing required net: %s\n", name.c_str());
    return n;
  };
  auto opt_net = [&](const std::string& name) -> const bm_net_info_t* {
    return net_names.count(name) ? bmrt_get_network_info(e->rt, name.c_str()) : nullptr;
  };

  const auto emb_path = cv84x6::table_path(dir_of_path(bmodel_path));
  if (!e->embed.load(emb_path, e->dev, kPaddedVocab, kHidden, std::getenv("CV_MC47_EMBED_MEM"), true)) {
    std::fprintf(stderr, "[mc47] cannot load embedding table: %s\n", emb_path.c_str());
    return nullptr;
  }
  e->vocab_size = e->embed.vocab_size();

  // 2) Required Decode shifted networks + LM head
  e->shift_head_net = req_net("minicpmv47_shift_head");
  e->shift_tail_net = req_net("minicpmv47_shift_tail");
  e->lm_head_net = req_net("minicpmv47_lm_head");
  if (!e->shift_head_net || e->shift_head_net->stage_num < 1 ||
      !e->shift_tail_net || e->shift_tail_net->stage_num < 1 ||
      !e->lm_head_net || e->lm_head_net->stage_num < 1) {
    return nullptr;
  }
  if (!e->setup_lm(kHidden, e->vocab_size, kPaddedVocab)) return nullptr;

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

  // 3) Batched static Prefill networks
  e->pf_gdn_net = opt_net("minicpmv47_pf_gdn");
  e->pf_res_add_net = opt_net("minicpmv47_pf_res_add");
  e->pf_fa_net = opt_net("minicpmv47_pf_fa");
  e->pf_fa_causal_net = opt_net("minicpmv47_pf_fa_causal");
  e->pf_expert_mlp_net = opt_net("minicpmv47_pf_expert_mlp");
  e->pf_expert_mlp_2x_net = opt_net("minicpmv47_pf_expert_mlp_2x");
  e->pf_expert_mlp_4x_net = opt_net("minicpmv47_pf_expert_mlp_4x");
  e->pf_experts[1] = e->pf_expert_mlp_net;
  e->pf_experts[2] = e->pf_expert_mlp_2x_net;
  e->pf_experts[4] = e->pf_expert_mlp_4x_net;
  e->pf_experts[8] = opt_net("minicpmv47_pf_expert_mlp_8x");
  e->pf_experts[12] = opt_net("minicpmv47_pf_expert_mlp_12x");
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
      const bool is_pow2_win = (mk == 256 || mk == 1024 || mk == 2048 || mk == 4096 ||
                                mk == 8192 || mk == 16384 || mk == 32768 || mk == 65536 || mk == 131072);
      e->pf_fa_stages.push_back(cv84x6::mc47::PrefillFaStage{mq, mk, is_pow2_win});
      e->pf_fa_max_mq = std::max(e->pf_fa_max_mq, mq);
      e->pf_fa_max_mk = std::max(e->pf_fa_max_mk, mk);
    }
    auto extract_exp_M = [](const bm_shape_t& sh, int mult) -> int {
      if (sh.num_dims >= 3) return sh.dims[1];
      return (mult > 0) ? (sh.dims[0] / mult) : sh.dims[0];
    };
    e->exp_mlp_direct_coeff = (e->pf_expert_mlp_net->input_num == 3);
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
      if (e->exp_mlp_direct_coeff && !e->pf_row_gather_lens.empty()) {
        e->exp_bank_rows = std::max(e->exp_bank_rows, std::min(8192, e->pf_row_gather_lens.back()));
      }
    }
    if (e->exp_mlp_direct_coeff) {
      for (int w : {1, 2, 4, 8, 12}) {
        const auto* enet = e->pf_experts[w];
        if (!enet) continue;
        if (enet->input_num != 1 + 2 * w || enet->output_num != 1) {
          pf_ok = false;
          break;
        }
        auto& sizes = e->pf_exp_stages[size_t(w)];
        for (int st = 0; st < enet->stage_num; ++st) {
          const int M = extract_exp_M(enet->stages[st].input_shapes[0], w);
          if (M <= 0 || M > e->exp_bank_rows / w || (!sizes.empty() && M <= sizes.back())) {
            pf_ok = false;
            break;
          }
          sizes.push_back(M);
        }
      }
      if (pf_ok) e->expert_index.build(e->pf_exp_stages);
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
        if (e->exp_mlp_direct_coeff) {
          constexpr uint64_t MiB = 1024ull * 1024ull;
          if (d.gs != d.ds + 4 * MiB || d.uw != d.ds + 8 * MiB ||
              d.dw != d.ds + 137 * MiB || d.gw != d.ds + 266 * MiB || d.us != d.ds + 395 * MiB) {
            std::fprintf(stderr, "[mc47] %s layer %d unexpected direct-coeff offsets\n",
                         net_name.c_str(), lids[j]);
            return false;
          }
        }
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
    e->has_batched_pf = pf_ok && (e->exp_mlp_packed_scales || e->exp_mlp_direct_coeff);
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

  const size_t lm_rows_cap = opt_net("minicpmv47_cb_lm_b8") ? 8u
                              : (opt_net("minicpmv47_cb_fa") ? 4u : 1u);
  for (int i = 0; i < e->shards; ++i) {
    ok &= e->alloc(&e->lm_out_buf[i], size_t(e->lm_chunk) * 2u * lm_rows_cap);
  }
  ok &= e->alloc_mapped(&e->lm_am_val_dev, &e->lm_am_val_vaddr, e->winner_bytes(lm_rows_cap), /*cached=*/true);
  ok &= e->alloc_mapped(&e->lm_am_idx_dev, &e->lm_am_idx_vaddr, e->winner_bytes(lm_rows_cap), /*cached=*/true);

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
      else if (gC == 32 && e->pf_gdn_c32.C == 0) ok &= upload_gdn_masks(32, e->pf_gdn_c32);
      else if (gC == 64 && e->pf_gdn_c64.C == 0) ok &= upload_gdn_masks(64, e->pf_gdn_c64);
    }

    const size_t fa_mask_elem = (e->pf_fa_net->input_dtypes[3] == BM_FLOAT32) ? 4u : 2u;
    size_t max_fa_mask_bytes = 0;
    for (const auto& cfg : e->pf_fa_configs) {
      max_fa_mask_bytes = std::max(max_fa_mask_bytes, size_t(cfg.first) * size_t(cfg.second) * fa_mask_elem);
    }
    e->pf_fa_mask_stride = align_4k(max_fa_mask_bytes);
    e->pf_fa_mask_slots = e->pf_fa_causal_net ? 2 : 4;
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
  return handle && static_cast<MiniCPMV47Engine*>(handle)->batch_fa &&
         static_cast<MiniCPMV47Engine*>(handle)->max_batch >= 2;
}

int cv_mc47_max_batch(void* handle) {
  auto* e = static_cast<MiniCPMV47Engine*>(handle);
  return e ? e->max_batch : 0;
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
