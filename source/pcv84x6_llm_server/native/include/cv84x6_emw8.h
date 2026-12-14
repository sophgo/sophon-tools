#pragma once
// Legacy EMW8: unsigned codes biased by 128. EMB8 uses signed codes.
#include <cstdint>
#include <cstring>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace cv84x6::emw8 {

constexpr uint32_t kEmbedW8Magic = 0x38574D45u;  // "EMW8"
constexpr uint32_t kEmbedW8Version = 1u;
constexpr uint32_t kEmbedW8HeaderBytes = 64u;
constexpr uint32_t kEmbedGroupSize = 128u;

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
  const uint64_t expected_stride = uint64_t(hdr.hidden_size) + (hdr.hidden_size / hdr.group_size) * 2u;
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

}  // namespace cv84x6::emw8
