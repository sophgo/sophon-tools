#pragma once
// CPU-side Qwen4-35B-A3B auxiliary operators (Tier 1 + Tier 2):
// - Native uint64 16-head PLE N-gram hashing + ARM64 NEON W4 row unpacking
// - ARM64 NEON W8 grouped token embedding unpacking
// - Exact 1D & 3D M-RoPE (128K text + VLM image patches)
// - Vision pixel normalization & 2D axial rotary table
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace cv84x6 {
namespace q4cpu {

// PLEB v1 keeps the 256-byte hash descriptor (including per-head row
// offsets) and stores unmodified little-endian BF16[128] rows at byte 256.
constexpr uint32_t kPleBf16Magic = 0x42454c50u;
constexpr uint32_t kPleBf16RowStride = 256u;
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
  if (hdr.version != 1 || hdr.num_heads != kPleMaxHeads || hdr.head_dim != kPleHeadDim ||
      hdr.total_rows > UINT32_MAX) return false;
  if (hdr.magic == kPleBf16Magic) {
    if (hdr.row_stride != kPleBf16RowStride || hdr.data_offset != sizeof(hdr)) return false;
  } else if (hdr.magic != kPleW4Magic || hdr.row_stride != kPleW4RowStride ||
             hdr.data_offset < kPleW4HeaderBytes) return false;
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

inline void ple_unpack_row_bf16(const PleW4Header& hdr, const uint8_t* row, uint16_t* dst) {
  if (hdr.magic == kPleBf16Magic) std::memcpy(dst, row, kPleBf16RowStride);
  else ple_unpack_row_bf16(row, dst);
}

// Lookup 16 PLE heads for one token window and unpack to 2048 BF16 values.
inline void ple_lookup_token_bf16(const PleW4Header& hdr, const uint8_t* const head_ptrs[kPleMaxHeads],
                                  int32_t tok, int32_t prev, int32_t older, uint16_t* dst_2048_bf16) {
  uint32_t rows[kPleMaxHeads];
  ple_hash_window(hdr, tok, prev, older, rows);
  const uint8_t* ptrs[kPleMaxHeads];
  for (uint32_t h = 0; h < hdr.num_heads; ++h) {
    ptrs[h] = head_ptrs[h] + static_cast<size_t>(rows[h]) * hdr.row_stride;
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(ptrs[h], 0, 0);
    __builtin_prefetch(ptrs[h] + 64, 0, 0);
#endif
  }
  for (uint32_t h = 0; h < hdr.num_heads; ++h) {
    ple_unpack_row_bf16(hdr, ptrs[h], dst_2048_bf16 + h * kPleHeadDim);
  }
}

// FNV-1a 64-bit checksum helper (used to bind hot snapshots to exact ple_w4.bin and detect corruption).
inline uint64_t fnv1a_64_update(uint64_t h, const void* data, size_t len) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < len; ++i) {
    h ^= static_cast<uint64_t>(p[i]);
    h *= 1099511628211ULL;
  }
  return h;
}

inline uint64_t fnv1a_64(const void* data, size_t len) {
  return fnv1a_64_update(14695981039346656037ULL, data, len);
}

inline uint64_t compute_ple_header_hash(const PleW4Header& hdr) {
  uint64_t h = 14695981039346656037ULL;
  h = fnv1a_64_update(h, &hdr.eos_id, sizeof(hdr.eos_id));
  h = fnv1a_64_update(h, &hdr.vocab_size, sizeof(hdr.vocab_size));
  h = fnv1a_64_update(h, &hdr.num_heads, sizeof(hdr.num_heads));
  h = fnv1a_64_update(h, hdr.multipliers, sizeof(hdr.multipliers));
  h = fnv1a_64_update(h, hdr.head_vocab_sizes, sizeof(hdr.head_vocab_sizes));
  h = fnv1a_64_update(h, hdr.head_offsets, sizeof(hdr.head_offsets));
  h = fnv1a_64_update(h, &hdr.total_rows, sizeof(hdr.total_rows));
  return h;
}

constexpr uint32_t kPleHotCacheMagic = 0x43484C50u;  // "PLHC"
constexpr uint32_t kPleHotCacheVersion = 1u;

struct PleHotCacheHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t row_stride;
  uint32_t reserved;
  uint64_t ple_total_rows;
  uint64_t ple_file_bytes;
  uint64_t ple_hdr_hash;
  uint64_t num_entries;
  uint64_t payload_checksum;
  uint64_t reserved2;
};
static_assert(sizeof(PleHotCacheHeader) == 64, "PleHotCacheHeader must be 64 bytes");

// Thread-safe Bigram-prioritized compact 8-way set-associative Clock-LRU row cache for W4 or BF16 PLE rows.
// Storage overhead: 36B metadata + 8*66B data = 564B per set => 70.5 B/row (~15.23M rows/GiB, ~30.46M rows/2GiB).
// Splits capacity into a protected Bigram partition (heads 0..7, default 60%) and a Trigram partition (heads 8..15, 40%)
// so cold Trigram bursts cannot evict high-reuse Bigram rows.
class PleRowCache {
 public:
  static constexpr uint32_t kWays = 8u;
  static constexpr uint32_t kTagValid = 0x80000000u;
  static constexpr uint32_t kTagRef = 0x40000000u;
  static constexpr uint32_t kTagKeyMask = 0x3FFFFFFFu;
  static constexpr size_t kNumStripes = 256u;

  struct SetMeta {
    uint32_t tags[kWays];
    uint8_t hand;
    uint8_t pad[3];
  };
  static_assert(sizeof(SetMeta) == 36, "SetMeta must be 36 bytes");

  struct Partition {
    std::vector<SetMeta> meta;
    std::vector<uint8_t> owned;
    uint8_t* rows = nullptr;
    size_t num_sets = 0;
    uint32_t row_stride = 0;
    std::atomic<uint64_t> used_rows{0};
    std::array<std::mutex, kNumStripes> stripes{};

    void clear() {
      meta.clear();
      meta.shrink_to_fit();
      rows = nullptr;
      owned.clear();
      owned.shrink_to_fit();
      num_sets = 0;
      row_stride = 0;
      used_rows.store(0, std::memory_order_relaxed);
    }

    void init(uint64_t budget_bytes, uint32_t stride, uint8_t* storage) {
      clear();
      if (budget_bytes == 0 || stride == 0) return;
      const uint64_t set_bytes = sizeof(SetMeta) + uint64_t(kWays) * stride;
      const uint64_t nsets = budget_bytes / set_bytes;
      if (nsets == 0) return;
      row_stride = stride;
      num_sets = static_cast<size_t>(nsets);
      meta.assign(num_sets, SetMeta{});
      if (!storage) owned.resize(num_sets * kWays * row_stride);
      rows = storage ? storage : owned.data();
      used_rows.store(0, std::memory_order_relaxed);
    }

    inline size_t set_index(uint32_t key) const {
      uint32_t x = key * 2654435761u;
      x ^= x >> 16;
      x *= 2246822519u;
      x ^= x >> 13;
      return static_cast<size_t>((uint64_t(x) * uint64_t(num_sets)) >> 32);
    }

    bool lookup(uint32_t key, uint8_t* dst_row) {
      if (num_sets == 0) return false;
      const size_t s = set_index(key);
      std::lock_guard<std::mutex> lk(stripes[s & (kNumStripes - 1u)]);
      SetMeta& sm = meta[s];
      const uint32_t want = kTagValid | key;
      for (uint32_t w = 0; w < kWays; ++w) {
        const uint32_t t = sm.tags[w];
        if ((t & (kTagValid | kTagKeyMask)) == want) {
          sm.tags[w] = t | kTagRef;
          std::memcpy(dst_row, rows + (s * kWays + w) * row_stride, row_stride);
          return true;
        }
      }
      return false;
    }

    bool contains(uint32_t key) {
      if (num_sets == 0) return false;
      const size_t s = set_index(key);
      std::lock_guard<std::mutex> lk(stripes[s & (kNumStripes - 1u)]);
      const SetMeta& sm = meta[s];
      const uint32_t want = kTagValid | key;
      for (uint32_t w = 0; w < kWays; ++w) {
        if ((sm.tags[w] & (kTagValid | kTagKeyMask)) == want) {
          return true;
        }
      }
      return false;
    }

    void insert(uint32_t key, const uint8_t* src_row, bool mark_ref) {
      if (num_sets == 0) return;
      const size_t s = set_index(key);
      std::lock_guard<std::mutex> lk(stripes[s & (kNumStripes - 1u)]);
      SetMeta& sm = meta[s];
      const uint32_t want = kTagValid | key;
      const uint32_t ref_bit = mark_ref ? kTagRef : 0u;
      for (uint32_t w = 0; w < kWays; ++w) {
        if ((sm.tags[w] & (kTagValid | kTagKeyMask)) == want) {
          if (mark_ref) sm.tags[w] = want | kTagRef;
          return;
        }
      }
      uint32_t h = sm.hand & (kWays - 1u);
      for (uint32_t step = 0; step < kWays * 2u; ++step) {
        const uint32_t t = sm.tags[h];
        if ((t & kTagValid) == 0u || (t & kTagRef) == 0u) {
          if ((t & kTagValid) == 0u) used_rows.fetch_add(1, std::memory_order_relaxed);
          sm.tags[h] = want | ref_bit;
          std::memcpy(rows + (s * kWays + h) * row_stride, src_row, row_stride);
          sm.hand = static_cast<uint8_t>((h + 1u) & (kWays - 1u));
          return;
        }
        sm.tags[h] = t & ~kTagRef;
        h = (h + 1u) & (kWays - 1u);
      }
      sm.tags[h] = want | ref_bit;
      std::memcpy(rows + (s * kWays + h) * row_stride, src_row, row_stride);
      sm.hand = static_cast<uint8_t>((h + 1u) & (kWays - 1u));
    }

    uint64_t capacity_rows() const { return uint64_t(num_sets) * kWays; }
    uint64_t memory_bytes() const {
      return uint64_t(meta.size()) * sizeof(SetMeta) + capacity_rows() * row_stride;
    }
  };

  // Partitioning rounds each set count down. A single contiguous payload
  // of this size therefore covers both the split and unsplit configurations.
  static uint64_t payload_bound(uint64_t budget_bytes, uint32_t stride) {
    const uint64_t data_bytes = uint64_t(kWays) * stride;
    return (budget_bytes / (sizeof(SetMeta) + data_bytes)) * data_bytes;
  }

  // Optional non-owning CPU mapping. Only rows with a valid tag may be read.
  bool init(uint64_t budget_bytes, uint32_t row_stride,
            uint32_t bigram_boundary = 0, int bigram_pct = 60,
            uint8_t* storage = nullptr, uint64_t storage_bytes = 0) {
    clear();
    if (budget_bytes == 0 || row_stride == 0) return true;
    if (storage && storage_bytes < payload_bound(budget_bytes, row_stride)) return false;
    row_stride_ = row_stride;
    bigram_boundary_ = bigram_boundary;
    if (bigram_boundary > 0 && bigram_pct > 0 && bigram_pct < 100) {
      const uint64_t bi_budget = (budget_bytes * static_cast<uint64_t>(bigram_pct)) / 100ull;
      const uint64_t tri_budget = budget_bytes - bi_budget;
      const uint64_t set_bytes = sizeof(SetMeta) + uint64_t(kWays) * row_stride;
      if (bi_budget >= set_bytes && tri_budget >= set_bytes) {
        dual_partition_ = true;
        bigram_part_.init(bi_budget, row_stride, storage);
        if (storage) storage += bigram_part_.capacity_rows() * row_stride;
        trigram_part_.init(tri_budget, row_stride, storage);
        return true;
      }
    }
    dual_partition_ = false;
    bigram_part_.init(budget_bytes, row_stride, storage);
    return true;
  }

  void clear() {
    bigram_part_.clear();
    trigram_part_.clear();
    row_stride_ = 0;
    bigram_boundary_ = 0;
    dual_partition_ = false;
  }

  bool enabled() const { return bigram_part_.num_sets > 0 || trigram_part_.num_sets > 0; }
  bool is_dual_partition() const { return dual_partition_; }
  uint32_t bigram_boundary() const { return bigram_boundary_; }
  uint64_t capacity_rows() const { return bigram_part_.capacity_rows() + trigram_part_.capacity_rows(); }
  uint64_t bigram_capacity_rows() const { return bigram_part_.capacity_rows(); }
  uint64_t trigram_capacity_rows() const { return trigram_part_.capacity_rows(); }
  uint64_t used_rows() const {
    return bigram_part_.used_rows.load(std::memory_order_relaxed) +
           trigram_part_.used_rows.load(std::memory_order_relaxed);
  }
  uint64_t bigram_used_rows() const { return bigram_part_.used_rows.load(std::memory_order_relaxed); }
  uint64_t trigram_used_rows() const { return trigram_part_.used_rows.load(std::memory_order_relaxed); }
  uint64_t memory_bytes() const { return bigram_part_.memory_bytes() + trigram_part_.memory_bytes(); }

  inline bool lookup(uint32_t key, uint8_t* dst_row) {
    if (key > kTagKeyMask) return false;
    return part_for(key).lookup(key, dst_row);
  }

  inline bool contains(uint32_t key) {
    if (key > kTagKeyMask) return false;
    return part_for(key).contains(key);
  }

  inline void insert(uint32_t key, const uint8_t* src_row, bool mark_ref = true) {
    if (key > kTagKeyMask) return;
    part_for(key).insert(key, src_row, mark_ref);
  }

  // Atomically save compact hot-cache snapshot (.ple_hot_cache_v1.bin).
  // Prioritizes referenced (hot) Bigram rows, then referenced Trigram rows, then remaining valid rows.
  bool save_hot_snapshot(const std::string& path, const PleW4Header& hdr,
                         uint64_t ple_file_bytes, uint64_t max_bytes) {
    if (!enabled() || row_stride_ != hdr.row_stride || path.empty()) return false;
    const size_t record_bytes = sizeof(uint32_t) + row_stride_;
    const uint64_t max_entries = (max_bytes > sizeof(PleHotCacheHeader))
                                     ? (max_bytes - sizeof(PleHotCacheHeader)) / record_bytes
                                     : 0ull;
    if (max_entries == 0) return false;

    const std::string tmp_path = path + ".tmp." + std::to_string(static_cast<unsigned long>(::getpid()));
    int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;

    auto write_all = [&](const void* buf, size_t len) -> bool {
      const uint8_t* p = static_cast<const uint8_t*>(buf);
      size_t done = 0;
      while (done < len) {
        ssize_t n = ::write(fd, p + done, len - done);
        if (n <= 0) return false;
        done += static_cast<size_t>(n);
      }
      return true;
    };

    PleHotCacheHeader sh{};
    sh.magic = kPleHotCacheMagic;
    sh.version = kPleHotCacheVersion;
    sh.row_stride = row_stride_;
    sh.ple_total_rows = hdr.total_rows;
    sh.ple_file_bytes = ple_file_bytes;
    sh.ple_hdr_hash = compute_ple_header_hash(hdr);
    if (!write_all(&sh, sizeof(sh))) {
      ::close(fd);
      ::unlink(tmp_path.c_str());
      return false;
    }

    uint64_t written = 0;
    uint64_t checksum = 14695981039346656037ULL;
    std::vector<uint8_t> out_buf;
    out_buf.reserve(256u * 1024u);

    auto flush_buf = [&]() -> bool {
      if (out_buf.empty()) return true;
      checksum = fnv1a_64_update(checksum, out_buf.data(), out_buf.size());
      bool ok = write_all(out_buf.data(), out_buf.size());
      out_buf.clear();
      return ok;
    };

    auto dump_part = [&](Partition& part, bool ref_only) -> bool {
      for (size_t s = 0; s < part.num_sets && written < max_entries; ++s) {
        std::lock_guard<std::mutex> lk(part.stripes[s & (kNumStripes - 1u)]);
        const SetMeta& sm = part.meta[s];
        for (uint32_t w = 0; w < kWays && written < max_entries; ++w) {
          const uint32_t t = sm.tags[w];
          if ((t & kTagValid) == 0u) continue;
          const bool is_ref = ((t & kTagRef) != 0u);
          if (ref_only != is_ref) continue;
          const uint32_t key = t & kTagKeyMask;
          const uint8_t* row_p = part.rows + (s * kWays + w) * row_stride_;
          const size_t pos = out_buf.size();
          out_buf.resize(pos + record_bytes);
          std::memcpy(out_buf.data() + pos, &key, 4);
          std::memcpy(out_buf.data() + pos + 4, row_p, row_stride_);
          ++written;
          if (out_buf.size() >= 256u * 1024u) {
            if (!flush_buf()) return false;
          }
        }
      }
      return true;
    };

    bool ok = dump_part(bigram_part_, true);
    if (ok && dual_partition_) ok = dump_part(trigram_part_, true);
    if (ok) ok = dump_part(bigram_part_, false);
    if (ok && dual_partition_) ok = dump_part(trigram_part_, false);
    if (ok) ok = flush_buf();
    if (ok) {
      sh.num_entries = written;
      sh.payload_checksum = checksum;
      if (::lseek(fd, 0, SEEK_SET) != 0 || !write_all(&sh, sizeof(sh))) ok = false;
    }
    if (ok && ::fsync(fd) != 0) ok = false;
    ::close(fd);
    if (!ok || ::rename(tmp_path.c_str(), path.c_str()) != 0) {
      ::unlink(tmp_path.c_str());
      return false;
    }
    return true;
  }

  // Stream a hot-cache snapshot sequentially into the cache in small chunks,
  // calling yield_cb() before each chunk so foreground inference has zero eMMC bus contention.
  bool load_hot_snapshot_chunked(const std::string& path, const PleW4Header& hdr,
                                 uint64_t ple_file_bytes,
                                 const std::function<bool()>& should_stop,
                                 const std::function<void()>& yield_if_busy,
                                 uint64_t* out_loaded_rows = nullptr) {
    if (out_loaded_rows) *out_loaded_rows = 0;
    if (!enabled() || row_stride_ != hdr.row_stride || path.empty()) return false;
    const size_t record_bytes = sizeof(uint32_t) + row_stride_;
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(PleHotCacheHeader))) {
      ::close(fd);
      return false;
    }
    PleHotCacheHeader sh{};
    if (::pread(fd, &sh, sizeof(sh), 0) != static_cast<ssize_t>(sizeof(sh))) {
      ::close(fd);
      return false;
    }
    const uint64_t expected_hdr_hash = compute_ple_header_hash(hdr);
    const uint64_t payload = uint64_t(st.st_size) - sizeof(sh);
    if (sh.magic != kPleHotCacheMagic || sh.version != kPleHotCacheVersion ||
        sh.row_stride != row_stride_ || sh.ple_total_rows != hdr.total_rows ||
        sh.ple_file_bytes != ple_file_bytes || sh.ple_hdr_hash != expected_hdr_hash ||
        payload % record_bytes || sh.num_entries != payload / record_bytes) {
      ::close(fd);
      return false;
    }
    // Note: advise sequential read for maximum ~250 MB/s eMMC throughput!
    ::posix_fadvise(fd, 0, st.st_size, POSIX_FADV_SEQUENTIAL);

    constexpr size_t kChunkRecords = 8192u;
    std::vector<uint8_t> buf(kChunkRecords * record_bytes);
    // Validate before publishing even one row: foreground lookups can run
    // during warmup, and rolling back after a bad checksum would be too late.
    // The writer uses atomic rename, so both passes read the same open inode.
    uint64_t checksum = 14695981039346656037ULL;
    for (int pass = 0; pass < 2; ++pass) {
      uint64_t done = 0;
      while (done < sh.num_entries) {
        if (should_stop && should_stop()) {
          ::close(fd);
          return true;
        }
        if (yield_if_busy) yield_if_busy();
        if (should_stop && should_stop()) {
          ::close(fd);
          return true;
        }
        const size_t batch = std::min<uint64_t>(kChunkRecords, sh.num_entries - done);
        const size_t want = batch * record_bytes;
        for (size_t got = 0; got < want;) {
          const auto off = sizeof(sh) + done * record_bytes + got;
          ssize_t n = ::pread(fd, buf.data() + got, want - got, static_cast<off_t>(off));
          if (n <= 0) {
            ::close(fd);
            return false;
          }
          got += static_cast<size_t>(n);
        }
        if (pass == 0) {
          checksum = fnv1a_64_update(checksum, buf.data(), want);
        } else {
          for (size_t i = 0; i < batch; ++i) {
            uint32_t key;
            const auto* record = buf.data() + i * record_bytes;
            std::memcpy(&key, record, sizeof key);
            if (key < hdr.total_rows) insert(key, record + sizeof key, /*mark_ref=*/true);
          }
          if (out_loaded_rows) *out_loaded_rows = done + batch;
        }
        done += batch;
      }
      if (checksum != sh.payload_checksum) {
        ::close(fd);
        return false;
      }
    }
    ::posix_fadvise(fd, 0, st.st_size, POSIX_FADV_DONTNEED);
    ::close(fd);
    return true;
  }

 private:
  inline Partition& part_for(uint32_t key) {
    if (dual_partition_ && key >= bigram_boundary_) return trigram_part_;
    return bigram_part_;
  }

  Partition bigram_part_{};
  Partition trigram_part_{};
  uint32_t row_stride_ = 0;
  uint32_t bigram_boundary_ = 0;
  bool dual_partition_ = false;
};

// Compact read-only offline static transition table ("PLTR") for Decode speculative PLE prefetch.
// - Unigram table: direct-indexed [vocab_size][max_k] uint32_t (O(1), ~10 ns)
// - Bigram table: sorted array of BigramEntry { uint64_t key=(prev<<32|tok); uint32_t cands[4]; } (binary search, <0.5 us)
constexpr uint32_t kPleTransMagic = 0x52544C50u;  // "PLTR"
constexpr uint32_t kPleTransVersion = 1u;
constexpr uint32_t kPleTransInvalidTok = 0xFFFFFFFFu;
constexpr uint32_t kPleTransBigramK = 4u;

struct PleTransHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t vocab_size;
  uint32_t unigram_k;
  uint32_t bigram_k;
  uint32_t num_bigram_entries;
  uint64_t unigram_offset;
  uint64_t bigram_offset;
  uint64_t file_bytes;
  uint64_t reserved[2];
};
static_assert(sizeof(PleTransHeader) == 64, "PleTransHeader must be 64 bytes");

struct PleTransBigramEntry {
  uint64_t key;  // (uint64_t(prev) << 32) | uint32_t(tok)
  uint32_t cands[kPleTransBigramK];
};
static_assert(sizeof(PleTransBigramEntry) == 24, "PleTransBigramEntry must be 24 bytes");

class PleTransTable {
 public:
  ~PleTransTable() { close(); }

  bool open(const std::string& path) {
    close();
    if (path.empty()) return false;
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(PleTransHeader))) {
      ::close(fd);
      return false;
    }
    const uint64_t fbytes = static_cast<uint64_t>(st.st_size);
    PleTransHeader h{};
    if (::pread(fd, &h, sizeof(h), 0) != static_cast<ssize_t>(sizeof(h))) {
      ::close(fd);
      return false;
    }
    if (h.magic != kPleTransMagic || h.version != kPleTransVersion ||
        h.vocab_size == 0 || h.unigram_k == 0 || h.unigram_k > 12 ||
        h.bigram_k != kPleTransBigramK || h.file_bytes != fbytes) {
      ::close(fd);
      return false;
    }
    const uint64_t uni_bytes = uint64_t(h.vocab_size) * uint64_t(h.unigram_k) * sizeof(uint32_t);
    const uint64_t bi_bytes = uint64_t(h.num_bigram_entries) * sizeof(PleTransBigramEntry);
    if (h.unigram_offset < sizeof(h) || h.unigram_offset % alignof(uint32_t) ||
        h.unigram_offset > fbytes || uni_bytes > fbytes - h.unigram_offset ||
        h.bigram_offset < sizeof(h) || h.bigram_offset % alignof(PleTransBigramEntry) ||
        h.bigram_offset > fbytes || bi_bytes > fbytes - h.bigram_offset) {
      ::close(fd);
      return false;
    }
    void* p = ::mmap(nullptr, static_cast<size_t>(fbytes), PROT_READ, MAP_PRIVATE | MAP_POPULATE, fd, 0);
    if (p == MAP_FAILED) {
      p = ::mmap(nullptr, static_cast<size_t>(fbytes), PROT_READ, MAP_PRIVATE, fd, 0);
    }
    ::close(fd);
    if (p == MAP_FAILED) return false;
    hdr_ = h;
    map_ptr_ = p;
    map_size_ = static_cast<size_t>(fbytes);
    unigram_ = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(p) + h.unigram_offset);
    bigram_ = reinterpret_cast<const PleTransBigramEntry*>(static_cast<const uint8_t*>(p) + h.bigram_offset);
    return true;
  }

  void close() {
    if (map_ptr_) {
      ::munmap(map_ptr_, map_size_);
      map_ptr_ = nullptr;
      map_size_ = 0;
    }
    unigram_ = nullptr;
    bigram_ = nullptr;
    hdr_ = PleTransHeader{};
  }

  bool is_open() const { return map_ptr_ != nullptr; }
  size_t memory_bytes() const { return map_size_; }

  size_t lookup_bigram(int32_t prev, int32_t tok, int32_t* out_cands, size_t max_out) const {
    if (!bigram_ || hdr_.num_bigram_entries == 0 || prev < 0 || tok < 0 || max_out == 0) return 0;
    const uint64_t key = (uint64_t(static_cast<uint32_t>(prev)) << 32) | uint64_t(static_cast<uint32_t>(tok));
    size_t lo = 0, hi = hdr_.num_bigram_entries;
    while (lo < hi) {
      size_t mid = lo + ((hi - lo) >> 1);
      if (bigram_[mid].key < key) lo = mid + 1;
      else hi = mid;
    }
    if (lo >= hdr_.num_bigram_entries || bigram_[lo].key != key) return 0;
    size_t n = 0;
    for (uint32_t i = 0; i < kPleTransBigramK && n < max_out; ++i) {
      const uint32_t c = bigram_[lo].cands[i];
      if (c == kPleTransInvalidTok || c >= hdr_.vocab_size) break;
      out_cands[n++] = static_cast<int32_t>(c);
    }
    return n;
  }

  size_t lookup_unigram(int32_t tok, int32_t* out_cands, size_t max_out) const {
    if (!unigram_ || tok < 0 || static_cast<uint32_t>(tok) >= hdr_.vocab_size || max_out == 0) return 0;
    const uint32_t* row = unigram_ + size_t(tok) * hdr_.unigram_k;
    size_t n = 0;
    for (uint32_t i = 0; i < hdr_.unigram_k && n < max_out; ++i) {
      const uint32_t c = row[i];
      if (c == kPleTransInvalidTok || c >= hdr_.vocab_size) break;
      out_cands[n++] = static_cast<int32_t>(c);
    }
    return n;
  }

 private:
  PleTransHeader hdr_{};
  void* map_ptr_ = nullptr;
  size_t map_size_ = 0;
  const uint32_t* unigram_ = nullptr;
  const PleTransBigramEntry* bigram_ = nullptr;
};

// Lightweight fixed-size online session suffix tracker (zero allocation on hot path, ~384 KB RAM).
// Captures prompt & generation-specific continuations for (prev, tok) -> next and tok -> next.
class SessionTransitionTracker {
 public:
  static constexpr size_t kBiSlots = 4096u;
  static constexpr size_t kUniSlots = 4096u;
  static constexpr size_t kSlotK = 4u;

  struct BiSlot {
    uint64_t key = 0xFFFFFFFFFFFFFFFFULL;
    int32_t cands[kSlotK]{-1, -1, -1, -1};
  };
  struct UniSlot {
    int32_t key = -1;
    int32_t cands[kSlotK]{-1, -1, -1, -1};
  };

  SessionTransitionTracker() : bi_(kBiSlots), uni_(kUniSlots) {}

  void clear() {
    for (auto& s : bi_) s = BiSlot{};
    for (auto& s : uni_) s = UniSlot{};
  }

  void record(int32_t older, int32_t prev, int32_t tok) {
    if (tok < 0) return;
    if (prev >= 0) {
      update_uni(prev, tok);
      if (older >= 0) {
        update_bi(older, prev, tok);
      }
    }
  }

  size_t lookup_bigram(int32_t prev, int32_t tok, int32_t* out, size_t max_out) const {
    if (prev < 0 || tok < 0 || max_out == 0) return 0;
    const uint64_t key = (uint64_t(static_cast<uint32_t>(prev)) << 32) | uint64_t(static_cast<uint32_t>(tok));
    const BiSlot& sl = bi_[bi_hash(key) & (kBiSlots - 1u)];
    if (sl.key != key) return 0;
    size_t n = 0;
    for (size_t i = 0; i < kSlotK && n < max_out; ++i) {
      if (sl.cands[i] >= 0) out[n++] = sl.cands[i];
    }
    return n;
  }

  size_t lookup_unigram(int32_t tok, int32_t* out, size_t max_out) const {
    if (tok < 0 || max_out == 0) return 0;
    const UniSlot& sl = uni_[uni_hash(static_cast<uint32_t>(tok)) & (kUniSlots - 1u)];
    if (sl.key != tok) return 0;
    size_t n = 0;
    for (size_t i = 0; i < kSlotK && n < max_out; ++i) {
      if (sl.cands[i] >= 0) out[n++] = sl.cands[i];
    }
    return n;
  }

 private:
  static inline size_t bi_hash(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    return static_cast<size_t>(k);
  }
  static inline size_t uni_hash(uint32_t k) {
    k *= 2654435761u;
    k ^= k >> 16;
    return static_cast<size_t>(k);
  }

  static inline void push_mru(int32_t cands[kSlotK], int32_t val) {
    size_t pos = kSlotK - 1u;
    for (size_t i = 0; i < kSlotK; ++i) {
      if (cands[i] == val) {
        pos = i;
        break;
      }
    }
    for (size_t i = pos; i > 0; --i) cands[i] = cands[i - 1];
    cands[0] = val;
  }

  void update_bi(int32_t older, int32_t prev, int32_t tok) {
    const uint64_t key = (uint64_t(static_cast<uint32_t>(older)) << 32) | uint64_t(static_cast<uint32_t>(prev));
    BiSlot& sl = bi_[bi_hash(key) & (kBiSlots - 1u)];
    if (sl.key != key) {
      sl.key = key;
      sl.cands[0] = tok;
      for (size_t i = 1; i < kSlotK; ++i) sl.cands[i] = -1;
    } else {
      push_mru(sl.cands, tok);
    }
  }

  void update_uni(int32_t prev, int32_t tok) {
    UniSlot& sl = uni_[uni_hash(static_cast<uint32_t>(prev)) & (kUniSlots - 1u)];
    if (sl.key != prev) {
      sl.key = prev;
      sl.cands[0] = tok;
      for (size_t i = 1; i < kSlotK; ++i) sl.cands[i] = -1;
    } else {
      push_mru(sl.cands, tok);
    }
  }

  std::vector<BiSlot> bi_;
  std::vector<UniSlot> uni_;
};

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
