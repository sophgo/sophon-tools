#pragma once
// Native static fused MiniCPM-V-4.7-35B-A3B engine C ABI & host planners.
// Zero torch/transformers dependency; supports 128K single-burst shifted Decode,
// zero-copy static Prefill (GDN C<=64 + Causal/Masked FA + direct-coeff
// 1x/2x/4x/8x/12x or legacy packed-scale MoE), static multi-bucket 16x/4x ViT,
// multi-slot concurrent ION sessions, CB Decode B=2..8 (fused segments + packed FA),
// and Host-RAM prefix-cache snapshots.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#include "cv84x6_expert_plan.h"
#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>
#include <vector>

namespace cv84x6 {
namespace mc47 {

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
    const auto& a = stages[static_cast<size_t>(index)];
    const auto& b = stages[static_cast<size_t>(previous)];
    const int x = std::min(live, a.mq), y = std::min(live, b.mq);
    if (x != y) return x > y;
    return a.mk < b.mk || (a.mk == b.mk && a.mq < b.mq);
  };
  for (int i = 0; i < static_cast<int>(stages.size()); ++i) {
    const auto& s = stages[static_cast<size_t>(i)];
    if (s.mk < total_kv || s.mq > capacity || s.mq <= 0) continue;
    if (better(i, best)) best = i;
    if (s.decode_window && better(i, base)) base = i;
  }
  if (base >= 0 && stages[static_cast<size_t>(base)].mq != stages[static_cast<size_t>(best)].mq) return base;
  return best;
}

struct PrefillMask {
  int rows = 0;
  int cols = 0;
  int first = 0;
  int valid = 0;

  void reset() { rows = cols = first = valid = 0; }

  template <typename T>
  bool update(T* dst, int mq, int mk, int pos, int live, T negative) {
    const bool reuse = rows == mq && cols == mk;
    if (reuse && first == pos && valid == live) return false;
    for (int r = 0; r < mq; ++r) {
      T* row = dst + static_cast<size_t>(r) * static_cast<size_t>(mk);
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

struct CbWindowGroup {
  int start = 0;
  int count = 0;
  int stage = 0;
  int win = 0;
};

// Partition `n` window-sorted lanes into contiguous runs of equal window, each
// sized so a packed `cb_fa_b{count}` (or `cb_fa` for count==1) covers it.
inline std::vector<CbWindowGroup> pack_cb_window_groups(const int* st, const int* win,
                                                        int n, const bool* has_packed,
                                                        int max_packed) {
  std::vector<CbWindowGroup> groups;
  int i = 0;
  while (i < n) {
    int j = i + 1;
    while (j < n && st[j] == st[i] && win[j] == win[i]) ++j;
    int pos = i;
    while (pos < j) {
      int rem = j - pos;
      int take = 1;
      for (int k = std::min(rem, max_packed); k >= 2; --k) {
        if (has_packed[k]) {
          take = k;
          break;
        }
      }
      groups.push_back(CbWindowGroup{pos, take, st[i], win[i]});
      pos += take;
    }
    i = j;
  }
  return groups;
}

}  // namespace mc47
}  // namespace cv84x6

extern "C" {
#endif

void* cv_mc47_open(const char* bmodel_path, int dev_id, int eos_id, int capacity);
// Optional physical ids, copied at load. declared=0 infers width from the BModel.
void* cv_mc47_open_with_cores(const char* bmodel_path, int dev_id, int eos_id,
                              int capacity, const int* ids, int count, int declared);
void cv_mc47_close(void* handle);
bool cv_mc47_supports_batch(void* handle);
int cv_mc47_max_batch(void* handle);
bool cv_mc47_step_batch(void* handle, const int32_t* ids, const int32_t* tokens, int n, int32_t* next);
int cv_mc47_net_count(void* handle);
const char* cv_mc47_net_name(void* handle, int index);
int cv_mc47_vit_max_patches(void* handle);

bool cv_mc47_reset(void* handle);
int cv_mc47_length(void* handle);
int cv_mc47_max_pos(void* handle);

// Run static multi-bucket ViT on one image slice.
bool cv_mc47_vit_forward(
    void* handle, int mode, int valid_patches,
    const float* pixels_f32, const int32_t* pos_ids,
    const int32_t* reorder_index, const int32_t* window_index,
    float* out_embeds_f32);

// Append `count` tokens to the active session slot (batched Prefill or Decode).
bool cv_mc47_append(
    void* handle, const int32_t* token_ids, int count,
    const int32_t* pos3_opt,
    const int32_t* img_row_idx_opt,
    const float* image_embeds_f32, int num_image_rows,
    int* out_next_token, float* out_logits_opt);

// Host-RAM prefix-cache snapshot / restore.
size_t cv_mc47_snapshot_size(void* handle);
bool cv_mc47_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes);
bool cv_mc47_snapshot_restore(void* handle, const uint8_t* src, size_t bytes);

// Multi-slot zero-copy ION sessions (concurrent requests with zero crosstalk).
int cv_mc47_session_create(void* handle);
bool cv_mc47_session_destroy(void* handle, int slot_id);
bool cv_mc47_session_select(void* handle, int slot_id);
size_t cv_mc47_session_state_bytes(void* handle);
size_t cv_mc47_kv_bytes_per_token(void* handle);
size_t cv_mc47_linear_state_bytes(void* handle);

#ifdef __cplusplus
}
#endif
