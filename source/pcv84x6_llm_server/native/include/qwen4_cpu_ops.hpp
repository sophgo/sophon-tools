#pragma once
// CPU-side Qwen4-35B-A3B auxiliary operators (Tier 1 + Tier 2):
// - Native uint64 16-head PLE N-gram hashing + ARM64 NEON W4 row unpacking
// - ARM64 NEON W8 grouped token embedding unpacking
// - Exact 1D & 3D M-RoPE (128K text + VLM image patches)
// - Vision pixel normalization & 2D axial rotary table
#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace cv84x6 {
namespace q4cpu {

constexpr uint32_t kPleW4Magic = 0x504C4534u;  // "PLE4"
constexpr uint32_t kPleW4Version = 1u;
constexpr uint32_t kPleW4HeaderBytes = 256u;
constexpr uint32_t kPleW4RowStride = 66u;      // 64B packed nibbles + 2B fp16 scale
constexpr uint32_t kPleMaxHeads = 16u;
constexpr uint32_t kPleHeadDim = 128u;

constexpr uint32_t kEmbedW8Magic = 0x454D4238u;  // "EMB8"
constexpr uint32_t kEmbedW8Version = 1u;
constexpr uint32_t kEmbedW8HeaderBytes = 64u;
constexpr uint32_t kEmbedGroupSize = 128u;

struct PleW4Header {
  uint32_t magic;
  uint32_t version;
  uint32_t eos_id;
  uint32_t vocab_size;
  uint32_t num_heads;
  uint32_t head_dim;
  uint32_t row_stride;
  uint32_t data_offset;
  uint64_t multipliers[3];
  uint32_t head_vocab_sizes[kPleMaxHeads];
  uint64_t head_offsets[kPleMaxHeads];
  uint64_t total_rows;
};
static_assert(sizeof(PleW4Header) == kPleW4HeaderBytes, "PleW4Header must be 256 bytes");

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

// Match CV84X6 TPU hardware tpu.Cast(f32 -> bf16) rounding mode:
// Round-Half-Away-From-Zero ((u + 0x8000u) >> 16), ensuring bit-exact parity
// with on-TPU ple_quad / token_embedding / qwen4_decode_prep subgraphs.
inline uint16_t f32_to_bf16(float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  return static_cast<uint16_t>((u + 0x8000u) >> 16);
}

inline float bf16_to_f32(uint16_t b) {
  uint32_t u = static_cast<uint32_t>(b) << 16;
  float f;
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
  float out;
  std::memcpy(&out, &f, 4);
  return out;
}

inline bool validate_ple_header(const PleW4Header& hdr, uint64_t file_bytes) {
  if (hdr.magic != kPleW4Magic || hdr.version != kPleW4Version) return false;
  if (hdr.num_heads == 0 || hdr.num_heads > kPleMaxHeads || (hdr.num_heads & 1u) != 0) return false;
  if (hdr.head_dim != kPleHeadDim || hdr.row_stride != kPleW4RowStride) return false;
  if (hdr.data_offset < kPleW4HeaderBytes) return false;
  if (hdr.total_rows == 0 || file_bytes < hdr.data_offset) return false;
  if (hdr.total_rows > (file_bytes - hdr.data_offset) / hdr.row_stride) return false;
  if (file_bytes != hdr.data_offset + hdr.total_rows * hdr.row_stride) return false;
  for (uint32_t h = 0; h < hdr.num_heads; ++h) {
    if (hdr.head_vocab_sizes[h] == 0) return false;
    if (hdr.head_offsets[h] > hdr.total_rows) return false;
    if (hdr.head_vocab_sizes[h] > hdr.total_rows - hdr.head_offsets[h]) return false;
  }
  return true;
}

inline bool validate_embed_header(const EmbedW8Header& hdr, uint64_t file_bytes,
                                  uint32_t expected_vocab, uint32_t expected_hidden) {
  if (hdr.magic != kEmbedW8Magic || hdr.version != kEmbedW8Version) return false;
  if (hdr.vocab_size != expected_vocab || hdr.hidden_size != expected_hidden) return false;
  if (hdr.group_size != kEmbedGroupSize || hdr.hidden_size % hdr.group_size != 0) return false;
  const uint32_t expected_stride = hdr.hidden_size + (hdr.hidden_size / hdr.group_size) * 2u;
  if (hdr.row_stride != expected_stride || hdr.data_offset < kEmbedW8HeaderBytes) return false;
  if (file_bytes != uint64_t(hdr.data_offset) + uint64_t(hdr.vocab_size) * hdr.row_stride) return false;
  return true;
}

// Native uint64 16-head PLE N-gram hash (exact match with Qwen4AuxGraphs.PleHash & HF reference).
inline void ple_hash_window(const PleW4Header& hdr, int32_t tok, int32_t prev, int32_t older,
                            uint32_t* out_rows) {
  const uint64_t w0 = static_cast<uint64_t>(static_cast<uint32_t>(tok));
  const uint64_t w1 = static_cast<uint64_t>(static_cast<uint32_t>(prev));
  const uint64_t w2 = static_cast<uint64_t>(
      static_cast<uint32_t>(prev == static_cast<int32_t>(hdr.eos_id) ? static_cast<int32_t>(hdr.eos_id) : older));
  const uint64_t a = w0 * hdr.multipliers[0];
  const uint64_t b = w1 * hdr.multipliers[1];
  const uint64_t c = w2 * hdr.multipliers[2];
  const uint64_t h2 = a ^ b;
  const uint64_t h3 = h2 ^ c;
  const uint32_t half = hdr.num_heads / 2u;
  for (uint32_t h = 0; h < half; ++h) {
    out_rows[h] = static_cast<uint32_t>(h2 % hdr.head_vocab_sizes[h]);
  }
  for (uint32_t h = half; h < hdr.num_heads; ++h) {
    out_rows[h] = static_cast<uint32_t>(h3 % hdr.head_vocab_sizes[h]);
  }
}

#if defined(__aarch64__)
inline uint16x4_t f32x4_to_bf16x4_tpu(float32x4_t f) {
  uint32x4_t u = vreinterpretq_u32_f32(f);
  return vshrn_n_u32(vaddq_u32(u, vdupq_n_u32(0x8000u)), 16);
}
#endif

// Unpack one 66-byte PLE W4 row ([64B nibbles | 2B fp16 scale]) into 128 BF16 values.
inline void ple_unpack_row_bf16(const uint8_t* row_66b, uint16_t* dst_128_bf16) {
  uint16_t scale_u16 = 0;
  std::memcpy(&scale_u16, row_66b + 64, 2);
  const float sc = fp16_to_f32(scale_u16);

#if defined(__aarch64__)
  // Build 16-entry BF16 LUT indexed by unsigned 4-bit two's complement nibble (0..7, -8..-1)
  static const float kNibbleVals[16] = {
      0.f, 1.f, 2.f, 3.f, 4.f, 5.f, 6.f, 7.f,
      -8.f, -7.f, -6.f, -5.f, -4.f, -3.f, -2.f, -1.f};
  const float32x4_t vsc = vdupq_n_f32(sc);
  uint16x8_t lut0 = vcombine_u16(
      f32x4_to_bf16x4_tpu(vmulq_f32(vld1q_f32(kNibbleVals + 0), vsc)),
      f32x4_to_bf16x4_tpu(vmulq_f32(vld1q_f32(kNibbleVals + 4), vsc)));
  uint16x8_t lut1 = vcombine_u16(
      f32x4_to_bf16x4_tpu(vmulq_f32(vld1q_f32(kNibbleVals + 8), vsc)),
      f32x4_to_bf16x4_tpu(vmulq_f32(vld1q_f32(kNibbleVals + 12), vsc)));
  uint8x16_t lut_lo = vuzp1q_u8(vreinterpretq_u8_u16(lut0), vreinterpretq_u8_u16(lut1));
  uint8x16_t lut_hi = vuzp2q_u8(vreinterpretq_u8_u16(lut0), vreinterpretq_u8_u16(lut1));

  const uint8x16_t mask0f = vdupq_n_u8(0x0Fu);
  uint8_t* out_b = reinterpret_cast<uint8_t*>(dst_128_bf16);
  for (int blk = 0; blk < 4; ++blk) {
    uint8x16_t packed = vld1q_u8(row_66b + blk * 16);
    uint8x16_t lo = vandq_u8(packed, mask0f);
    uint8x16_t hi = vshrq_n_u8(packed, 4);
    uint8x16_t idx0 = vzip1q_u8(lo, hi);
    uint8x16_t idx1 = vzip2q_u8(lo, hi);
    uint8x16x2_t res0{{vqtbl1q_u8(lut_lo, idx0), vqtbl1q_u8(lut_hi, idx0)}};
    uint8x16x2_t res1{{vqtbl1q_u8(lut_lo, idx1), vqtbl1q_u8(lut_hi, idx1)}};
    vst2q_u8(out_b + blk * 64 + 0, res0);
    vst2q_u8(out_b + blk * 64 + 32, res1);
  }
#else
  uint16_t lut[16];
  for (int i = 0; i < 16; ++i) {
    int signed_c = (i < 8) ? i : (i - 16);
    lut[i] = f32_to_bf16(static_cast<float>(signed_c) * sc);
  }
  for (int j = 0; j < 64; ++j) {
    uint8_t b = row_66b[j];
    dst_128_bf16[j * 2 + 0] = lut[b & 0x0Fu];
    dst_128_bf16[j * 2 + 1] = lut[b >> 4];
  }
#endif
}

// Lookup 16 PLE heads for one token window and unpack to 2048 BF16 values.
inline void ple_lookup_token_bf16(const PleW4Header& hdr, const uint8_t* const head_ptrs[kPleMaxHeads],
                                  int32_t tok, int32_t prev, int32_t older, uint16_t* dst_2048_bf16) {
  uint32_t rows[kPleMaxHeads];
  ple_hash_window(hdr, tok, prev, older, rows);
  for (uint32_t h = 0; h < hdr.num_heads; ++h) {
    const uint8_t* row_ptr = head_ptrs[h] + static_cast<size_t>(rows[h]) * hdr.row_stride;
    ple_unpack_row_bf16(row_ptr, dst_2048_bf16 + h * kPleHeadDim);
  }
}

// Unpack one W8 grouped embedding row ([hidden B int8 | (hidden/128)*2 B fp16 scales]) to BF16.
inline void embed_unpack_row_bf16(const uint8_t* row_bytes, int hidden_size, uint16_t* dst_bf16) {
  const int groups = hidden_size / static_cast<int>(kEmbedGroupSize);
  const int8_t* codes = reinterpret_cast<const int8_t*>(row_bytes);
  const uint8_t* scales_ptr = row_bytes + hidden_size;
  for (int g = 0; g < groups; ++g) {
    uint16_t sc_u16 = 0;
    std::memcpy(&sc_u16, scales_ptr + g * 2, 2);
    const float sc = fp16_to_f32(sc_u16);
    const int8_t* cg = codes + g * static_cast<int>(kEmbedGroupSize);
    uint16_t* dg = dst_bf16 + g * static_cast<int>(kEmbedGroupSize);
#if defined(__aarch64__)
    const float32x4_t vsc = vdupq_n_f32(sc);
    for (int i = 0; i < 128; i += 16) {
      int8x16_t s8 = vld1q_s8(cg + i);
      int16x8_t lo16 = vmovl_s8(vget_low_s8(s8));
      int16x8_t hi16 = vmovl_s8(vget_high_s8(s8));
      uint16x4_t b0 = f32x4_to_bf16x4_tpu(vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(lo16))), vsc));
      uint16x4_t b1 = f32x4_to_bf16x4_tpu(vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(lo16))), vsc));
      uint16x4_t b2 = f32x4_to_bf16x4_tpu(vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(hi16))), vsc));
      uint16x4_t b3 = f32x4_to_bf16x4_tpu(vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(hi16))), vsc));
      vst1q_u16(dg + i + 0, vcombine_u16(b0, b1));
      vst1q_u16(dg + i + 8, vcombine_u16(b2, b3));
    }
#else
    for (int i = 0; i < 128; ++i) {
      dg[i] = f32_to_bf16(static_cast<float>(cg[i]) * sc);
    }
#endif
  }
}

// 1D & 3D M-RoPE engine matching Qwen4AuxGraphs.TextPositions & MultimodalPositionStep.
struct MRopeCpu {
  static constexpr int kRotDim = 64;
  static constexpr int kHalfDim = 32;
  float inv_freq[kHalfDim]{};
  uint8_t axis[kHalfDim]{};
  int feat_h = 8;
  int feat_w = 8;

  void init(double rope_theta = 10000000.0, int sec0 = 11, int sec1 = 11, int sec2 = 10,
            int fh = 8, int fw = 8) {
    (void)sec0;
    feat_h = fh;
    feat_w = fw;
    const float theta_f = static_cast<float>(rope_theta);
    for (int j = 0; j < kHalfDim; ++j) {
      // Match PyTorch TextPositions exactly: 1 / (theta ** (arange(0, 64, 2).float() / 64))
      inv_freq[j] = 1.0f / std::pow(theta_f, static_cast<float>(2 * j) / static_cast<float>(kRotDim));
      axis[j] = 0;
    }
    for (int idx = 1; idx < sec1 * 3 && idx < kHalfDim; idx += 3) axis[idx] = 1;
    for (int idx = 2; idx < sec2 * 3 && idx < kHalfDim; idx += 3) axis[idx] = 2;
  }

  int32_t step(int32_t cursor, int32_t patch,
               float cos_f32[kRotDim], float sin_f32[kRotDim],
               uint16_t cos_bf16[kRotDim], uint16_t sin_bf16[kRotDim]) const {
    const int n_patches = feat_h * feat_w;
    if (patch < 0) {
      const float p = static_cast<float>(cursor);
      for (int j = 0; j < kHalfDim; ++j) {
        const float ph = p * inv_freq[j];
        const float c = std::cos(ph);
        const float s = std::sin(ph);
        if (cos_f32) cos_f32[j] = cos_f32[j + kHalfDim] = c;
        if (sin_f32) sin_f32[j] = sin_f32[j + kHalfDim] = s;
        if (cos_bf16) cos_bf16[j] = cos_bf16[j + kHalfDim] = f32_to_bf16(c);
        if (sin_bf16) sin_bf16[j] = sin_bf16[j + kHalfDim] = f32_to_bf16(s);
      }
      return cursor + 1;
    }
    const int r = patch / feat_w;
    const int col = patch % feat_w;
    const float p3[3] = {
        static_cast<float>(cursor),
        static_cast<float>(cursor + r),
        static_cast<float>(cursor + col),
    };
    for (int j = 0; j < kHalfDim; ++j) {
      const float ph = p3[axis[j]] * inv_freq[j];
      const float c = std::cos(ph);
      const float s = std::sin(ph);
      if (cos_f32) cos_f32[j] = cos_f32[j + kHalfDim] = c;
      if (sin_f32) sin_f32[j] = sin_f32[j + kHalfDim] = s;
      if (cos_bf16) cos_bf16[j] = cos_bf16[j + kHalfDim] = f32_to_bf16(c);
      if (sin_bf16) sin_bf16[j] = sin_bf16[j + kHalfDim] = f32_to_bf16(s);
    }
    return (patch == n_patches - 1) ? (cursor + (feat_h > feat_w ? feat_h : feat_w)) : cursor;
  }
};

// CPU replacement for vision_normalize (mean=0.5, std=0.5) & vision_positions (grid 16x16, merge 2, head_dim 72).
inline void vision_normalize_cpu(const float* pixels_256x1536, float* norm_256x1536,
                                 size_t count = 256u * 1536u) {
  constexpr float kInv255 = 1.0f / 255.0f;
  for (size_t i = 0; i < count; ++i) {
    norm_256x1536[i] = (pixels_256x1536[i] * kInv255 - 0.5f) * 2.0f;
  }
}

inline void vision_positions_cpu(float* vcos_256x72, float* vsin_256x72,
                                 int height = 16, int width = 16, int merge = 2,
                                 int head_dim = 72, double theta = 10000.0) {
  const int half = head_dim / 2;   // 36
  const int freqs = half / 2;      // 18
  float inv[32];
  for (int k = 0; k < freqs; ++k) {
    inv[k] = static_cast<float>(1.0 / std::pow(theta, (2.0 * k) / static_cast<double>(half)));
  }
  int row_idx = 0;
  for (int by = 0; by < height / merge; ++by) {
    for (int bx = 0; bx < width / merge; ++bx) {
      for (int sy = 0; sy < merge; ++sy) {
        for (int sx = 0; sx < merge; ++sx) {
          const float r = static_cast<float>(by * merge + sy);
          const float c = static_cast<float>(bx * merge + sx);
          float* co = vcos_256x72 + static_cast<size_t>(row_idx) * head_dim;
          float* so = vsin_256x72 + static_cast<size_t>(row_idx) * head_dim;
          for (int k = 0; k < freqs; ++k) {
            const float pr = r * inv[k];
            const float pc = c * inv[k];
            co[k] = co[half + k] = std::cos(pr);
            so[k] = so[half + k] = std::sin(pr);
            co[freqs + k] = co[half + freqs + k] = std::cos(pc);
            so[freqs + k] = so[half + freqs + k] = std::sin(pc);
          }
          ++row_idx;
        }
      }
    }
  }
}

inline void cpu_dsb_sy() {
#if defined(__aarch64__)
  asm volatile("dsb sy" ::: "memory");
#else
  __sync_synchronize();
#endif
}

}  // namespace q4cpu
}  // namespace cv84x6
