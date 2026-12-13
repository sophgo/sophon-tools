#pragma once
// Standalone Qwen3.5 Dense (9B / 4B) 128K 4-core static fused engine header.
// Contains:
//   - CPU helpers (FP16/BF16 TPU rounding, W8 grouped embedding unpack + NEON,
//     1D & 3D interleaved M-RoPE, 1D DP prefill chunk planner, GDN Schur-Apply constants)
//   - C ABI declarations (`cv_q35f_*`) exported by libcv84x6_llm.so.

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

constexpr uint32_t kEmbedW8Magic = 0x38574D45u;  // "EMW8"
constexpr uint32_t kEmbedW8Version = 1u;
constexpr uint32_t kEmbedW8HeaderBytes = 64u;
constexpr uint32_t kEmbedGroupSize = 128u;
constexpr uint32_t kSnapMagic = 0x35335153u;     // "SQ35"
constexpr uint32_t kSnapVersion = 1u;

struct EmbedW8Header {
  uint32_t magic;
  uint32_t version;
  uint32_t vocab_size;
  uint32_t hidden_size;
  uint32_t group_size;
  uint32_t row_stride;
  uint32_t data_offset;
  uint32_t reserved[9];
};
static_assert(sizeof(EmbedW8Header) == kEmbedW8HeaderBytes, "EmbedW8Header must be 64 bytes");

// TPU Round-Half-Away-From-Zero BF16 conversion (matches tpu.Cast(f32 -> bf16)).
inline uint16_t f32_to_bf16(float f) {
  uint32_t u = 0;
  std::memcpy(&u, &f, 4);
  return static_cast<uint16_t>((u + 0x8000u) >> 16);
}

inline float bf16_to_f32(uint16_t b) {
  uint32_t u = static_cast<uint32_t>(b) << 16;
  float f = 0.0f;
  std::memcpy(&f, &u, 4);
  return f;
}

inline float fp16_to_f32(uint16_t h) {
  uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
  uint32_t exp = (h >> 10) & 0x1Fu;
  uint32_t mant = h & 0x03FFu;
  uint32_t f = 0;
  if (exp == 0) {
    if (mant == 0) {
      f = sign;
    } else {
      int shift = 0;
      while ((mant & 0x0400u) == 0) {
        mant <<= 1;
        ++shift;
      }
      mant &= 0x03FFu;
      uint32_t new_exp = static_cast<uint32_t>(127 - 14 - shift);
      f = sign | (new_exp << 23) | (mant << 13);
    }
  } else if (exp == 31) {
    f = sign | 0x7F800000u | (mant << 13);
  } else {
    f = sign | ((exp + 127u - 15u) << 23) | (mant << 13);
  }
  float out = 0.0f;
  std::memcpy(&out, &f, 4);
  return out;
}

inline bool validate_embed_header(const EmbedW8Header& hdr, uint64_t file_bytes,
                                  uint32_t expected_vocab, uint32_t expected_hidden) {
  if (hdr.magic != kEmbedW8Magic || hdr.version != kEmbedW8Version) return false;
  if (expected_vocab > 0 && hdr.vocab_size != expected_vocab) return false;
  if (expected_hidden > 0 && hdr.hidden_size != expected_hidden) return false;
  if (hdr.vocab_size == 0 || hdr.hidden_size == 0) return false;
  if (hdr.group_size != kEmbedGroupSize || hdr.hidden_size % hdr.group_size != 0) return false;
  const uint32_t expected_stride = hdr.hidden_size + (hdr.hidden_size / hdr.group_size) * 2u;
  if (hdr.row_stride != expected_stride || hdr.data_offset < kEmbedW8HeaderBytes) return false;
  const uint64_t need = static_cast<uint64_t>(hdr.data_offset) +
                        static_cast<uint64_t>(hdr.vocab_size) * static_cast<uint64_t>(hdr.row_stride);
  return file_bytes == need;
}

// Unpack one W8 grouped embedding row:
//   [hidden_size uint8 codes (value = code - 128) | (hidden_size / 128) fp16 scales]
// into `hidden_size` BF16 values.
inline void embed_unpack_row_bf16(const uint8_t* row, int hidden_size, uint16_t* dst_bf16) {
  const int groups = hidden_size / static_cast<int>(kEmbedGroupSize);
  const uint8_t* scale_bytes = row + hidden_size;
#if defined(__aarch64__)
  const int32x4_t v128 = vdupq_n_s32(128);
  const uint32x4_t vround = vdupq_n_u32(0x8000u);
  for (int g = 0; g < groups; ++g) {
    uint16_t sc_h = 0;
    std::memcpy(&sc_h, scale_bytes + g * 2, 2);
    const float32x4_t vsc = vdupq_n_f32(fp16_to_f32(sc_h));
    const uint8_t* src = row + g * 128;
    uint16_t* dst = dst_bf16 + g * 128;
    for (int i = 0; i < 128; i += 16) {
      uint8x16_t u8 = vld1q_u8(src + i);
      uint16x8_t u16_lo = vmovl_u8(vget_low_u8(u8));
      uint16x8_t u16_hi = vmovl_u8(vget_high_u8(u8));

      auto cvt4 = [&](uint32x4_t u32) -> uint16x4_t {
        int32x4_t s32 = vsubq_s32(vreinterpretq_s32_u32(u32), v128);
        float32x4_t fv = vmulq_f32(vcvtq_f32_s32(s32), vsc);
        return vshrn_n_u32(vaddq_u32(vreinterpretq_u32_f32(fv), vround), 16);
      };
      uint16x4_t b0 = cvt4(vmovl_u16(vget_low_u16(u16_lo)));
      uint16x4_t b1 = cvt4(vmovl_u16(vget_high_u16(u16_lo)));
      uint16x4_t b2 = cvt4(vmovl_u16(vget_low_u16(u16_hi)));
      uint16x4_t b3 = cvt4(vmovl_u16(vget_high_u16(u16_hi)));
      vst1q_u16(dst + i, vcombine_u16(b0, b1));
      vst1q_u16(dst + i + 8, vcombine_u16(b2, b3));
    }
  }
#else
  for (int g = 0; g < groups; ++g) {
    uint16_t sc_h = 0;
    std::memcpy(&sc_h, scale_bytes + g * 2, 2);
    const float sc = fp16_to_f32(sc_h);
    const uint8_t* src = row + g * 128;
    uint16_t* dst = dst_bf16 + g * 128;
    for (int i = 0; i < 128; ++i) {
      dst[i] = f32_to_bf16(static_cast<float>(static_cast<int>(src[i]) - 128) * sc);
    }
  }
#endif
}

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

}  // namespace q35
}  // namespace cv84x6
#endif  // __cplusplus

#ifdef __cplusplus
extern "C" {
#endif

// Open/close Qwen3.5 4-core static fused engine.
void* cv_q35f_open(const char* bmodel_path, int dev_id, int eos_id, int capacity);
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

// Dynamic 4-core BF16 ViT forward (compatible with native/src/vision.cpp outputs).
// Writes [num_patches / 4, hidden_size] BF16 values into `out_bf16`.
bool cv_q35f_vit(void* handle, int num_patches,
                 const float* pixels, const int32_t* pos_ids,
                 const int32_t* pos_idx, const float* pos_weight,
                 uint16_t* out_bf16);

// Append tokens (prefill or single-token decode) into the currently selected slot.
// - pos3_opt: optional flat [3, count] row-major M-RoPE positions (nullptr -> sequential text)
// - img_offsets / img_counts / img_embeds_bf16: optional spliced vision token embeddings
// - out_next_token: greedy argmax token id (always computed via 24-byte TPU ArgMax readback)
// - out_logits_opt: optional [vocab_size] float32 full logits (nullptr -> zero logit copy!)
bool cv_q35f_append(void* handle,
                    const int32_t* token_ids, int count,
                    const int32_t* pos3_opt,
                    int num_images, const int32_t* img_offsets,
                    const int32_t* img_counts, const uint16_t* img_embeds_bf16,
                    int* out_next_token, float* out_logits_opt);

// Advance 1..4 distinct slots in caller order. logits may be null or [count, vocab].
// Old volumes execute sequentially. Discard participating sessions after launch errors.
bool cv_q35f_step_batch(void* handle, const int* slots, const int32_t* tokens,
                        int count, int* next, float* logits);

// Host-RAM binary snapshot / restore for Prefix Cache.
size_t cv_q35f_snapshot_size(void* handle);
bool cv_q35f_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes);
bool cv_q35f_snapshot_restore(void* handle, const uint8_t* src, size_t bytes);

#ifdef __cplusplus
}
#endif
