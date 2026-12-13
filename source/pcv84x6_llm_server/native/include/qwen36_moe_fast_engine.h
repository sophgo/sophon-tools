#pragma once
// Native 4-core static fused Qwen3.6-35B-A3B (128K MoE + Vision) engine header.
// Contains:
//   - Reusable CPU helpers (BF16/FP16 TPU rounding, W8 grouped embedding unpack + NEON,
//     3D interleaved M-RoPE, Even/Odd 4-core Split-K mask helper, 1D DP prefill planner,
//     GDN Schur-Apply constants)
//   - C ABI declarations (`cv_q36m_*`) exported by libcv84x6_llm.so.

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

constexpr uint32_t kEmbedW8Magic = 0x38574D45u;  // "EMW8"
constexpr uint32_t kEmbedW8Version = 1u;
constexpr uint32_t kEmbedW8HeaderBytes = 64u;
constexpr uint32_t kEmbedGroupSize = 128u;
constexpr uint32_t kSnapMagic = 0x4D363351u;     // "Q36M"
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

inline void cpu_dsb_sy() {
#if defined(__aarch64__)
  asm volatile("dsb sy" ::: "memory");
#else
  std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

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

#if defined(__aarch64__)
inline uint16x4_t f32x4_to_bf16x4_tpu(float32x4_t v) {
  const uint32x4_t vr = vdupq_n_u32(0x8000u);
  return vshrn_n_u32(vaddq_u32(vreinterpretq_u32_f32(v), vr), 16);
}
#endif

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

// Even/Odd 4-core Split-K mask descriptor for Decode position `pos` inside window `win`.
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

// Open/close Qwen3.6-35B-A3B 128K 4-core static fused engine.
void* cv_q36m_open(const char* bmodel_path, int dev_id, int eos_id, int capacity);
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

// Dynamic 4-core BF16 Qwen3.5 ViT forward (compatible with native/src/vision.cpp).
// Writes [num_patches / 4, hidden_size] BF16 values into `out_bf16`.
bool cv_q36m_vit(void* handle, int num_patches,
                 const float* pixels, const int32_t* pos_ids,
                 const int32_t* pos_idx, const float* pos_weight,
                 uint16_t* out_bf16);

// Append tokens (batched Prefill or single-token Split-K Decode) into the active slot.
// - pos3_opt: optional flat [3, count] row-major M-RoPE positions (nullptr -> sequential text)
// - img_offsets / img_counts / img_embeds_bf16: optional spliced BF16 vision token embeddings
// - out_next_token: greedy argmax token id (via 24-byte TPU ArgMax readback when out_logits_opt==nullptr)
// - out_logits_opt: optional [vocab_size] float32 full logits
bool cv_q36m_append(void* handle,
                    const int32_t* token_ids, int count,
                    const int32_t* pos3_opt,
                    int num_images, const int32_t* img_offsets,
                    const int32_t* img_counts, const uint16_t* img_embeds_bf16,
                    int* out_next_token, float* out_logits_opt);

// Advance 1..4 distinct, positive session IDs. Returns greedy next tokens in input order.
bool cv_q36m_supports_batch(void* handle);
bool cv_q36m_step_batch(void* handle, const int32_t* slots, const int32_t* tokens,
                        int count, int32_t* result);

// Host-RAM binary snapshot / restore for Prefix Cache.
size_t cv_q36m_snapshot_size(void* handle);
bool cv_q36m_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes);
bool cv_q36m_snapshot_restore(void* handle, const uint8_t* src, size_t bytes);

#ifdef __cplusplus
}
#endif
