#pragma once
#include "qwen35_fast_engine.h"
#include <unordered_map>

#ifdef __cplusplus
namespace cv84x6::q38 {
using namespace cv84x6::q35;  // shared EMW8, M-RoPE and Schur constants
constexpr uint32_t kSnapMagic = 0x38335153u;

// The active window can exceed an application-level context limit. Never
// allocate fewer rows than the static kernel will read.
inline int choose_kv_target(int end, int limit, const std::vector<int>& wins) {
  if (end < 0 || end > limit) return -1;
  const int need = end < limit ? end + 1 : end;
  int best = -1;
  for (int w : wins) if (w >= need && (best < 0 || w < best)) best = w;
  return best;
}

// Inputs contain a committed seed then up to three guesses. The target's
// prediction at the first mismatch is the correction token for the next call.
inline int verified_rows(const int* inputs, const int* target, int n) {
  if (!inputs || !target || n < 1 || n > 4) return 0;
  int accepted = 1;
  while (accepted < n && inputs[accepted] == target[accepted - 1]) ++accepted;
  return accepted;
}

// Number of completed 2048-row KV pages guaranteed by the previous decode window.
// Matches the compile-time prefix table in qwen38_decode.pl.
inline int kv_prefix_pages(int win, const std::vector<int>& wins, int page_rows) {
  if (page_rows <= 0) return 0;
  int prev = 0;
  for (int w : wins) {
    if (w == win) {
      return prev >= 8192 ? (prev / page_rows) : 0;
    }
    prev = w;
  }
  return 0;
}

// Pick the smallest compiled CB batch width >= n, or -1 if none fits.
inline int pick_cb_batch(int n, const std::vector<int>& batches) {
  if (n < 1) return -1;
  for (int b : batches) {
    if (b >= n) return b;
  }
  return -1;
}

// Select the smallest compiled explicit-mask FA K-window mk >= kv_len + L
// (up to the allocated KV window) with the largest query tile mq <= L dividing L.
inline bool pick_pf_fa_tile(
    int kv_len, int L, int alloc_win,
    const std::unordered_map<int, std::vector<int>>& mqs_by_mk,
    int& out_mk, int& out_mq) {
  const int need = kv_len + L;
  int best_mk = -1;
  int best_mq = -1;
  for (const auto& kv : mqs_by_mk) {
    const int mk = kv.first;
    if (mk < need || mk > alloc_win) continue;
    int cand_mq = -1;
    for (int cand : kv.second) {
      if (cand <= L && (L % cand) == 0 && cand > cand_mq) {
        cand_mq = cand;
      }
    }
    if (cand_mq <= 0) continue;
    if (best_mk < 0 || mk < best_mk) {
      best_mk = mk;
      best_mq = cand_mq;
    }
  }
  if (best_mk < 0) return false;
  out_mk = best_mk;
  out_mq = best_mq;
  return true;
}
}  // namespace cv84x6::q38
#endif

#ifdef __cplusplus
extern "C" {
#endif

// MTP-1 greedy verification. Returns the number of committed input rows,
// or -1 on error. predictions must hold up to k+1 target token IDs.
int cv_q38f_speculate(void* handle, int seed, int k, int* predictions);
void* cv_q38f_open(const char* bmodel_path, int dev_id, int eos_id, int capacity);
// Optional physical ids, copied at load. declared=0 infers width from the BModel.
void* cv_q38f_open_with_cores(const char* bmodel_path, int dev_id, int eos_id,
                              int capacity, const int* ids, int count, int declared);
void cv_q38f_close(void* handle);
const char* cv_q38f_last_error(void);

// Model metadata queries.
int cv_q38f_net_count(void* handle);
const char* cv_q38f_net_name(void* handle, int index);
int cv_q38f_hidden_size(void* handle);
int cv_q38f_vocab_size(void* handle);
int cv_q38f_capacity(void* handle);
int cv_q38f_max_batch(void* handle);
int cv_q38f_has_vision(void* handle);
int cv_q38f_vit_max_patches(void* handle);

// Multi-slot ION session management (O10 zero-copy slot swap).
int cv_q38f_session_create(void* handle);
bool cv_q38f_session_destroy(void* handle, int slot_id);
bool cv_q38f_session_select(void* handle, int slot_id);
bool cv_q38f_reset(void* handle);
int cv_q38f_length(void* handle);

// Memory accounting helpers for scheduler admission.
size_t cv_q38f_session_state_bytes(void* handle);
size_t cv_q38f_kv_bytes_per_token(void* handle);
size_t cv_q38f_linear_state_bytes(void* handle);

// Dynamic/Static BF16 ViT forward (compatible with native/src/vision.cpp outputs).
// Writes [num_patches / 4, hidden_size] BF16 values into `out_bf16`.
bool cv_q38f_vit(void* handle, int num_patches,
                 const float* pixels, const int32_t* pos_ids,
                 const int32_t* pos_idx, const float* pos_weight,
                 uint16_t* out_bf16);

// Append tokens (prefill or single-token decode) into the currently selected slot.
// - pos3_opt: optional flat [3, count] row-major M-RoPE positions (nullptr -> sequential text)
// - img_offsets / img_counts / img_embeds_bf16: optional spliced vision token embeddings
// - out_next_token: greedy argmax token id (always computed via per-core TPU ArgMax readback)
// - out_logits_opt: optional [vocab_size] float32 full logits (nullptr -> zero logit copy!)
bool cv_q38f_append(void* handle,
                    const int32_t* token_ids, int count,
                    const int32_t* pos3_opt,
                    int num_images, const int32_t* img_offsets,
                    const int32_t* img_counts, const uint16_t* img_embeds_bf16,
                    int* out_next_token, float* out_logits_opt);

// Advance 1..max_batch distinct slots in caller order. logits may be null or [count, vocab].
// Old volumes execute up to 4 (or sequentially without CB). Discard participating sessions on error.
bool cv_q38f_step_batch(void* handle, const int* slots, const int32_t* tokens,
                        int count, int* next, float* logits);

// Host-RAM binary snapshot / restore for Prefix Cache.
size_t cv_q38f_snapshot_size(void* handle);
bool cv_q38f_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes);
bool cv_q38f_snapshot_restore(void* handle, const uint8_t* src, size_t bytes);

#ifdef __cplusplus
}
#endif
