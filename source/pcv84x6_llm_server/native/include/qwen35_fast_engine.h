#pragma once
// Standalone Qwen3.5 Dense (9B / 4B) 128K static fused engine header.
// Contains:
//   - CPU helpers (FP16/BF16 TPU rounding, W8 grouped embedding unpack + NEON,
//     1D & 3D interleaved M-RoPE, 1D DP prefill chunk planner, GDN Schur-Apply constants)
//   - C ABI declarations (`cv_q35f_*`) exported by libcv84x6_llm.so.

#include "cv84x6_emw8.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#ifdef __cplusplus
namespace cv84x6 {
namespace q35 {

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

constexpr uint32_t kSnapMagic = 0x35335153u;     // "SQ35"
constexpr uint32_t kSnapVersion = 1u;
constexpr int kKvPageRows = 2048;
constexpr int kMaxDecodeBatch = 8;

// Qwen3.5 partial interleaved 3D M-RoPE (rot_dim = 64, mrope_section = [11, 11, 10], theta = 1e7).
struct MRopeTable {
  int rot_dim = 64;
  int half = 32;
  double theta = 10000000.0;
  std::vector<float> inv_freq;   // [half]
  std::vector<int> axis_of_bin;  // [half], values in {0, 1, 2}

  void init(int rdim = 64, double rope_theta = 10000000.0,
            std::array<int, 3> section = {11, 11, 10}) {
    rot_dim = rdim;
    half = rdim / 2;
    theta = rope_theta;
    inv_freq.resize(half);
    for (int i = 0; i < half; ++i) {
      inv_freq[i] = static_cast<float>(1.0 / std::pow(theta, (2.0 * i) / static_cast<double>(rot_dim)));
    }
    axis_of_bin.assign(half, 0);
    // Interleaved layout matching Qwen3_5Converter.apply_interleaved_mrope:
    //   dim 1 (H) -> indices 1, 4, 7, ..., 1 + 3*(section[1]-1)
    //   dim 2 (W) -> indices 2, 5, 8, ..., 2 + 3*(section[2]-1)
    for (int dim = 1; dim <= 2; ++dim) {
      int limit = std::min(half, section[dim] * 3);
      for (int idx = dim; idx < limit; idx += 3) {
        axis_of_bin[idx] = dim;
      }
    }
  }

  inline void compute_1d_bf16(int32_t pos, uint16_t* cos_out, uint16_t* sin_out) const {
    const float pf = static_cast<float>(pos);
    for (int i = 0; i < half; ++i) {
      const float ph = pf * inv_freq[i];
      const uint16_t cb = f32_to_bf16(std::cos(ph));
      const uint16_t sb = f32_to_bf16(std::sin(ph));
      cos_out[i] = cb;
      cos_out[i + half] = cb;
      sin_out[i] = sb;
      sin_out[i + half] = sb;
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
      const float angle = p3[axis_of_bin[i]] * inv_freq[i];
      const uint16_t cb = f32_to_bf16(std::cos(angle));
      const uint16_t sb = f32_to_bf16(std::sin(angle));
      cos_out[i] = cb;
      cos_out[i + half] = cb;
      sin_out[i] = sb;
      sin_out[i + half] = sb;
    }
  }
};

// 1D DP chunk planner: decompose length `n` into available static prefill buckets
// (exact sum <= n, leaving remainder < min_bucket for exact L=1 decode steps),
// minimizing estimated runtime cost (launch overhead + compute proportional to L).
inline std::vector<int> plan_prefill_chunks_dp(int n, const std::vector<int>& buckets) {
  std::vector<int> out;
  if (n <= 0 || buckets.empty()) return out;
  std::vector<int> bs = buckets;
  std::sort(bs.begin(), bs.end());
  bs.erase(std::unique(bs.begin(), bs.end()), bs.end());
  const int max_b = bs.back();
  const int min_b = bs.front();

  // Fast strip of large max-bucket chunks so DP stays O(max_b * |buckets|) even for 128K prompts.
  while (n >= 2 * max_b) {
    out.push_back(max_b);
    n -= max_b;
  }
  if (n < min_b) return out;

  const int target = (n / min_b) * min_b;
  const double kInf = 1e30;
  std::vector<double> dp(target + 1, kInf);
  std::vector<int> choice(target + 1, 0);
  dp[0] = 0.0;
  // Cost model: fixed per-chunk launch cost + sublinear compute weight so larger buckets win.
  auto chunk_cost = [](int b) -> double {
    return 12.0 + 0.06 * static_cast<double>(b);
  };
  for (int x = min_b; x <= target; x += min_b) {
    for (int b : bs) {
      if (b > x) break;
      if (dp[x - b] >= kInf * 0.5) continue;
      double cand = dp[x - b] + chunk_cost(b);
      if (cand < dp[x]) {
        dp[x] = cand;
        choice[x] = b;
      }
    }
  }
  if (choice[target] == 0) {
    // Fallback greedy if buckets are non-multiples of min_b.
    int rem = n;
    for (auto it = bs.rbegin(); it != bs.rend(); ++it) {
      while (rem >= *it) {
        out.push_back(*it);
        rem -= *it;
      }
    }
    return out;
  }
  std::vector<int> tail;
  for (int cur = target; cur > 0; cur -= choice[cur]) {
    tail.push_back(choice[cur]);
  }
  // Execute larger chunks first so early chunks align cleanly with pf_fa_causal buckets.
  std::sort(tail.begin(), tail.end(), std::greater<int>());
  out.insert(out.end(), tail.begin(), tail.end());
  return out;
}

// Build BF16 constants for static block-recursive GDN chunk size `C` (with Schur-apply for C>=32).
struct GdnConstsBf16 {
  int C = 0;
  int stop_step = 0;
  std::vector<uint16_t> tril_t;       // [C, C]
  std::vector<uint16_t> tril_inc;     // [1, 1, C, C]
  std::vector<uint16_t> block_masks;  // [stop_step, 1, C, C]
  std::vector<uint16_t> eye;          // [1, 1, C, C]

  void build(int chunk_size) {
    C = chunk_size;
    int n_steps = 0;
    for (int v = C; v > 1; v >>= 1) ++n_steps;
    stop_step = (C >= 32) ? (n_steps - 1) : n_steps;
    const uint16_t one = f32_to_bf16(1.0f);
    const uint16_t zero = 0u;
    tril_t.assign(static_cast<size_t>(C) * C, zero);
    tril_inc.assign(static_cast<size_t>(C) * C, zero);
    eye.assign(static_cast<size_t>(C) * C, zero);
    for (int r = 0; r < C; ++r) {
      eye[static_cast<size_t>(r) * C + r] = one;
      for (int c = 0; c <= r; ++c) {
        tril_inc[static_cast<size_t>(r) * C + c] = one;
        tril_t[static_cast<size_t>(c) * C + r] = one;  // transpose of lower-triangular
      }
    }
    block_masks.assign(static_cast<size_t>(stop_step) * C * C, zero);
    for (int s = 0; s < stop_step; ++s) {
      const int blk = 1 << s;
      uint16_t* dst = block_masks.data() + static_cast<size_t>(s) * C * C;
      for (int r = 0; r < C; ++r) {
        for (int c = 0; c < r; ++c) {
          if (((r / blk) % 2 == 1) && ((c / blk) == (r / blk) - 1)) {
            dst[static_cast<size_t>(r) * C + c] = one;
          }
        }
      }
    }
  }
};

// Select smallest window >= need_len from sorted `windows`.
inline int pick_window(int need_len, const std::vector<int>& windows) {
  for (int w : windows) {
    if (w >= need_len) return w;
  }
  return -1;
}

// Pre-chunk single KV preallocation target (avoids intermediate D2D growth copies).
inline int select_kv_capacity(int cur_cap, int need_rows, const std::vector<int>& windows) {
  if (need_rows <= cur_cap) return cur_cap;
  int w = pick_window(need_rows, windows);
  return (w > cur_cap) ? w : cur_cap;
}

// Complete 2048-row packed KV pages strictly below the previous decode window.
// Matches the compile-time prefix table in qwen35_decode.pl.
inline int packed_kv_pages(int win, const std::vector<int>& windows) {
  for (size_t i = 1; i < windows.size(); ++i) {
    if (windows[i] == win) {
      int prev = windows[i - 1];
      return prev >= 4352 ? (prev / kKvPageRows) : 0;
    }
  }
  return 0;
}

struct FaMaskStage {
  int mq = 0;
  int mk = 0;
  bool decode_window = false;
};

// Select optimal (mq, mk) explicit-mask prefill FA stage for `live` queries over `total_kv` keys.
inline int select_prefill_fa(const std::vector<FaMaskStage>& stages,
                             int live, int capacity, int total_kv) {
  int base = -1, best = -1;
  auto better = [&](int idx, int prev) {
    if (prev < 0) return true;
    const auto& a = stages[idx];
    const auto& b = stages[prev];
    const int x = std::min(live, a.mq), y = std::min(live, b.mq);
    if (x != y) return x > y;
    return a.mk < b.mk || (a.mk == b.mk && a.mq < b.mq);
  };
  for (int i = 0; i < static_cast<int>(stages.size()); ++i) {
    const auto& s = stages[i];
    if (s.mk < total_kv || s.mq > capacity || s.mq <= 0) continue;
    if (s.mq < 64 && int64_t(s.mk) > int64_t(s.mq) * 4160) continue;
    if (better(i, best)) best = i;
    if (s.decode_window && better(i, base)) base = i;
  }
  if (base >= 0 && stages[base].mq != stages[best].mq) return base;
  return best;
}

// Persistent incremental causal mask slot: only rewrites the dirty prefix delta per row.
struct PrefillMask {
  int rows = 0;
  int cols = 0;
  int first = 0;
  int valid = 0;

  template <typename T>
  bool update(T* dst, int mq, int mk, int pos, int live, T negative) {
    const bool reuse = (rows == mq && cols == mk);
    if (reuse && first == pos && valid == live) return false;
    for (int r = 0; r < mq; ++r) {
      T* row = dst + static_cast<size_t>(r) * mk;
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

struct BatchWindowGroup {
  int win = 0;
  int count = 0;
  int indices[kMaxDecodeBatch]{};
};

// Group active batch rows by decode window in stable first-seen order for packed CB FA.
inline std::vector<BatchWindowGroup> group_batch_windows(const int* windows, int n) {
  std::vector<BatchWindowGroup> groups;
  for (int i = 0; i < n; ++i) {
    bool found = false;
    for (auto& g : groups) {
      if (g.win == windows[i]) {
        g.indices[g.count++] = i;
        found = true;
        break;
      }
    }
    if (!found) {
      BatchWindowGroup g{};
      g.win = windows[i];
      g.count = 1;
      g.indices[0] = i;
      groups.push_back(g);
    }
  }
  return groups;
}

}  // namespace q35
}  // namespace cv84x6
#endif  // __cplusplus

#ifdef __cplusplus
extern "C" {
#endif

// Open/close Qwen3.5 static fused engine.
void* cv_q35f_open(const char* bmodel_path, int dev_id, int eos_id, int capacity);
// Optional physical ids, copied at load. declared=0 infers width from the BModel.
void* cv_q35f_open_with_cores(const char* bmodel_path, int dev_id, int eos_id,
                              int capacity, const int* ids, int count, int declared);
void cv_q35f_close(void* handle);
const char* cv_q35f_last_error(void);

// Model metadata queries.
int cv_q35f_net_count(void* handle);
const char* cv_q35f_net_name(void* handle, int index);
int cv_q35f_hidden_size(void* handle);
int cv_q35f_vocab_size(void* handle);
int cv_q35f_capacity(void* handle);
int cv_q35f_has_vision(void* handle);
int cv_q35f_vit_max_patches(void* handle);

// Multi-slot ION session management (O10 zero-copy slot swap).
int cv_q35f_session_create(void* handle);
bool cv_q35f_session_destroy(void* handle, int slot_id);
bool cv_q35f_session_select(void* handle, int slot_id);
bool cv_q35f_reset(void* handle);
int cv_q35f_length(void* handle);

// Memory accounting helpers for scheduler admission.
size_t cv_q35f_session_state_bytes(void* handle);
size_t cv_q35f_kv_bytes_per_token(void* handle);
size_t cv_q35f_linear_state_bytes(void* handle);

// Dynamic BF16 ViT forward (compatible with native/src/vision.cpp outputs).
// Writes [num_patches / 4, hidden_size] BF16 values into `out_bf16`.
bool cv_q35f_vit(void* handle, int num_patches,
                 const float* pixels, const int32_t* pos_ids,
                 const int32_t* pos_idx, const float* pos_weight,
                 uint16_t* out_bf16);

// Append tokens (prefill or single-token decode) into the currently selected slot.
// - pos3_opt: optional flat [3, count] row-major M-RoPE positions (nullptr -> sequential text)
// - img_offsets / img_counts / img_embeds_bf16: optional spliced vision token embeddings
// - out_next_token: greedy argmax token id (always computed via per-core TPU ArgMax readback)
// - out_logits_opt: optional [vocab_size] float32 full logits (nullptr -> zero logit copy!)
bool cv_q35f_append(void* handle,
                    const int32_t* token_ids, int count,
                    const int32_t* pos3_opt,
                    int num_images, const int32_t* img_offsets,
                    const int32_t* img_counts, const uint16_t* img_embeds_bf16,
                    int* out_next_token, float* out_logits_opt);

// Advance 1..max_batch distinct slots in caller order. logits may be null or [count, vocab].
// Old volumes execute sequentially or B=2/4. Discard participating sessions after launch errors.
bool cv_q35f_step_batch(void* handle, const int* slots, const int32_t* tokens,
                        int count, int* next, float* logits);
bool cv_q35f_supports_batch(void* handle);
int cv_q35f_max_batch(void* handle);

// Host-RAM binary snapshot / restore for Prefix Cache.
size_t cv_q35f_snapshot_size(void* handle);
bool cv_q35f_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes);
bool cv_q35f_snapshot_restore(void* handle, const uint8_t* src, size_t bytes);

#ifdef __cplusplus
}
#endif
