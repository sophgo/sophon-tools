// Native CV84X6 engine for FireRedASR2-AED (Conformer Encoder + Transformer Decoder).
//
// Zero torch / sail / pybind11 dependency: talks directly to libbmrt + libbmlib
// with CV84X6 ION mmap zero-copy I/O, multi-bucket static Conformer Encoder,
// one-shot Cross-Attention K/V precomputation resident in ION, and a fused static
// Transformer Decoder with static Self-Attention KV cache and TPU ArgMax.
//
// Expected combined BModel networks (each with N static stages matching the
// audio duration buckets, sharing 100% of weights across stages):
//   - "encoder"  (or "encoder_0", "encoder_1", ... chained zero-copy in ION):
//       encoder_0 inputs : (feat [1, T_in, 80], pos_emb [1, 2*T_enc-1, D],
//                           pad_mask [1, 1, T_enc], attn_bias [1, 1, 1, T_enc])
//       encoder_i inputs : (x [1, T_enc, D], pos_emb [1, 2*T_enc-1, D],
//                           pad_mask [1, 1, T_enc], attn_bias [1, 1, 1, T_enc])
//       output           : (enc_out [1, T_enc, D])
//   - "cross_kv":
//       input            : (enc_out [1, T_enc, D])
//       outputs          : (cross_k [L_dec, H, d_k, T_enc],
//                           cross_v [L_dec, H, T_enc, d_k])
//   - "decoder":
//       inputs           : (token_id [1, 1] int32,
//                           dec_pos_emb [1, 1, D],
//                           self_mask [1, 1, 1, max_dec_len + 1],
//                           cross_mask [1, 1, 1, T_enc],
//                           past_k [L_dec, H, max_dec_len, d_k],
//                           past_v [L_dec, H, max_dec_len, d_k],
//                           cross_k [L_dec, H, d_k, T_enc],
//                           cross_v [L_dec, H, T_enc, d_k])
//       outputs          : (argmax_id [1, 1] int32,
//                           logits [1, V] (optional if greedy-only bmodel),
//                           new_k [L_dec, H, 1, d_k],
//                           new_v [L_dec, H, 1, d_k])

#pragma once

#include "cv84x6_cores.h"

#include <cstdint>
#include <string>
#include <vector>

namespace cv84x6 {

struct FireRedAsr2Timings {
  int bucket_index = -1;
  int bucket_t_in = 0;
  int bucket_t_enc = 0;
  int valid_frames = 0;
  int enc_valid_len = 0;
  int decode_steps = 0;
  double encoder_ms = 0.0;
  double cross_kv_ms = 0.0;
  double decoder_ms = 0.0;
  double total_ms = 0.0;
};

struct FireRedAsr2DecodeOpts {
  int sos_id = 3;
  int eos_id = 4;
  int max_dec_len = 0;  // 0 => auto (min(enc_valid_len, engine.max_dec_len()))
  int beam_size = 1;    // 1 => greedy fast path (TPU ArgMax); >1 => beam search
  float softmax_smoothing = 1.25f;
  float length_penalty = 0.6f;
  float eos_penalty = 1.0f;
};

class FireRedAsr2Engine {
 public:
  FireRedAsr2Engine();
  ~FireRedAsr2Engine();
  FireRedAsr2Engine(const FireRedAsr2Engine&) = delete;
  FireRedAsr2Engine& operator=(const FireRedAsr2Engine&) = delete;

  bool load(const std::string& model_path, int dev_id);
  bool load_with_cores(const std::string& model_path, int dev_id, CoreOptions cores);
  void close();

  bool loaded() const;
  int feat_dim() const;
  int d_model() const;
  int num_dec_layers() const;
  int num_heads() const;
  int head_dim() const;
  int max_dec_len() const;
  int vocab_size() const;
  bool has_logits() const;
  bool using_ion_mmap() const;
  int num_buckets() const;
  const std::vector<int>& bucket_t_in() const;
  const std::vector<int>& bucket_t_enc() const;

  // Transcribe one CMVN-normalized Fbank segment [n_frames, feat_dim] (row-major float32).
  // Emitted token ids (excluding <sos> and trailing <eos>) are written into `out_tokens`.
  bool transcribe(const float* feats, int n_frames, int feat_dim,
                  const FireRedAsr2DecodeOpts& opts,
                  std::vector<int32_t>* out_tokens);

  FireRedAsr2Timings last_timings() const;
  std::string last_error() const;

 private:
  struct Impl;
  Impl* impl_;
};

}  // namespace cv84x6
