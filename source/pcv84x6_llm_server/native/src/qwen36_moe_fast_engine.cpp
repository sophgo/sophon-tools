// Native static fused Qwen3.6-35B-A3B (128K MoE + Vision) engine:
// - Single-burst 12-launch shifted Decode (shift_head + shift_stage_0..8 + shift_tail + lm_head)
//   using Even/Odd Split-K FlashDecoding (`top.FAttentionLse` + 3-way FP32 LSE merge),
//   zero mid-token bm_thread_sync, lazy 128K ION KV cache, and hardware sliding zeroing (NaN-proof).
// - Zero-copy batched static Prefill: 1D DP pad single-chunk (L in 4..2048), 3D Schur-Apply
//   GDN (C=min(L,32)), M-tiled causal FA (`qwen36_pf_fa_causal`, up to 64K zero-mask) with
//   explicit-mask tiled `qwen36_pf_fa` fallback up to 128K, 18-IO 4x/2x/1x packed-scale A16MatMul
//   MoE with async double-buffered CPU/TPU wave overlap + TPU row gather, and weight-free res_add.
// - Static multi-bucket BF16 Qwen3.5 ViT (`vit`, with legacy dynamic fallback).
// - File-backed MAP_SHARED mmap CPU BF16/W8 token embedding + Interleaved 3D M-RoPE.
// - O10 multi-slot zero-copy ION sessions + Host-RAM prefix-cache snapshot/restore.

#include "cv84x6_device.h"
#include "cv84x6_embed_table.h"
#include "cv84x6_experts.h"
#include "cv84x6_expert_routing.h"
#include "cv84x6_prefill.h"
#include "cv84x6_shifted_sessions.h"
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
#include <initializer_list>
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
constexpr int kNumExperts = 256;
constexpr int kTopK = 8;
constexpr int kMaxDecodeBatch = 8;
// Direct expert views use two IO tags per expert plus X and Y.
// With 26 IO tags we can bind six independent inputs per slot up to
// B=4. At B=5..8 the current K/V and masks are batched, leaving two
// inputs (the original K/V history) per slot.
constexpr int kSmallFa = 4;
constexpr int kBatchInputs = 1 + 6 * kSmallFa;
static_assert(kBatchInputs >= 5 + 2 * kMaxDecodeBatch);
constexpr int kBatchOutputs = 4 + 2 * kMaxDecodeBatch;
// There can be only one wide FA group per step, so it owns the current mask page.
static_assert(kMaxDecodeBatch < 2 * (kSmallFa + 1));
constexpr int kMaxCapacity = 262144;
constexpr size_t kPageSize = 4096u;

inline constexpr size_t align_4k(size_t n) {
  return (n == 0) ? kPageSize : ((n + kPageSize - 1u) & ~(kPageSize - 1u));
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

struct Qwen36MoeEngine : cv84x6::ShiftedExperts<kNumLayers, kTopK>,
                          cv84x6::shifted::Sessions<Qwen36MoeEngine> {
  static constexpr cv84x6::shifted::Geometry geometry{
      kSnapMagic, kSnapVersion, kNumStages, kLinearPerStage,
      kConvDim * kConvK * 2u, kRecElems * 2u, kKvRowBytes};
  auto& recurrent_memory() { return rec_buf; }
  auto& recurrent_mapping() { return rec_vaddr; }
  bool unpack_snapshot() { return set_kv_pages(0); }
  void discard_packed_pages() { kv_pages = 0; }
  static void kv_error(const std::string& message) { set_err(message); }
  void invalidate_masks() {
    dec_mask_cached_win = 0;
    dec_mask_cached_pos = -1;
    pf_fa_masks = {};
  }

  int eos_id = 248044;
  int capacity = 131072;
  bool failed = false;
  bool hw_fault = false;
  std::string dump_hidden_dir;
  int dump_step_idx = 0;

  // Network descriptors
  const bm_net_info_t* shift_head_net = nullptr;
  const bm_net_info_t* shift_stage_net[kNumStages - 1]{};
  const bm_net_info_t* shift_tail_net = nullptr;

  const bm_net_info_t* pf_pre_net[kNumLayers]{};
  const bm_net_info_t* pf_mid_net[kNumLayers]{};
  const bm_net_info_t* pf_gdn_net = nullptr;
  const bm_net_info_t* pf_res_add_net = nullptr;
  const bm_net_info_t* pf_fa_causal_net = nullptr;
  const bm_net_info_t* pf_fa_net = nullptr;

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
  std::vector<cv84x6::q36m::PrefillFaStage> pf_fa_configs;
  int pf_fa_max_mq = 0;
  int pf_fa_max_mk = 0;
  cv84x6::q36m::ExpertStages pf_exp_sizes;
  cv84x6::experts::StageIndex expert_index;
  int pf_exp_max_len = 0;
  bool pf_exp_dense = false;
  int pf_row_gather_max = 0;
  bool has_batched_pf = false;

  cv84x6::EmbedTable embed;
  MRopeTable mrope{};

  // Expert coeff_mem addresses (resolved once at open from shift_head/stage/tail)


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
    const bm_net_info_t* segment[kNumStages]{};
    bool includes_pre = false;
    const bm_net_info_t* lm = nullptr;
  } cb[kMaxDecodeBatch + 1];  // Indexed by compiled width. The original volume has 2 and 4.
  bool grouped_states = false;
  int max_batch = 1;
  const bm_net_info_t* kv_pack = nullptr;
  const bm_net_info_t* kv_unpack = nullptr;
  const bm_net_info_t* cb_fa[kMaxDecodeBatch + 1]{};
  bm_device_mem_t cb_mask{}, cb_pad{};
  void *cb_mask_ptr = nullptr, *cb_att_ptr = nullptr;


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
  std::array<cv84x6::q36m::PrefillMask, 4> pf_fa_masks{};

  struct GdnMaskSet {
    int C = 0;
    int bm_steps = 0;
    bm_device_mem_t tril_t{};
    bm_device_mem_t tril_inc{};
    bm_device_mem_t block_masks{};
    bm_device_mem_t eye{};
  };
  std::unordered_map<int, GdnMaskSet> pf_gdn_masks;  // keyed by C (4, 16, 32, 64)

  // Static multi-bucket / legacy dynamic BF16 Qwen3.5 ViT scratch buffers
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
  bm_device_mem_t pf_rec_tmp[kLinearPerStage]{};
  void* pf_rec_tmp_vaddr[kLinearPerStage]{};
  bm_device_mem_t hk_buf[kNumStages]{};
  bm_device_mem_t hv_buf[kNumStages]{};
  int kv_pages = 0;  // Complete pages in Split-K head order.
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
    bm_device_mem_t pf_rec_tmp[kLinearPerStage]{};
    void* pf_rec_tmp_vaddr[kLinearPerStage]{};
    bm_device_mem_t hk_buf[kNumStages]{};
    bm_device_mem_t hv_buf[kNumStages]{};
    int kv_pages = 0;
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
    dev = nullptr;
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

  bool launch(const bm_net_info_t* net, const bm_tensor_t* ins, bm_tensor_t* outs) {
    if (hw_fault || failed) return false;
    bool ok = plan_.launch(rt, net->name, ins, net->input_num, outs, net->output_num, true, true);
    if (!ok) {
      set_err(std::string("bmrt_launch_tensor_ex failed: ") + (net->name ? net->name : "?"));
      hw_fault = true;
      failed = true;
    }
    return ok;
  }

  bool sync_dev() {
    if (hw_fault || failed) return false;
    if (plan_.sync(dev) != BM_SUCCESS) {
      set_err("bm_thread_sync failed");
      hw_fault = true;
      failed = true;
      return false;
    }
    return true;
  }

  void maybe_dump_hidden(const char* tag, bm_device_mem_t buf, int row_idx = 0) {
    if (dump_hidden_dir.empty()) return;
    if (plan_.sync(dev) != BM_SUCCESS) return;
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
    const size_t rec_b = size_t(kNumLinear + (grouped_states ? kLinearPerStage : 1)) * kRecElems * 2u;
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
  int choose_kv_target(int req, int cap_max) const {
    // Match exact compiled windows first, including the +256 stages.
    for (int w : stage_wins[0]) {
      if (w >= req && w <= cap_max) return w;
    }
    int target = std::max(initial_kv_cap(), 2304);
    while (target < req && target < cap_max)
      target = target >= cap_max / 2 ? cap_max : target * 2;
    return std::max(target, req);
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
    sl.kv_pages = 0;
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
    // Each wide CB graph takes the three recurrent states as one IO tag.
    // Give each layer its own ping-pong lane. They run the same GDN lengths
    // and thus swap the same number of times before the next decode.
    const int lanes = grouped_states ? kLinearPerStage : 1;
    auto allocate_states = [&](bm_device_mem_t* mem, void** ptr) {
      bm_device_mem_t bank{};
      void* base = nullptr;
      constexpr size_t bytes = kRecElems * 2u;
      if (!alloc_mapped_raw(sl.slot_mapped, &bank, &base, lanes * bytes, true)) return false;
      for (int j = 0; j < lanes; ++j) {
        mem[j] = lanes == 1 ? bank : view_mem(bank, j * bytes, bytes);
        ptr[j] = static_cast<uint8_t*>(base) + j * bytes;
      }
      return true;
    };
    for (int i = 0; ok && i < kNumLinear; i += lanes)
      ok = allocate_states(sl.rec_buf + i, sl.rec_vaddr + i);
    if (ok) ok = allocate_states(sl.pf_rec_tmp, sl.pf_rec_tmp_vaddr);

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
    sl.kv_pages = 0;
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
    std::swap(kv_pages, sl.kv_pages);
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
    for (int i = 0; i < kNumLinear; ++i) {
      if (!flush_cached(rec_buf[i], kRecElems * 2u)) return false;
    }
    const int z_rows = std::min(kv_cap, std::max(length, initial_kv_cap()));
    if (z_rows > 0) {
      if (!zero_kv_range(hk_buf, hv_buf, 0, z_rows)) return false;
      kv_zeroed_end = std::max(kv_zeroed_end, z_rows);
    }
    kv_pages = 0;
    length = 0;
    max_pos = -1;
    conv_bank = 0;
    return true;
  }

  // --- Pre-interleaved W4BF16 expert scales (0x4100, scale) for packed MoE ---
  bool init_packed_expert_scales() {
    if (!has_batched_pf || !exp_mlp_packed_scales) return true;
    return pack_scales("CV_Q36M_PACKED_SCALES", pool, owned_mems,
                       [this](auto* mem, void** ptr, size_t bytes, bool cached) {
                         return alloc_mapped(mem, ptr, bytes, cached);
                       });
  }


  // Split-K uses four logical heads. Full 4096-token pages can be read
  // with one contiguous 1 MiB DMA per core. Keep the open tail in token
  // order so pre-attention writes K and V exactly as on the original model.
  int packed_pages(int stage) const {
    return kv_pack ? cv84x6::q36m::packed_kv_pages(stage) : 0;
  }

  bool set_kv_pages(int want) {
    if (want == kv_pages) return true;
    constexpr int rows = cv84x6::q36m::kPageRows;
    constexpr size_t page = size_t(rows) * kKvRowBytes;
    const int end = std::max(want, kv_pages);
    const auto* net = want > kv_pages ? kv_pack : kv_unpack;
    if (!net || want < 0 || end > length / rows || end > kv_cap / rows) {
      set_err("Invalid Split-K prefix");
      return false;
    }
    // In-place conversion never touches a partial page. A failed launch
    // or fence latches the hardware fault before the slot can be reused.
    for (int lo = std::min(want, kv_pages); lo < end;) {
      int stage = 4;
      while ((1 << stage) > end - lo) --stage;
      const auto& st = net->stages[stage];
      static_assert(kNumStages % 2 == 0);
      for (int s = 0; s < kNumStages; s += 2) {
        bm_tensor_t in[4], out[4];
        for (int j = 0; j < 4; ++j) {
          auto mem = view_mem(j % 2 ? hv_buf[s + j/2] : hk_buf[s + j/2], page * lo,
                              page * (1 << stage));
          in[j] = make_t(mem, BM_BFLOAT16, st.input_shapes[j]);
          out[j] = make_t(mem, BM_BFLOAT16, st.output_shapes[j]);
        }
        if (!launch(net, in, out)) return false;
      }
      lo += 1 << stage;
    }
    if (!sync_dev()) return false;
    kv_pages = want;
    return true;
  }

#if defined(__aarch64__)
  // There are at most eight summands per row. Hoist the weights and
  // specialize each inner loop without reassociating the FP32 FMAs.
  template <int Count>
  static void reduce_token(const uint16_t* const* from, const float* weights,
                           bool first, bool last, float* sum, uint16_t* dst) {
    float32x4_t factors[Count];
    for (int j = 0; j < Count; ++j) factors[j] = vdupq_n_f32(weights[j]);
    for (int h = 0; h < kHidden; h += 16) {
      float32x4_t acc[4];
      if (!first) {
        for (int k = 0; k < 4; ++k) acc[k] = vld1q_f32(sum + h + 4*k);
      }
#pragma GCC unroll 8
      for (int j = 0; j < Count; ++j) {
        const auto a = vld1q_u16(from[j] + h);
        const auto b = vld1q_u16(from[j] + h + 8);
        const float32x4_t x[] = {
            vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(a), 16)),
            vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(a), 16)),
            vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(b), 16)),
            vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(b), 16)),
        };
        for (int k = 0; k < 4; ++k)
          acc[k] = first && j == 0 ? vmulq_f32(x[k], factors[j])
                                   : vmlaq_f32(acc[k], x[k], factors[j]);
      }
      if (last) {
        for (int k = 0; k < 4; ++k)
          vst1_u16(dst + h + 4*k, cv84x6::q36m::f32x4_to_bf16x4_tpu(acc[k]));
      } else {
        for (int k = 0; k < 4; ++k) vst1q_f32(sum + h + 4*k, acc[k]);
      }
    }
  }
#endif

  static void reduce_row(int count, const uint16_t* const* inputs, const float* weights,
                         bool first, bool last, float* sum, uint16_t* out) {
#if defined(__aarch64__)
    static_assert(kTopK == 8);
    static constexpr decltype(&reduce_token<1>) reduce[] = {
        reduce_token<1>, reduce_token<2>, reduce_token<3>, reduce_token<4>,
        reduce_token<5>, reduce_token<6>, reduce_token<7>, reduce_token<8>};
    reduce[count - 1](inputs, weights, first, last, sum, out);
#else
    cv84x6::reduce_expert_row<kHidden>(count, inputs, weights, first, last, sum, out);
#endif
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

  int pick_pf_fa_slice(int rem_valid, int rem_buf, int total_kv) const {
    return cv84x6::q36m::select_prefill_fa(pf_fa_configs, rem_valid, rem_buf, total_kv);
  }

  bool can_tile_causal_fa(int valid_L, int pad_L, int total_kv) const {
    if (valid_L == pad_L && pick_pf_fa_causal_stage(pad_L, total_kv) >= 0) return true;
    if (!pf_fa_net || pf_fa_configs.empty()) return false;
    const int buf_limit = std::max(pad_L, pf_max_len);
    int off = 0;
    while (off < valid_L) {
      const int st = pick_pf_fa_slice(valid_L - off, buf_limit - off, total_kv);
      if (st < 0) return false;
      const int mq = pf_fa_configs[size_t(st)].mq;
      const int step = std::min(mq, valid_L - off);
      if (step <= 0) return false;
      off += step;
    }
    return true;
  }

  bool read_gather_stages() {
    const auto* net = pf_row_gather_net;
    if (!net) return true;
    if (net->is_dynamic || net->addr_mode != ADDR_MODE_IO_TAG || net->stage_num <= 0 ||
        net->input_num != 2 || net->output_num != 1 || net->input_dtypes[0] != BM_BFLOAT16 ||
        net->input_dtypes[1] != BM_INT32 || net->output_dtypes[0] != BM_BFLOAT16)
      return false;
    // Preserve native stage indices. Imported stage order need not be sorted.
    for (int i = 0; i < net->stage_num; ++i) {
      const auto& stage = net->stages[i];
      const int rows = stage.input_shapes[1].dims[0];
      if (rows <= 0 || !matches(stage.input_shapes[1], {rows}) ||
          !matches(stage.output_shapes[0], {rows, kHidden})) return false;
      const int limit = pf_exp_dense ? 8192 : exp_bank_rows;
      if (rows <= limit && matches(stage.input_shapes[0], {pf_max_len, kHidden}))
        pf_row_gather_max = std::max(pf_row_gather_max, rows);
    }
    exp_bank_rows = std::max(exp_bank_rows, pf_row_gather_max);
    return true;
  }

  int pick_pf_row_gather_stage(int rows) const {
    int best = -1;
    int best_r = pf_row_gather_max + 1;
    for (int i = 0; i < pf_row_gather_net->stage_num; ++i) {
      const auto& stage = pf_row_gather_net->stages[i];
      const int r = stage.input_shapes[1].dims[0];
      if (r >= rows && r < best_r && matches(stage.input_shapes[0], {pf_max_len, kHidden})) {
        best_r = r;
        best = i;
      }
    }
    return best;
  }

  // --- LM Head ---
  bool launch_lm_head(bm_device_mem_t hidden) {
    return project(hidden, [this](auto net, auto in, auto out) { return launch(net, in, out); });
  }

  // --- Even/Odd Split-K Decode mask updater (0 or 2 bytes per step!) ---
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
    if (!ensure_kv_capacity_and_zero(win) || !set_kv_pages(packed_pages(st_idx))) return false;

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

  static bool matches(const bm_shape_t& shape, std::initializer_list<int> dims) {
    return shape.num_dims == int(dims.size()) && std::equal(dims.begin(), dims.end(), shape.dims);
  }

  bool valid_kv_graphs() const {
    const auto& windows = cv84x6::q36m::kPageWindows;
    if (!splitk_decode) return false;
    for (const auto& sizes : stage_wins)
      if (!std::equal(windows.begin(), windows.end(), sizes.begin(), sizes.end())) return false;
    for (auto* net : {kv_pack, kv_unpack}) {
      if (!net || net->input_num != 4 || net->output_num != 4 || net->is_dynamic ||
          net->stage_num != 5 || net->addr_mode != ADDR_MODE_IO_TAG) return false;
      for (int i = 0; i < net->stage_num; ++i) {
        const auto& st = net->stages[i];
        const auto shape = {1 << i, cv84x6::q36m::kPageRows, 512};
        for (int j = 0; j < 4; ++j) {
          if (net->input_dtypes[j] != BM_BFLOAT16 || net->output_dtypes[j] != BM_BFLOAT16 ||
              !matches(st.input_shapes[j], shape) || !matches(st.output_shapes[j], shape))
            return false;
        }
      }
    }
    return true;
  }

  // Legacy graphs require a pre-interleaved scale block per expert.
  // The two-view graphs read the three W4 and BF16 banks in place from
  // the decode coefficients. Validate every stage before planning any jobs.
  bool read_expert_stages(int width) {
    const auto* net = pf_experts[width];
    if (!net) return true;
    if (width > 4 && exp_mlp_packed_scales) return false;
    const int stride = exp_mlp_packed_scales ? 4 : 2;
    if (net->input_num != 1 + stride * width || net->output_num != 1 || net->is_dynamic ||
        net->addr_mode != ADDR_MODE_IO_TAG || net->stage_num <= 0 ||
        net->input_dtypes[0] != BM_BFLOAT16 || net->output_dtypes[0] != BM_BFLOAT16)
      return false;
    auto& sizes = pf_exp_sizes[width];
    for (int s = 0; s < net->stage_num; ++s) {
      const auto& stage = net->stages[s];
      const auto& x = stage.input_shapes[0];
      if (x.num_dims != 3 || x.dims[0] != width || x.dims[2] != kHidden) return false;
      const int rows = x.dims[1];
      if (rows <= 0 || rows > exp_bank_rows / width || (!sizes.empty() && rows <= sizes.back()) ||
          !matches(stage.output_shapes[0], {width, rows, kHidden})) return false;
      for (int j = 1; j < net->input_num; j += stride) {
        const auto* dt = net->input_dtypes + j;
        const auto* w = stage.input_shapes + j;
        if (exp_mlp_packed_scales) {
          if (dt[0] != BM_UINT8 || dt[1] != BM_UINT8 || dt[2] != BM_UINT8 || dt[3] != BM_BFLOAT16 ||
              !matches(w[0], {512, 1024}) || !matches(w[1], {512, 1024}) ||
              !matches(w[2], {2048, 256}) || !matches(w[3], {3, 16384})) return false;
        } else if (dt[0] != BM_UINT8 || dt[1] != BM_BFLOAT16 ||
                   !matches(w[0], {517, 512, 1024}) || !matches(w[1], {25281, 8192})) {
          return false;
        }
      }
      sizes.push_back(rows);
    }
    return true;
  }

  static bool valid_segment(const bm_net_info_t* net, int batch, int stage, bool merged) {
    // The combined graph takes RoPE inputs and emits Q, gate and two KV
    // outputs per slot. At B=4 it consumes all 26 independent IO tags.
    if (merged && batch > 4) return false;
    const bool grouped = batch > 4 || merged;
    const int prefix = stage == 0 || grouped ? 1 : 3;
    const int stride = grouped ? 2 : 4;
    if (!net || net->is_dynamic || net->addr_mode != ADDR_MODE_IO_TAG ||
        net->stage_num != 1 || batch < 2 || batch > kMaxDecodeBatch ||
        net->input_num != prefix + stride*batch + (merged ? 2 : 0) ||
        net->output_num != 1 + batch + (merged ? 2 + 2*batch : 0)) return false;
    for (int i = 0; i < net->input_num; ++i)
      if (net->input_dtypes[i] != BM_BFLOAT16) return false;
    for (int i = 0; i < net->output_num; ++i)
      if (net->output_dtypes[i] != BM_BFLOAT16) return false;
    const auto& st = net->stages[0];
    if (merged) {
      for (int i = net->input_num-2; i < net->input_num; ++i)
        if (!matches(st.input_shapes[i], {1,batch,1,kRopeDim})) return false;
      auto* pre = st.output_shapes + batch + 1;
      if (!matches(pre[0], {1,batch,kQHeads,kHeadDim}) || !matches(pre[1], {1,batch,kQDim}))
        return false;
      for (int i = 0; i < batch*2; ++i)
        if (!matches(pre[2+i], {1,1,kKvHeads,kHeadDim})) return false;
    }
    const int rows = grouped && stage ? 5*batch : batch;
    if (!matches(st.input_shapes[0], {1,rows,kHidden}) ||
        !matches(st.output_shapes[0], {1,batch,kHidden})) return false;
    for (int i = 1; i < prefix; ++i)
      if (!matches(st.input_shapes[i], {1,batch,kQDim})) return false;
    for (int i = 0; i < batch; ++i) {
      const auto* row = st.input_shapes + prefix + stride*i;
      if (!matches(row[0], {kLinearPerStage,kConvK,kConvDim}) ||
          !matches(st.output_shapes[1+i], {kLinearPerStage,kConvK,kConvDim})) return false;
      for (int l = 1; l < stride; ++l)
        if (!matches(row[l], {grouped ? kLinearPerStage : 1,32,128,128})) return false;
    }
    return true;
  }

  bool valid_fa_shapes(const bm_net_info_t* net, int n) const {
    for (int j = 0; j < net->input_num; ++j)
      if (net->input_dtypes[j] != BM_BFLOAT16) return false;
    for (int i = 0; i < net->stage_num; ++i) {
      const auto& st = net->stages[i];
      const int win = stage_wins[0][i];
      if (!matches(st.input_shapes[0], {1,n,kQHeads,kHeadDim}) ||
          !matches(st.output_shapes[0], {1,n,kQDim})) return false;
      if (n > kSmallFa) {
        if (!matches(st.input_shapes[1], {1,n,1,win/2}) ||
            !matches(st.input_shapes[2], {1,n,kKvHeads,kHeadDim}) ||
            !matches(st.input_shapes[3], {1,n,kKvHeads,kHeadDim}) ||
            !matches(st.input_shapes[4], {1,n,1})) return false;
        for (int j = 5; j < 5 + 2*n; ++j)
          if (!matches(st.input_shapes[j], {1,win,kKvHeads,kHeadDim})) return false;
        continue;
      }
      for (int j = 0; j < n; ++j) {
        const auto* row = st.input_shapes + 1 + 6*j;
        if (!matches(row[0], {1,win,kKvHeads,kHeadDim}) ||
            !matches(row[1], {1,win,kKvHeads,kHeadDim}) ||
            !matches(row[2], {1,1,1,win/2}) ||
            !matches(row[3], {1,1,kKvHeads,kHeadDim}) ||
            !matches(row[4], {1,1,kKvHeads,kHeadDim}) ||
            !matches(row[5], {1,1,1})) return false;
      }
    }
    return true;
  }

  // The active slot lives outside the map. Park it in slot 0 before borrowing
  // descriptors so that KV growth cannot invalidate a submitted row.
  bool step_batch(const int32_t* ids, const int32_t* tokens, int count, int32_t* result) {
    if (failed || !ids || !tokens || !result || count < 1 || count > max_batch || !cb_fa[1]) return false;
    SessionSlot* rows[kMaxDecodeBatch]{};
    for (int i = 0; i < count; ++i) {
      const auto it = slots.find(ids[i]);
      if (ids[i] <= 0 || it == slots.end() || tokens[i] < 0 || tokens[i] >= vocab_size) return false;
      for (int j = 0; j < i; ++j) if (ids[i] == ids[j]) return false;
      rows[i] = it->second.get();
    }
    if (count == 1) {
      return select_session(ids[0]) && decode_one(tokens[0], nullptr, nullptr, true, result, nullptr);
    }
    // Each supported layout has at most one unused row. A padded row must
    // never alias a real slot, including when a batch shrinks after EOS.
    const int batch = cb[count].lm ? count : count + 1;
    if (batch > max_batch || !cb[batch].lm) return false;
    const auto& nets = cb[batch];
    bool fuse = batch == count && nets.segment[0];
    int stages[kMaxDecodeBatch]{};
    int source[kMaxDecodeBatch]{};
    // The selected slot's descriptor is parked in the engine. Return it
    // before inspecting lengths, then keep equal Split-K windows adjacent.
    // Only the row descriptors move. KV and recurrent state stay in place.
    if (!select_session(0)) return false;
    for (int i = 0; i < count; ++i) {
      auto* row = rows[i];
      if (row->length >= capacity) return false;
      const int stage = pick_decode_stage(0, row->length + 1);
      if (stage < 0) return false;
      int j = i;
      while (cb_fa[2] && j > 0 && stages[j-1] > stage) {
        stages[j] = stages[j-1];
        source[j] = source[j-1];
        rows[j] = rows[j-1];
        --j;
      }
      stages[j] = stage;
      source[j] = i;
      rows[j] = row;
    }
    // Each independently tagged mask must start at an aligned address.
    // A 64-byte displacement can stall a mixed 64/256-window batch.
    // Only the wide graph binds the whole group as one contiguous tensor.
    const bool wide = batch > kSmallFa && cb_fa[batch];
    const size_t stride = align_4k(max_stage_win);
    const size_t current_offset = max_batch * stride;
    int groups[kMaxDecodeBatch]{};
    for (int i = 0; i < count;) {
      int n = 1;
      while (i+n < count && (n < kSmallFa || wide) && cb_fa[n+1] &&
             stages[i+n] == stages[i]) ++n;
      groups[i] = n;
      i += n;
    }
    int start = 0;
    for (int i = 0; i < count; ++i) {
      if (groups[i]) start = i;
      if (!select_session(ids[source[i]])) return false;
      const int win = stage_wins[0][stages[i]];
      if (!ensure_kv_capacity_and_zero(win) || !set_kv_pages(packed_pages(stages[i])))
        return false;
      embed.lookup_bf16(tokens[source[i]], static_cast<uint16_t*>(pf_x_vaddr[0]) + i * kHidden);
      mrope.compute_1d_bf16(max_pos + 1, static_cast<uint16_t*>(pf_cos_vaddr) + i * kRopeDim,
                            static_cast<uint16_t*>(pf_sin_vaddr) + i * kRopeDim);
      auto* masks = static_cast<uint16_t*>(cb_mask_ptr);
      const bool contiguous = groups[start] > kSmallFa;
      const size_t offset = contiguous ? start * stride + (i - start) * win : i * stride;
      fill_splitk_mask_half_bf16(masks + offset / 2, win, length);
      if (contiguous)
        masks[current_offset / 2 + i - start] = length & 1 ? f32_to_bf16(-10000.0f) : 0;
    }
    if (!select_session(0)) return false;
    constexpr size_t conv_bytes = kConvDim * kConvK * 2u;
    constexpr size_t att_bytes = kQDim * 2u;
    constexpr size_t state_bytes = kRecElems * 2u;
    // A partially completed prefill can have left the lanes in different
    // banks. In that case bind the individual states to the per-layer graphs.
    if (fuse && (batch > 4 || nets.includes_pre)) {
      for (int i = 0; i < count; ++i) {
        const auto* rec = rows[i]->rec_buf;
        for (int l = 0; l < kNumLinear; l += kLinearPerStage)
          for (int j = 1; j < kLinearPerStage; ++j)
            if (rec[l+j].u.device.device_addr != rec[l].u.device.device_addr + j * state_bytes)
              fuse = false;
      }
    }
    const bool merged = fuse && nets.includes_pre;
    const bool grouped = fuse && (batch > 4 || nets.includes_pre);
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
      bm_tensor_t ins[kBatchInputs], outs[kBatchOutputs];
      for (int i = 0; i < net->input_num; ++i)
        ins[i] = make_t(in[i], net->input_dtypes[i], st.input_shapes[i]);
      for (int i = 0; i < net->output_num; ++i)
        outs[i] = make_t(out[i], net->output_dtypes[i], st.output_shapes[i]);
      return launch(net, ins, outs);
    };
    // Pre may be a separate network or the end of a segment. In both
    // cases the current K/V rows go directly into the session buffers.
    auto bind_pre = [&](int s, bm_device_mem_t gate, bm_device_mem_t* dst) {
      dst[0] = pf_q_buf;
      dst[1] = gate;
      for (int i = 0; i < batch; ++i) {
        auto* r = rows[i];
        const size_t offset = r ? size_t(r->length) * kKvRowBytes : 0;
        dst[2+i*2] = r ? view_mem(r->hk_buf[s], offset, kKvRowBytes) : pf_k_tmp_buf;
        dst[3+i*2] = r ? view_mem(r->hv_buf[s], offset, kKvRowBytes) : pf_v_tmp_buf;
      }
      if (wide) {
        // The prefill scratch is idle. Leave row zero for possible
        // padding. Keep the session writes above for subsequent steps.
        dst[2+2*batch] = view_mem(pf_k_tmp_buf, kKvRowBytes, batch * kKvRowBytes);
        dst[3+2*batch] = view_mem(pf_v_tmp_buf, kKvRowBytes, batch * kKvRowBytes);
      }
    };
    int cur = 0;
    for (int lid = 0; lid < kNumLayers; ++lid) {
      const int s = lid / 4;
      bm_device_mem_t in[kBatchInputs] = {pf_x_buf[cur]};
      bm_device_mem_t out[kBatchOutputs] = {pf_x_buf[1 - cur]};
      if (fuse && lid % 4 == 0) {
        // After the first segment, consume the previous attention output
        // and its residual before the three recurrent layers. The history
        // for one stage already occupies a contiguous bank in each slot.
        int k = 1;
        if (s && !grouped) {
          in[k++] = pf_fa_out_buf;
          in[k++] = pf_gate_buf;
        }
        for (int i = 0; i < count; ++i) {
          const auto* r = rows[i];
          in[k++] = r->conv_stage_buf[r->conv_bank][s];
          const auto* rec = r->rec_buf + kLinearPerStage*s;
          if (grouped)
            in[k++] = view_mem(rec[0], 0, kLinearPerStage * state_bytes);
          else
            for (int j = 0; j < kLinearPerStage; ++j) in[k++] = rec[j];
          out[i+1] = r->conv_stage_buf[1-r->conv_bank][s];
        }
        if (merged) {
          in[k++] = pf_cos_buf;
          in[k++] = pf_sin_buf;
          const size_t bytes = batch * att_bytes;
          auto gate = view_mem(out[0], batch * kHidden * 2u + bytes, bytes);
          bind_pre(s, gate, out + 1 + batch);
        }
        if (!run(nets.segment[s], 0, in, out)) return false;
        lid += kLinearPerStage - 1;
        cur = 1 - cur;
        continue;
      }
      // TopK is consumed inside each graph. Reuse the aligned scratch base:
      // a 64-byte offset on this IO tag stalls the next GDN on CV84X6.
      const auto routes = view_mem(pf_tk_idx_buf, 0, kMaxDecodeBatch * kTopK * sizeof(int32_t));
      if (lid % 4 != 3) {
        const int l = 3 * s + lid % 4;
        for (int i = 0; i < batch; ++i) {
          auto* r = rows[i];
          in[1 + i*2] = r ? r->conv_buf[r->conv_bank][l] : view_mem(cb_pad, 0, conv_bytes);
          in[2 + i*2] = r ? r->rec_buf[l] : view_mem(cb_pad, 2 * conv_bytes, kRecElems * 2u);
          out[1 + i] = r ? r->conv_buf[1 - r->conv_bank][l] : view_mem(cb_pad, conv_bytes, conv_bytes);
        }
        // At B=8, 17 inputs + 9 outputs use every CV84X6 IO tag. The
        // internal TopK results have no external consumer on this graph.
        if (nets.layers[lid]->output_num == batch + 2) out[batch + 1] = routes;
        if (!run(nets.layers[lid], 0, in, out)) return false;
      } else {
        // Pack [residual | attention | gate] directly into the live hidden
        // buffer. Its prefill allocation holds at least 80 hidden rows.
        const size_t offset = batch * kHidden * 2u, bytes = batch * att_bytes;
        auto att = grouped ? view_mem(in[0], offset, bytes) : pf_fa_out_buf;
        auto gate = grouped ? view_mem(in[0], offset + bytes, bytes) : pf_gate_buf;
        bm_device_mem_t pre_in[] = {in[0], pf_cos_buf, pf_sin_buf};
        bm_device_mem_t pre_out[kBatchOutputs];
        bind_pre(s, gate, pre_out);
        if (!merged && !run(nets.pre[s], 0, pre_in, pre_out)) return false;
        // Consecutive queries and outputs are contiguous. Never pad or
        // reorder a KV history to fit a neighbour's stage. Heterogeneous
        // windows and legacy volumes fall back to the one-row graph.
        for (int i = 0; i < count;) {
          const int n = groups[i];
          const int win = stage_wins[0][stages[i]];
          bm_device_mem_t fa_in[kBatchInputs];
          fa_in[0] = view_mem(pf_q_buf, i * att_bytes, n * att_bytes);
          if (n > kSmallFa) {
            fa_in[1] = view_mem(cb_mask, i * stride, n * win);
            fa_in[2] = view_mem(pre_out[2+2*batch], i * kKvRowBytes, n * kKvRowBytes);
            fa_in[3] = view_mem(pre_out[3+2*batch], i * kKvRowBytes, n * kKvRowBytes);
            fa_in[4] = view_mem(cb_mask, current_offset, n * 2u);
          }
          for (int j = 0; j < n; ++j) {
            const int row = i + j;
            const auto* r = rows[row];
            auto* slot = fa_in + (n > kSmallFa ? 5 + 2*j : 1 + 6*j);
            slot[0] = r->hk_buf[s];
            slot[1] = r->hv_buf[s];
            if (n > kSmallFa) continue;
            slot[2] = view_mem(cb_mask, row * stride, win);
            slot[3] = pre_out[2+row*2];
            slot[4] = pre_out[3+row*2];
            slot[5] = (r->length & 1) ? dec_cur_mask_neg_buf : dec_cur_mask_zero_buf;
          }
          auto fa_out = view_mem(att, i * att_bytes, n * att_bytes);
          if (!run(cb_fa[n], stages[i], fa_in, &fa_out)) return false;
          i += n;
        }
        // Keep the residual live until the next segment. The last post
        // has no following GDN and feeds the LM head as usual.
        if (fuse && s + 1 < kNumStages) continue;
        in[1] = att;
        in[2] = gate;
        out[1] = routes;
        if (!run(nets.layers[lid], 0, in, out)) return false;
      }
      cur = 1 - cur;
    }
    bm_device_mem_t lm_out[cv84x6::kMaxCores + 2];
    std::copy_n(lm_out_buf, shards, lm_out);
    lm_out[shards] = lm_am_val_dev;
    lm_out[shards + 1] = lm_am_idx_dev;
    if (!run(nets.lm, 0, &pf_x_buf[cur], lm_out) || !sync_dev()) return false;
    float vals[kMaxDecodeBatch * cv84x6::kMaxCores];
    int32_t indices[kMaxDecodeBatch * cv84x6::kMaxCores];
    if (!read_cached(lm_am_val_dev, lm_am_val_vaddr, vals, winner_bytes(count)) ||
        !read_cached(lm_am_idx_dev, lm_am_idx_vaddr, indices, winner_bytes(count))) {
      failed = true;  // Recurrent state was mutated in place. Do not retry this token.
      return false;
    }
    for (int i = 0; i < count; ++i) {
      result[source[i]] = winner(vals, indices, i);
      rows[i]->conv_bank ^= 1;
      ++rows[i]->length;
      ++rows[i]->max_pos;
    }
    return true;
  }

  // --- Batched static Prefill ---
  std::vector<cv84x6::shifted::PfChunk> plan_pf_chunks(int total_count, int start_pos) const {
    if (!has_batched_pf) return {};
    const char* pad = std::getenv("CV_Q36M_PF_PAD_SINGLE");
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

    using cv84x6::q36m::ExpJob;
    using cv84x6::q36m::ExpSlice;
    using Wave = cv84x6::q36m::ExpertWave;
    std::vector<Wave> waves;
    std::vector<ExpJob> jobs;
    const int* hit_tok = nullptr;

    const bool use_tpu_gath_all = (tpu_row_gather_mode == 2 && pf_row_gather_max);
    const bool use_tpu_gath_w0 = (tpu_row_gather_mode == 1 && pf_row_gather_max);
    const int rg_max_rows = vL <= 512 ? std::min(pf_row_gather_max, 5120) : pf_row_gather_max;

    auto run_plan = [&]() -> bool {
      hit_tok = routing.group(vL, pf_tk_idx_vaddr, pf_tk_w_vaddr, idx_is_i32, idx_is_f32, w_is_f32);
      const auto& exp_cnt = routing.count;
      const auto& exp_off = routing.offset;
      const int n_stages = static_cast<int>(pf_exp_sizes[1].size());
      std::vector<std::vector<ExpSlice>> buckets(static_cast<size_t>(n_stages));
      for (int e = 0; e < kNumExperts; ++e) {
        const int c = exp_cnt[e];
        if (c <= 0) continue;
        int pos = 0;
        while (pos < c) {
          const int chunk = std::min(c - pos, pf_exp_max_len);
          const int st = cv84x6::q36m::expert_stage(pf_exp_sizes[1], chunk, pf_exp_dense);
          if (st < 0) return false;
          buckets[size_t(st)].push_back(ExpSlice{e, exp_off[e] + pos, chunk, 0});
          pos += chunk;
        }
      }

      if (pf_exp_dense) {
        std::vector<ExpSlice> order;
        order.reserve(kNumExperts);
        for (auto it = buckets.rbegin(); it != buckets.rend(); ++it)
          order.insert(order.end(), it->begin(), it->end());
        jobs = cv84x6::q36m::expert_jobs(order, pf_exp_sizes, expert_index);
        if (jobs.empty() && !order.empty()) return false;
      } else {
        // Legacy graphs group only equal power-of-two strides.
        for (int st = n_stages - 1; st >= 0; --st) {
          const auto& bucket = buckets[st];
          if (bucket.empty()) continue;
          const int rows = pf_exp_sizes[1][st];
          size_t first = 0;
          for (int width : {4, 2, 1}) {
            const auto& sizes = pf_exp_sizes[width];
            const auto it = std::find(sizes.begin(), sizes.end(), rows);
            if (it == sizes.end()) continue;
            while (first + width <= bucket.size()) {
              ExpJob job{};
              job.count = width;
              job.st_idx = static_cast<int>(it - sizes.begin());
              job.M = rows;
              std::copy_n(bucket.begin() + first, width, job.sl);
              first += width;
              jobs.push_back(job);
            }
          }
          if (first != bucket.size()) return false;
        }
      }

      constexpr int kMaxWaveJobs = 96;
      if (!jobs.empty()) {
        // Fill the TPU gather bank for dense graphs. At 1K, splitting
        // the last wave allows the CPU to start reducing a little sooner.
        // Keep the legacy and CPU-gather schedules unchanged.
        const bool full_bank = pf_exp_dense && use_tpu_gath_all;
        const bool small_tail = !full_bank || (vL > 512 && vL <= 1024);
        Wave cur;
        for (const auto& job : jobs) {
          const int need = job.count * job.M;
          const int max_bank = (use_tpu_gath_all || (use_tpu_gath_w0 && waves.empty()))
                                   ? rg_max_rows
                                   : exp_bank_rows;
          const int cap_rows = !full_bank && waves.empty() ? std::min(max_bank, 512) : max_bank;
          if (!cur.jobs.empty() &&
              (cur.used_rows + need > cap_rows || static_cast<int>(cur.jobs.size()) >= kMaxWaveJobs)) {
            waves.push_back(std::move(cur));
            cur = Wave{};
          }
          cur.append(job);
        }
        if (!cur.jobs.empty()) waves.push_back(std::move(cur));

        if (small_tail && waves.size() >= 2 && waves.back().used_rows > 512 &&
            waves.back().jobs.size() > 2) {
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
            for (size_t ji = keep_n; ji < last.jobs.size(); ++ji) tail_w.append(last.jobs[ji]);
            std::vector<ExpJob> kept(last.jobs.begin(), last.jobs.begin() + ptrdiff_t(keep_n));
            last = Wave{};
            for (const auto& jb : kept) last.append(jb);
            waves.push_back(std::move(tail_w));
          }
        }

        for (size_t wi = 0; wi < waves.size(); ++wi) {
          if (full_bank) waves[wi].repack(pf_exp_sizes, rg_max_rows, expert_index);
          const bool want_tpu_rg = use_tpu_gath_all || (use_tpu_gath_w0 && wi == 0);
          if (want_tpu_rg && waves[wi].used_rows <= rg_max_rows) {
            const int st = pick_pf_row_gather_stage(waves[wi].used_rows);
            if (st >= 0) {
              waves[wi].tpu_gather_st = st;
              waves[wi].tpu_gather_R = pf_row_gather_net->stages[st].input_shapes[1].dims[0];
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
    const int cpu_nt = (moe_async_launch && pool.num_threads >= 8)
                           ? pool.num_threads - (pf_exp_dense ? 1 : 2)
                           : pool.num_threads;

    if (waves.empty()) {
      std::memset(dst_acc, 0, mm_valid_bytes);
      cpu_dsb_sy();
    } else {
      static_assert(kHidden == kExpertHidden && kNumExperts == 256);
      auto submit = [&](const bm_net_info_t* net, const bm_tensor_t* in, bm_tensor_t* out) {
        return launch(net, in, out);
      };
      auto reduce_wave = [&](const Wave& wv, int bank) -> bool {
        // The launch worker has fenced this bank. Each CPU invalidates
        // disjoint whole rows (4 KiB), then joins before the first read.
        constexpr unsigned row_bytes = kHidden * 2;
        const int nt = pf_exp_dense && wv.used_rows >= 256 ? std::min(6, cpu_nt) : 1;
        std::atomic<bool> failed_inv{false};
        pool.run_n(nt, [&](int tid, int count) {
          const unsigned start = wv.used_rows * tid / count;
          const unsigned end = wv.used_rows * (tid + 1) / count;
          if (bm_mem_invalidate_partial_device_mem(dev, &pf_exp_y_buf[bank], start * row_bytes,
                                                   (end - start) * row_bytes) != BM_SUCCESS)
            failed_inv.store(true, std::memory_order_relaxed);
        });
        if (failed_inv.load(std::memory_order_relaxed)) return false;
        return routing.reduce<kHidden, reduce_row>(wv, vL,
            static_cast<const uint16_t*>(pf_exp_y_vaddr[bank]), acc_ptr, dst_acc, pool, cpu_nt);
      };

      auto fence = [&](bool offloaded) {
        // Even a partial submission may have left a gather in flight.
        if (offloaded || failed || hw_fault) return plan_.sync(dev) == BM_SUCCESS;
        return sync_dev();
      };
      if (!run_waves(lid, vL, waves, hit_tok, submit, reduce_wave, fence)) return false;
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
      const int lane = grouped_states ? (lin_idx % kLinearPerStage) : 0;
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
            make_t(pf_rec_tmp[lane], gnet->output_dtypes[1], gst.output_shapes[1]),
        };
        if (!launch(gnet, gins, gouts)) return false;
        std::swap(rec_buf[lin_idx], pf_rec_tmp[lane]);
        std::swap(rec_vaddr[lin_idx], pf_rec_tmp_vaddr[lane]);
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
        const int mq = pf_fa_configs[size_t(fa_st)].mq;
        const int mk = pf_fa_configs[size_t(fa_st)].mk;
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

    // 2) Fast path: M-tiled causal FA (`qwen36_pf_fa_causal`, mask_size=128, zero mask transfer)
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

      // A prior layer's MoE fence has retired its attention reads. Submit
      // up to four independent slices, then wait before overwriting any
      // in-flight mask. Each slot tracks its own shape and causal frontier.
      for (size_t begin = 0; begin < fa_slices.size(); begin += pf_fa_masks.size()) {
        if (begin && !sync_dev()) return false;
        const size_t count = std::min(pf_fa_masks.size(), fa_slices.size() - begin);
        bool changed = false;
        for (size_t slot = 0; slot < count; ++slot) {
          const auto& sl = fa_slices[begin + slot];
          auto* dst = static_cast<uint8_t*>(pf_fa_mask_vaddr) + slot * pf_fa_mask_stride;
          auto& mask = pf_fa_masks[slot];
          if (mask_is_f32) {
            changed |= mask.update(reinterpret_cast<float*>(dst), sl.mq, sl.mk,
                                   pos + sl.off, sl.slice_valid, -1.0e9f);
          } else {
            changed |= mask.update(reinterpret_cast<uint16_t*>(dst), sl.mq, sl.mk,
                                   pos + sl.off, sl.slice_valid, bf_neg);
          }
        }
        if (changed) cpu_dsb_sy();
        for (size_t slot = 0; slot < count; ++slot) {
          const auto& sl = fa_slices[begin + slot];
          const auto& fa_s = fa_net->stages[sl.fa_st];
          const size_t mask_bytes = size_t(sl.mq) * sl.mk * mask_elem;
          bm_tensor_t fa_ins[4] = {
              make_t(view_mem(pf_q_buf, size_t(sl.off) * kQDim * 2u, size_t(sl.mq) * kQDim * 2u),
                     fa_net->input_dtypes[0], fa_s.input_shapes[0]),
              make_t(view_mem(hk_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                     fa_net->input_dtypes[1], fa_s.input_shapes[1]),
              make_t(view_mem(hv_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                     fa_net->input_dtypes[2], fa_s.input_shapes[2]),
              make_t(view_mem(pf_fa_mask_buf, slot * pf_fa_mask_stride, mask_bytes),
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
      if (fst >= 0) need_kv = std::max(need_kv, pf_fa_configs[size_t(fst)].mk);
    }
    if (!ensure_kv_capacity_and_zero(need_kv) || !set_kv_pages(0)) return false;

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
        if (fst >= 0) need_kv = std::max(need_kv, pf_fa_configs[size_t(fst)].mk);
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

  // --- Static Multi-Bucket / Legacy Dynamic BF16 Qwen3.5 ViT Forward ---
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
      if (!plan_.launch(rt, vit_net->name, ins, 5, &out0, 1, true, false)) {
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
    if (!plan_.launch(rt, vit_net->name, ins, 4, &out0, 1, true, false)) {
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


};

}  // namespace

extern "C" {

const char* cv_q36m_last_error(void) { return g_last_err.c_str(); }

void* cv_q36m_open(const char* bmodel_path, int dev_id, int eos_id, int capacity) {
  return cv_q36m_open_with_cores(bmodel_path, dev_id, eos_id, capacity, nullptr, 0, 0);
}

void* cv_q36m_open_with_cores(const char* bmodel_path, int dev_id, int eos_id,
                              int capacity, const int* ids, int count, int declared) {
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

  e->dev = cv84x6::open_device(dev_id, e->plan_, {ids, count, declared});
  if (!e->dev) {
    set_err("Cannot open CV84X6 device with requested core_list");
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
  if (!e->plan_.inspect(e->rt, [&](const char* name, const bm_net_info_t*) {
        net_names.emplace(name);
      }, cv84x6::LaunchPlan::Legacy::Vision)) {
    set_err("BModel core count disagrees with core_list, num_core or other graphs");
    return nullptr;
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
  if (!e->setup_lm(kHidden, e->vocab_size, kDefaultVocab)) return nullptr;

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

  // 3) Batched static Prefill networks
  e->pf_gdn_net = opt_net("qwen36_pf_gdn");
  e->pf_res_add_net = opt_net("qwen36_pf_res_add");
  e->pf_fa_causal_net = opt_net("qwen36_pf_fa_causal");
  e->pf_fa_net = opt_net("qwen36_pf_fa");
  e->pf_experts[1] = opt_net("qwen36_pf_expert_mlp");
  for (int width : {2, 4, 8, 12})
    e->pf_experts[width] = opt_net("qwen36_pf_expert_mlp_" + std::to_string(width) + "x");
  e->pf_row_gather_net = opt_net("qwen36_pf_row_gather");

  bool pf_ok = (e->pf_gdn_net && e->pf_res_add_net && e->pf_fa_net && e->pf_experts[1]);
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
      const auto& ws = e->stage_wins[0];
      e->pf_fa_configs.push_back({mq, mk, std::find(ws.begin(), ws.end(), mk) != ws.end()});
      e->pf_fa_max_mq = std::max(e->pf_fa_max_mq, mq);
      e->pf_fa_max_mk = std::max(e->pf_fa_max_mk, mk);
    }
    e->exp_mlp_packed_scales = (e->pf_experts[1]->input_num == 5);
    if (!e->exp_mlp_packed_scales && e->pf_experts[1]->input_num != 3) {
      set_err("Unknown prefill expert graph layout");
      return nullptr;
    }
    {
      for (int width : {1, 2, 4, 8, 12}) {
        if (!e->read_expert_stages(width)) {
          set_err("Invalid expert graph for width " + std::to_string(width));
          return nullptr;
        }
      }
      constexpr int original[] = {16, 32, 64, 128, 256, 512, 1024};
      const auto& sizes = e->pf_exp_sizes[1];
      e->pf_exp_max_len = sizes.back();
      e->pf_exp_dense = sizes.back() == 1024 && sizes.size() > 7 &&
          std::includes(sizes.begin(), sizes.end(), std::begin(original), std::end(original));
      if (e->pf_exp_dense) e->expert_index.build(e->pf_exp_sizes);
    }
    if (!e->read_gather_stages()) {
      set_err("Invalid row gather graph");
      return nullptr;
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
        // Match the compiler's _check_expert_layout. An incorrect gap
        // would give the kernel a valid pointer into the wrong projection.
        constexpr uint64_t kMiB = 1u << 20;
        if (!e->exp_mlp_packed_scales &&
            (gs[j] != ds[j] + 4 * kMiB || uw[j] != ds[j] + 8 * kMiB ||
             dw[j] != ds[j] + 137 * kMiB || gw[j] != ds[j] + 266 * kMiB ||
             us[j] != ds[j] + 395 * kMiB)) {
          set_err(net_name + " invalid expert view offsets");
          return false;
        }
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
    if (!pf_ok) return nullptr;
    e->has_batched_pf = true;
  }

  e->kv_pack = opt_net("qwen36_kv_pack");
  e->kv_unpack = opt_net("qwen36_kv_unpack");
  if ((e->kv_pack || e->kv_unpack) && !e->valid_kv_graphs()) {
    set_err("Incompatible Qwen3.6 KV page graphs or windows");
    return nullptr;
  }

  // Optional static continuous-batching inventory.
  if (const auto* fa = opt_net("qwen36_cb_fa")) {
    if (!e->splitk_decode || !e->has_batched_pf || e->pf_max_len < 80) return nullptr;
    for (int n = 1; n <= kMaxDecodeBatch; ++n) {
      auto* net = n == 1 ? fa : opt_net("qwen36_cb_fa_b" + std::to_string(n));
      if (!net) continue;
      if (net->input_num != (n > kSmallFa ? 5 + 2*n : 1 + 6*n) || net->output_num != 1 || net->is_dynamic ||
          net->stage_num != static_cast<int>(e->stage_wins[0].size()) ||
          net->output_dtypes[0] != BM_BFLOAT16 || !e->valid_fa_shapes(net, n)) {
        set_err("Invalid Qwen3.6 Split-K graph for width " + std::to_string(n));
        return nullptr;
      }
      e->cb_fa[n] = net;
    }
    for (int batch = 2; batch <= kMaxDecodeBatch; ++batch) {
      auto& nets = e->cb[batch];
      const std::string suffix = "_b" + std::to_string(batch);
      if (batch != 2 && batch != 4 && !opt_net("qwen36_lm_head" + suffix)) continue;
      if (batch > e->max_batch + 2) {
        set_err("Missing intermediate Qwen3.6 decode batch before " + suffix);
        return nullptr;
      }
      auto check = [&](const bm_net_info_t* n, int inputs, int outputs) {
        return n && n->input_num == inputs && n->output_num == outputs && n->stage_num == 1 &&
               n->stages[0].input_shapes[0].dims[1] == batch;
      };
      nets.lm = req_net("qwen36_lm_head" + suffix);
      if (!cv84x6::valid_lm_head(nets.lm, batch, kHidden, e->lm_chunk, false, true)) return nullptr;
      for (int s = 0; s < kNumStages; ++s) {
        const auto name = "qwen36_cb_segment_" + std::to_string(s) + suffix;
        nets.segment[s] = opt_net(name);
        if (s == 0 && nets.segment[0])
          nets.includes_pre = nets.segment[0]->output_num == 3 + 3*batch;
        if ((bool(nets.segment[s]) != bool(nets.segment[0])) ||
            (nets.segment[s] && !e->valid_segment(nets.segment[s], batch, s, nets.includes_pre))) {
          set_err("Invalid or incomplete Qwen3.6 segment: " + name);
          return nullptr;
        }
      }
      for (int lid = 0; lid < kNumLayers; ++lid) {
        const auto tag = (lid < 10 ? "0" : "") + std::to_string(lid) + suffix;
        if (lid % 4 == 3) {
          nets.pre[lid/4] = req_net("qwen36_cb_pre_" + tag);
          nets.layers[lid] = req_net("qwen36_cb_post_" + tag);
          const auto* pre = nets.pre[lid/4];
          const bool wide = batch > kSmallFa && e->cb_fa[batch];
          if (!check(pre, 3, 2 + 2*batch + (wide ? 2 : 0)) || !check(nets.layers[lid], 3, 2)) return nullptr;
          if (wide) {
            for (int j = 2+2*batch; j < 4+2*batch; ++j)
              if (pre->output_dtypes[j] != BM_BFLOAT16 ||
                  !e->matches(pre->stages[0].output_shapes[j], {1,batch,kKvHeads,kHeadDim})) return nullptr;
          }
        } else {
          nets.layers[lid] = req_net("qwen36_cb_gdn_" + tag);
          if (!check(nets.layers[lid], 1 + 2*batch, batch + (batch == 8 ? 1 : 2))) return nullptr;
        }
      }
      if (nets.segment[0] && (batch > 4 || nets.includes_pre))
        e->grouped_states = true;
      e->max_batch = batch;
    }
  }

  // 4) Static multi-bucket / legacy dynamic BF16 Qwen3.5 ViT (`vit`)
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

  const size_t decode_rows = e->max_batch;
  if (e->cb_fa[1]) {
    const size_t bytes_masks = decode_rows * align_4k(e->max_stage_win);
    const size_t current = decode_rows > kSmallFa ? kPageSize : 0;
    ok &= e->alloc_mapped(&e->cb_mask, &e->cb_mask_ptr, bytes_masks + current, false);
    void* pad = nullptr;
    const size_t bytes = kRecElems * 2u + kConvDim * kConvK * 4u;
    ok &= e->alloc_mapped(&e->cb_pad, &pad, bytes, false);
    if (ok) std::memset(pad, 0, bytes);
  }
  for (int i = 0; i < e->shards; ++i) {
    ok &= e->alloc(&e->lm_out_buf[i], decode_rows * size_t(e->lm_chunk) * 2u);
  }
  ok &= e->alloc_mapped(&e->lm_am_val_dev, &e->lm_am_val_vaddr, e->winner_bytes(decode_rows), /*cached=*/true);
  ok &= e->alloc_mapped(&e->lm_am_idx_dev, &e->lm_am_idx_vaddr, e->winner_bytes(decode_rows), /*cached=*/true);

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
    if (e->cb_fa[1])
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
      max_fa_mask_bytes = std::max(max_fa_mask_bytes, size_t(cfg.mq) * size_t(cfg.mk) * fa_mask_elem);
    }
    e->pf_fa_mask_stride = align_4k(max_fa_mask_bytes);
    ok &= e->alloc_mapped(&e->pf_fa_mask_buf, &e->pf_fa_mask_vaddr,
                          e->pf_fa_mask_stride * e->pf_fa_masks.size(), /*cached=*/false);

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
      if (e->pf_row_gather_max) {
        const size_t idx_b = size_t(e->pf_row_gather_max) * 4u;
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
  return e && e->cb_fa[1];
}

int cv_q36m_max_batch(void* handle) {
  auto* e = static_cast<Qwen36MoeEngine*>(handle);
  return e ? e->max_batch : 0;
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
