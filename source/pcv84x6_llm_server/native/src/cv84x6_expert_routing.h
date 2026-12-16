#pragma once

#include "cv84x6_emw8.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace cv84x6 {

// Preserve the router's FP32 sum order across waves. For a token's first
// contribution, start with a multiply. Round to BF16 only on the final wave.
template <int kHidden>
inline void reduce_expert_row(int cnt, const uint16_t* const* r_ptrs, const float* w_vals,
                              bool is_first, bool is_last, float* acc_row, uint16_t* out_row) {
  static_assert(kHidden % 16 == 0);
#if defined(__aarch64__)
  auto to_bf16 = [](float32x4_t f) {
    return vshrn_n_u32(vaddq_u32(vreinterpretq_u32_f32(f), vdupq_n_u32(0x8000u)), 16);
  };
  for (int h = 0; h < kHidden; h += 16) {
    float32x4_t a0, a1, a2, a3;
    int k = 0;
    if (is_first) {
      const uint16_t* r0 = r_ptrs[0] + h;
      const float32x4_t vw0 = vdupq_n_f32(w_vals[0]);
      uint16x8_t b0 = vld1q_u16(r0);
      uint16x8_t b1 = vld1q_u16(r0 + 8);
      a0 = vmulq_f32(vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(b0), 16)), vw0);
      a1 = vmulq_f32(vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(b0), 16)), vw0);
      a2 = vmulq_f32(vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(b1), 16)), vw0);
      a3 = vmulq_f32(vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(b1), 16)), vw0);
      k = 1;
    } else {
      const float* ap = acc_row + h;
      a0 = vld1q_f32(ap);
      a1 = vld1q_f32(ap + 4);
      a2 = vld1q_f32(ap + 8);
      a3 = vld1q_f32(ap + 12);
    }
    for (; k < cnt; ++k) {
      const uint16_t* rk = r_ptrs[k] + h;
      const float32x4_t vwk = vdupq_n_f32(w_vals[k]);
      uint16x8_t b0 = vld1q_u16(rk);
      uint16x8_t b1 = vld1q_u16(rk + 8);
      a0 = vmlaq_f32(a0, vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(b0), 16)), vwk);
      a1 = vmlaq_f32(a1, vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(b0), 16)), vwk);
      a2 = vmlaq_f32(a2, vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(b1), 16)), vwk);
      a3 = vmlaq_f32(a3, vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(b1), 16)), vwk);
    }
    if (is_last) {
      uint16_t* op = out_row + h;
      vst1q_u16(op, vcombine_u16(to_bf16(a0),
                                 to_bf16(a1)));
      vst1q_u16(op + 8, vcombine_u16(to_bf16(a2),
                                     to_bf16(a3)));
    } else {
      float* ap = acc_row + h;
      vst1q_f32(ap, a0);
      vst1q_f32(ap + 4, a1);
      vst1q_f32(ap + 8, a2);
      vst1q_f32(ap + 12, a3);
    }
  }
#else
  for (int h = 0; h < kHidden; ++h) {
    float acc = is_first ? (emw8::bf16_to_f32(r_ptrs[0][h]) * w_vals[0]) : acc_row[h];
    for (int k = is_first ? 1 : 0; k < cnt; ++k) {
      acc += emw8::bf16_to_f32(r_ptrs[k][h]) * w_vals[k];
    }
    if (is_last) out_row[h] = emw8::f32_to_bf16(acc);
    else acc_row[h] = acc;
  }
#endif
}

// Each engine owns its scratch. Expert selection, packing, launch order and
// cache invalidation remain per model. This tracks stable token -> expert ->
// token permutations, including tokens split across multiple launch waves.
template <int Experts, int TopK>
class ExpertRouting {
  static_assert(Experts > 0 && TopK > 0 && TopK <= 255);

  std::vector<int32_t> indices_;
  std::vector<float> weights_;
  std::vector<int> tokens_;
  std::vector<float> hits_;
  std::vector<uint8_t> total_, seen_;
  std::vector<int> counts_, offsets_, cursor_, active_, slots_;
  std::vector<float> factors_;

 public:
  std::array<int, Experts> count{};
  std::array<int, Experts + 1> offset{};

  // Qwen4 preallocates the full workspace at load. Other engines grow on demand.
  void reserve(size_t rows, size_t slots) {
    indices_.resize(rows * TopK);
    weights_.resize(rows * TopK);
    tokens_.resize(rows * TopK);
    hits_.resize(rows * TopK);
    total_.resize(rows);
    seen_.resize(rows);
    counts_.resize(rows);
    offsets_.resize(rows + 1);
    cursor_.resize(rows);
    slots_.resize(slots);
    factors_.resize(slots);
  }

  bool empty(int token) const { return total_[token] == 0; }

  const int* group(int rows, const void* ids, const void* weights,
                   bool ids_i32, bool ids_f32, bool weights_f32) {
    const size_t items = size_t(rows) * TopK;
    const auto* index = static_cast<const int32_t*>(ids);
    if (!ids_i32) {
      if (indices_.size() < items) indices_.resize(items);
      if (ids_f32) {
        const auto* src = static_cast<const float*>(ids);
        for (size_t i = 0; i < items; ++i) indices_[i] = int32_t(std::lround(src[i]));
      } else {
        const auto* src = static_cast<const uint16_t*>(ids);
        for (size_t i = 0; i < items; ++i) indices_[i] = int32_t(std::lround(emw8::bf16_to_f32(src[i])));
      }
      index = indices_.data();
    }
    const auto* weight = static_cast<const float*>(weights);
    if (!weights_f32) {
      if (weights_.size() < items) weights_.resize(items);
      const auto* src = static_cast<const uint16_t*>(weights);
      for (size_t i = 0; i < items; ++i) weights_[i] = emw8::bf16_to_f32(src[i]);
      weight = weights_.data();
    }

    count.fill(0);
    if (total_.size() < size_t(rows)) total_.resize(rows);
    if (seen_.size() < size_t(rows)) seen_.resize(rows);
    std::fill_n(seen_.begin(), rows, 0);
    for (int t = 0; t < rows; ++t) {
      uint8_t valid = 0;
      for (int k = 0; k < TopK; ++k) {
        const int e = index[size_t(t) * TopK + k];
        if (e >= 0 && e < Experts) {
          ++count[e];
          ++valid;
        }
      }
      total_[t] = valid;
    }
    for (int e = 0; e < Experts; ++e) offset[e + 1] = offset[e] + count[e];
    const auto hits = static_cast<size_t>(offset.back());
    if (tokens_.size() < hits) tokens_.resize(hits);
    if (hits_.size() < hits) hits_.resize(hits);
    auto next = offset;
    for (int t = 0; t < rows; ++t) {
      for (int k = 0; k < TopK; ++k) {
        const size_t i = size_t(t) * TopK + k;
        const int e = index[i];
        if (e >= 0 && e < Experts) {
          const int p = next[e]++;
          tokens_[p] = t;
          hits_[p] = weight[i];
        }
      }
    }
    return tokens_.data();
  }

  template <int Hidden, auto Reduce = reduce_expert_row<Hidden>, class Wave, class Pool>
  bool reduce(const Wave& wave, int rows, const uint16_t* src, float* acc, uint16_t* dst,
              Pool& pool, int threads) {
    const int valid = wave.valid_rows;
    if (valid <= 0) return true;
    if (counts_.size() < size_t(rows)) counts_.resize(rows);
    if (offsets_.size() < size_t(rows + 1)) offsets_.resize(rows + 1);
    if (cursor_.size() < size_t(rows)) cursor_.resize(rows);
    if (slots_.size() < size_t(valid)) slots_.resize(valid);
    if (factors_.size() < size_t(valid)) factors_.resize(valid);

    std::fill_n(counts_.begin(), rows, 0);
    for (const auto& slice : wave.slices) {
      for (int r = 0; r < slice.valid_rows; ++r) ++counts_[tokens_[slice.hit_off + r]];
    }
    active_.clear();
    active_.reserve(std::min(rows, valid));
    int next = 0;
    for (int t = 0; t < rows; ++t) {
      offsets_[t] = cursor_[t] = next;
      if (counts_[t]) {
        if (counts_[t] > total_[t] - seen_[t]) return false;
        active_.push_back(t);
        next += counts_[t];
      }
    }
    if (next != valid) return false;
    offsets_[rows] = next;
    for (const auto& slice : wave.slices) {
      for (int r = 0; r < slice.valid_rows; ++r) {
        const int hit = slice.hit_off + r;
        const int pos = cursor_[tokens_[hit]]++;
        slots_[pos] = slice.slot_off + r;
        factors_[pos] = hits_[hit];
      }
    }

    const int n = static_cast<int>(active_.size());
    auto reduce_slice = [&](int lo, int hi) {
      const uint16_t* inputs[TopK];
      float weights[TopK];
      for (int i = lo; i < hi; ++i) {
        const int t = active_[i];
        const int start = offsets_[t];
        const int size = offsets_[t + 1] - start;
        const bool first = seen_[t] == 0;
        seen_[t] += size;
        const bool last = seen_[t] >= total_[t];
        for (int j = 0; j < size; ++j) {
          inputs[j] = src + size_t(slots_[start + j]) * Hidden;
          weights[j] = factors_[start + j];
        }
        Reduce(size, inputs, weights, first, last, acc + size_t(t) * Hidden, dst + size_t(t) * Hidden);
      }
    };
    if (n >= 32 && threads > 1) {
      pool.run_n(threads, [&](int tid, int nt) {
        reduce_slice((n * tid) / nt, (n * (tid + 1)) / nt);
      });
    } else {
      reduce_slice(0, n);
    }
    return true;
  }
};

}  // namespace cv84x6
