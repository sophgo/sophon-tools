#pragma once
// Native static fused Qwen3.6-35B-A3B (128K MoE + Vision) engine header.
// Contains:
//   - Reusable CPU helpers (BF16/FP16 TPU rounding, W8 grouped embedding unpack + NEON,
//     3D interleaved M-RoPE, Even/Odd Split-K mask helper, 1D DP prefill planner,
//     GDN Schur-Apply constants)
//   - C ABI declarations (`cv_q36m_*`) exported by libcv84x6_llm.so.

#include "cv84x6_emw8.h"
#include "cv84x6_expert_plan.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#ifdef __cplusplus
namespace cv84x6 {
namespace q36m {

using emw8::EmbedW8Header;
using emw8::kEmbedW8Magic;
using emw8::kEmbedW8Version;
using emw8::kEmbedW8HeaderBytes;
using emw8::kEmbedGroupSize;
using emw8::f32_to_bf16;
using emw8::bf16_to_f32;
using emw8::fp16_to_f32;
using emw8::validate_embed_header;
using emw8::embed_unpack_row_bf16;

constexpr uint32_t kSnapMagic = 0x4D363351u;     // "Q36M"
constexpr uint32_t kSnapVersion = 1u;

inline void cpu_dsb_sy() {
#if defined(__aarch64__)
  asm volatile("dsb sy" ::: "memory");
#else
  std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

#if defined(__aarch64__)
inline uint16x4_t f32x4_to_bf16x4_tpu(float32x4_t v) {
  return vrshrn_n_u32(vreinterpretq_u32_f32(v), 16);
}
#endif

// Qwen3.6 partial interleaved 3D M-RoPE (rot_dim=64, mrope_section=[11, 11, 10], theta=1e7).
struct MRopeTable {
  int rot_dim = 64;
  int half = 32;
  double theta = 10000000.0;
  std::vector<float> inv_freq;
  std::vector<int> axis_of_bin;

  void init(int rdim = 64, double rope_theta = 10000000.0,
            std::array<int, 3> section = {11, 11, 10}) {
    rot_dim = rdim;
    half = rdim / 2;
    theta = rope_theta;
    inv_freq.resize(static_cast<size_t>(half));
    for (int i = 0; i < half; ++i) {
      inv_freq[static_cast<size_t>(i)] =
          static_cast<float>(1.0 / std::pow(theta, (2.0 * i) / static_cast<double>(rot_dim)));
    }
    axis_of_bin.assign(static_cast<size_t>(half), 0);
    for (int dim = 1; dim <= 2; ++dim) {
      const int limit = std::min(half, section[static_cast<size_t>(dim)] * 3);
      for (int idx = dim; idx < limit; idx += 3) {
        axis_of_bin[static_cast<size_t>(idx)] = dim;
      }
    }
  }

  inline void compute_1d_bf16(int32_t pos, uint16_t* cos_out, uint16_t* sin_out) const {
    const float pf = static_cast<float>(pos);
    for (int i = 0; i < half; ++i) {
      const float ph = pf * inv_freq[static_cast<size_t>(i)];
      const uint16_t cb = f32_to_bf16(std::cos(ph));
      const uint16_t sb = f32_to_bf16(std::sin(ph));
      cos_out[i] = cos_out[i + half] = cb;
      sin_out[i] = sin_out[i + half] = sb;
    }
  }

  inline void compute_3d_bf16(int32_t pt, int32_t ph, int32_t pw,
                              uint16_t* cos_out, uint16_t* sin_out) const {
    if (pt == ph && ph == pw) {
      compute_1d_bf16(pt, cos_out, sin_out);
      return;
    }
    const float p3[3] = {static_cast<float>(pt), static_cast<float>(ph), static_cast<float>(pw)};
    for (int i = 0; i < half; ++i) {
      const float angle = p3[axis_of_bin[static_cast<size_t>(i)]] * inv_freq[static_cast<size_t>(i)];
      const uint16_t cb = f32_to_bf16(std::cos(angle));
      const uint16_t sb = f32_to_bf16(std::sin(angle));
      cos_out[i] = cos_out[i + half] = cb;
      sin_out[i] = sin_out[i + half] = sb;
    }
  }
};

// These boundaries also select the K/V addressing in qwen36_decode.pl.
// At the first step in a stage, only the PREVIOUS window is known full.
// Keep the current token in ordinary row order, including across growth.
inline constexpr int kPageRows = 4096;
inline constexpr std::array<int, 14> kPageWindows = {
    64, 256, 1280, 2304, 4352, 8448, 12544, 16640, 24832, 33024, 49408, 65792, 98560, 131072};
inline int packed_kv_pages(int stage) {
  if (stage <= 0 || stage >= int(kPageWindows.size())) return 0;
  const int pages = kPageWindows[stage-1] / kPageRows;
  return pages >= 2 ? pages : 0;
}

// Keep existing source-level names for callers of this engine.
using cv84x6::experts::ExpJob;
using cv84x6::experts::ExpSlice;
using cv84x6::experts::ExpertCut;
using cv84x6::experts::ExpertStages;
using cv84x6::experts::ExpertWave;
using cv84x6::experts::expert_cuts;
using cv84x6::experts::expert_jobs;
using cv84x6::experts::expert_stage;
using cv84x6::experts::kExpertLaunchRows;
using cv84x6::experts::kMaxExpertGroup;

// Match the original query tile before tightening K. For example, a 32-row
// tail at K=36K used M=64 at K=49408. Selecting the smaller K=36864 with
// M=128 instead would change block_k and BF16 reduction boundaries.
struct PrefillFaStage {
  int mq;
  int mk;
  bool decode_window;
};

inline int select_prefill_fa(const std::vector<PrefillFaStage>& stages,
                             int live, int capacity, int total_kv) {
  int base = -1, best = -1;
  auto better = [&](int index, int previous) {
    if (previous < 0) return true;
    const auto& a = stages[index];
    const auto& b = stages[previous];
    const int x = std::min(live, a.mq), y = std::min(live, b.mq);
    if (x != y) return x > y;
    return a.mk < b.mk || (a.mk == b.mk && a.mq < b.mq);
  };
  for (int i = 0; i < int(stages.size()); ++i) {
    const auto& s = stages[i];
    if (s.mk < total_kv || s.mq > capacity || s.mq <= 0) continue;
    // Legacy asymmetric multi-group stages leave two cores idle and can
    // deadlock the mailbox. Keep this bound even for imported volumes.
    if (s.mq < 64 && int64_t(s.mk) > int64_t(s.mq) * 4160) continue;
    if (better(i, best)) best = i;
    if (s.decode_window && better(i, base)) base = i;
  }
  if (base >= 0 && stages[base].mq != stages[best].mq) return base;
  return best;
}

// One persistent mask slot, with fixed element type and sentinel. A row has
// a zero prefix followed by masked values. Only the interval between the old
// and new prefix lengths can change. Padding rows must attend to key zero.
struct PrefillMask {
  int rows = 0;
  int cols = 0;
  int first = 0;
  int valid = 0;

  template <typename T>
  bool update(T* dst, int mq, int mk, int pos, int live, T negative) {
    const bool reuse = rows == mq && cols == mk;
    if (reuse && first == pos && valid == live) return false;
    for (int r = 0; r < mq; ++r) {
      T* row = dst + size_t(r) * mk;
      const int end = r < live ? std::min(mk, pos + r + 1) : 1;
      if (!reuse) {
        std::fill(row, row + end, T{});
        std::fill(row + end, row + mk, negative);
      } else {
        const int prev = r < valid ? std::min(mk, first + r + 1) : 1;
        if (prev < end) std::fill(row + prev, row + end, T{});
        if (prev > end) std::fill(row + end, row + prev, negative);
      }
    }
    *this = {mq, mk, pos, live};
    return true;
  }
};

// Even/Odd Split-K mask descriptor for Decode position `pos` inside window `win`.
struct SplitKMaskPlan {
  int half_win = 0;    // win / 2
  int full_pairs = 0;  // (pos + 1) / 2 complete (2t, 2t+1) pairs covered by FAttentionLse
  bool cur_active = false;  // true iff pos is EVEN (lone token pos handled by cur branch)
};

inline SplitKMaskPlan make_splitk_mask_plan(int win, int pos) {
  SplitKMaskPlan p{};
  p.half_win = win / 2;
  p.full_pairs = (pos >= 0) ? std::min(p.half_win, (pos + 1) / 2) : 0;
  p.cur_active = (pos >= 0) && ((pos & 1) == 0);
  return p;
}

inline void fill_splitk_mask_half_bf16(uint16_t* dst, int win, int pos) {
  const SplitKMaskPlan p = make_splitk_mask_plan(win, pos);
  const uint16_t bf_neg = f32_to_bf16(-10000.0f);
  if (p.full_pairs > 0) std::memset(dst, 0, static_cast<size_t>(p.full_pairs) * 2u);
  for (int i = p.full_pairs; i < p.half_win; ++i) dst[i] = bf_neg;
}

// Select smallest window >= need_len from sorted `windows`.
inline int pick_window(int need_len, const std::vector<int>& windows) {
  for (int w : windows) {
    if (w >= need_len) return w;
  }
  return -1;
}

}  // namespace q36m
}  // namespace cv84x6
#endif  // __cplusplus

#ifdef __cplusplus
extern "C" {
#endif

// Open/close Qwen3.6-35B-A3B 128K static fused engine.
void* cv_q36m_open(const char* bmodel_path, int dev_id, int eos_id, int capacity);
// Optional physical ids, copied at load. declared=0 infers width from the BModel.
void* cv_q36m_open_with_cores(const char* bmodel_path, int dev_id, int eos_id,
                              int capacity, const int* ids, int count, int declared);
void cv_q36m_close(void* handle);
const char* cv_q36m_last_error(void);

// Model metadata queries.
int cv_q36m_net_count(void* handle);
const char* cv_q36m_net_name(void* handle, int index);
int cv_q36m_hidden_size(void* handle);
int cv_q36m_vocab_size(void* handle);
int cv_q36m_capacity(void* handle);
int cv_q36m_has_vision(void* handle);
int cv_q36m_vit_max_patches(void* handle);

// Multi-slot ION session management (O10 zero-copy slot swap).
int cv_q36m_session_create(void* handle);
bool cv_q36m_session_destroy(void* handle, int slot_id);
bool cv_q36m_session_select(void* handle, int slot_id);
bool cv_q36m_reset(void* handle);
int cv_q36m_length(void* handle);
int cv_q36m_max_pos(void* handle);

// Memory accounting helpers for scheduler admission.
size_t cv_q36m_session_state_bytes(void* handle);
size_t cv_q36m_kv_bytes_per_token(void* handle);
size_t cv_q36m_linear_state_bytes(void* handle);

// Dynamic BF16 Qwen3.5 ViT forward (compatible with native/src/vision.cpp).
// Writes [num_patches / 4, hidden_size] BF16 values into `out_bf16`.
bool cv_q36m_vit(void* handle, int num_patches,
                 const float* pixels, const int32_t* pos_ids,
                 const int32_t* pos_idx, const float* pos_weight,
                 uint16_t* out_bf16);

// Append tokens (batched Prefill or single-token Split-K Decode) into the active slot.
// - pos3_opt: optional flat [3, count] row-major M-RoPE positions (nullptr -> sequential text)
// - img_offsets / img_counts / img_embeds_bf16: optional spliced BF16 vision token embeddings
// - out_next_token: greedy argmax token id (via per-core TPU ArgMax readback when out_logits_opt==nullptr)
// - out_logits_opt: optional [vocab_size] float32 full logits
bool cv_q36m_append(void* handle,
                    const int32_t* token_ids, int count,
                    const int32_t* pos3_opt,
                    int num_images, const int32_t* img_offsets,
                    const int32_t* img_counts, const uint16_t* img_embeds_bf16,
                    int* out_next_token, float* out_logits_opt);

// Advance 1..max_batch distinct, positive session IDs. Returns greedy next tokens in input order.
bool cv_q36m_supports_batch(void* handle);
int cv_q36m_max_batch(void* handle);
bool cv_q36m_step_batch(void* handle, const int32_t* slots, const int32_t* tokens,
                        int count, int32_t* result);

// Host-RAM binary snapshot / restore for Prefix Cache.
size_t cv_q36m_snapshot_size(void* handle);
bool cv_q36m_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes);
bool cv_q36m_snapshot_restore(void* handle, const uint8_t* src, size_t bytes);

#ifdef __cplusplus
}
#endif
