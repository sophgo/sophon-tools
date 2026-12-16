#pragma once

#include "cv84x6_emw8.h"
#include "cv84x6_lm_head.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace cv84x6 {

// Shared projection ABI. Weights stay in the graph. Padded vocabulary sizes,
// the presence of TPU ArgMax and the number of slabs come from the BModel.
struct MoeRuntime {
  LaunchPlan plan_;
  bm_handle_t dev = nullptr;
  void* rt = nullptr;
  const bm_net_info_t* lm_head_net = nullptr;
  int shards = 0;
  int lm_chunk = 0;
  int vocab_size = 0;
  bool use_lm_argmax = false;
  bm_device_mem_t lm_out_buf[kMaxCores]{};
  bm_device_mem_t lm_am_val_dev{}, lm_am_idx_dev{};
  void* lm_am_val_vaddr = nullptr;
  void* lm_am_idx_vaddr = nullptr;
  std::vector<uint16_t> h_logits_bf16;

  bool setup_lm(int hidden, int vocab, int padded, bool fixed_argmax = false) {
    if (!valid_lm_head(lm_head_net, 1, hidden, 0, true, fixed_argmax)) return false;
    shards = lm_head_net->core_num;
    lm_chunk = lm_head_net->stages[0].output_shapes[0].dims[1];
    vocab_size = vocab;
    use_lm_argmax = lm_head_net->output_num == shards + 2;
    return vocab > 0 && shards == plan_.cores() &&
           lm_chunk * shards <= padded && lm_chunk * shards >= vocab;
  }

  bool read_cached(bm_device_mem_t& mem, const void* vaddr, void* dst, size_t bytes, size_t offset = 0) {
    if (bytes == 0) return true;
    if (bm_mem_invalidate_partial_device_mem(dev, &mem, static_cast<unsigned int>(offset),
                                             static_cast<unsigned int>(bytes)) != BM_SUCCESS)
      return false;
    std::memcpy(dst, static_cast<const uint8_t*>(vaddr) + offset, bytes);
    return true;
  }

  bool flush_cached(bm_device_mem_t& mem, size_t bytes, size_t offset = 0) {
    return !bytes || bm_mem_flush_partial_device_mem(dev, &mem, static_cast<unsigned int>(offset),
                                                      static_cast<unsigned int>(bytes)) == BM_SUCCESS;
  }

  template <class Submit>
  bool project(bm_device_mem_t hidden, Submit submit) {
    const auto& st = lm_head_net->stages[0];
    bm_tensor_t in{}, out[kMaxCores + 2]{};
    bmrt_tensor_with_device(&in, hidden, lm_head_net->input_dtypes[0], st.input_shapes[0]);
    for (int i = 0; i < lm_head_net->output_num; ++i) {
      auto mem = i < shards ? lm_out_buf[i] : (i == shards ? lm_am_val_dev : lm_am_idx_dev);
      bmrt_tensor_with_device(&out[i], mem, lm_head_net->output_dtypes[i], st.output_shapes[i]);
    }
    return submit(lm_head_net, &in, out);
  }

  size_t winner_bytes(int rows) const { return size_t(rows) * shards * sizeof(float); }

  int winner(const float* scores, const int32_t* indices, int row) const {
    const int offset = row * shards;
    // max_element keeps the first occurrence on ties, including across slabs.
    const int best = int(std::max_element(scores + offset, scores + offset + shards) - scores);
    return (best - offset) * lm_chunk + indices[best];
  }

  bool read_logits_and_argmax(int* token, float* logits) {
    if (use_lm_argmax && !logits) {
      float scores[kMaxCores];
      int32_t ids[kMaxCores];
      if (lm_head_net->output_dtypes[shards] == BM_BFLOAT16) {
        uint16_t raw[kMaxCores];
        if (!read_cached(lm_am_val_dev, lm_am_val_vaddr, raw, sizeof(*raw) * shards)) return false;
        for (int i = 0; i < shards; ++i) scores[i] = emw8::bf16_to_f32(raw[i]);
      } else if (!read_cached(lm_am_val_dev, lm_am_val_vaddr, scores, winner_bytes(1))) {
        return false;
      }
      if (lm_head_net->output_dtypes[shards + 1] == BM_FLOAT32) {
        float raw[kMaxCores];
        if (!read_cached(lm_am_idx_dev, lm_am_idx_vaddr, raw, winner_bytes(1))) return false;
        for (int i = 0; i < shards; ++i) ids[i] = static_cast<int32_t>(std::lround(raw[i]));
      } else if (!read_cached(lm_am_idx_dev, lm_am_idx_vaddr, ids, winner_bytes(1))) {
        return false;
      }
      if (token) *token = std::clamp(winner(scores, ids, 0), 0, vocab_size - 1);
      return true;
    }

    h_logits_bf16.resize(size_t(shards) * lm_chunk);
    for (int i = 0; i < shards; ++i) {
      if (bm_memcpy_d2s_partial(dev, h_logits_bf16.data() + size_t(i) * lm_chunk, lm_out_buf[i],
                                static_cast<unsigned int>(size_t(lm_chunk) * 2u)) != BM_SUCCESS)
        return false;
    }
    int best = 0;
    float max_score = -1e30f;
    for (int i = 0; i < vocab_size; ++i) {
      const float score = emw8::bf16_to_f32(h_logits_bf16[i]);
      if (logits) logits[i] = score;
      if (score > max_score) {
        max_score = score;
        best = i;
      }
    }
    if (token) *token = best;
    return true;
  }
};

}  // namespace cv84x6
