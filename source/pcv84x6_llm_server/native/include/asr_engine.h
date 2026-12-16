// Qwen3-ASR on CV84X6, static IO_TAG graphs.
// Each worker serialises the whole clear/audio/first/next sequence. The
// audio chunk size is the convolution stride exposed to Python, independent
// of the larger static encoder buckets.

#pragma once

#include "cv84x6_cores.h"

#include <cstdint>
#include <string>

namespace cv84x6 {

class AsrEngine {
 public:
  AsrEngine();
  ~AsrEngine();
  AsrEngine(const AsrEngine&) = delete;
  AsrEngine& operator=(const AsrEngine&) = delete;

  // ``dev_id`` is the NPU index (0 on CV84X6). False on failure; see last_error.
  bool load(const std::string& model_path, int dev_id);
  bool load_with_cores(const std::string& model_path, int dev_id, CoreOptions cores);

  int seq_len() const;           // SEQLEN from the decode graphs (KV capacity)
  int max_input_length() const;  // MAX_INPUT_LENGTH: prefill graph capacity
  int audio_length() const;      // mel frames per one-second chunk (AUDIO_LENGTH)
  int hidden_size() const;
  int num_layers() const;
  int tokens_per_chunk() const;  // audio tokens per chunk (13)

  // Runs the audio tower over ``n_chunks`` feature blocks of
  // [1, 128, audio_length] floats (chunk-major: chunk 0's 128 rows, then chunk
  // 1's, ...). ``offsets[i]`` is the absolute prompt position the i-th chunk's
  // tokens occupy. Chunks must form a contiguous run (at most 38).
  //
  // The features are log-mel values (the Python front end produced them); no
  // scaling happens here, exactly as in the reference.
  bool forward_audio(const float* feats, int n_chunks, const int32_t* offsets);

  // Embeds ``n`` prompt token ids, splices the audio embeddings staged by the
  // last forward_audio, prefills, and returns the first generated token.
  // Returns -1 on failure (see last_error).
  //
  // Positions are 0..n-1 in all three M-RoPE planes, which is what the
  // reference's get_rope_index produces for one unpadded sequence -- and a
  // single request is always one unpadded sequence here.
  int forward_first(const int32_t* ids, int n);

  // One decode step: consumes the token forward_first/forward_next returned
  // last, and returns the next one, or -1 on failure.
  int forward_next();

  // Clear every KV row before the next segment, including unused tails.
  void clear();

  std::string last_error() const;

  // The token the caller must stop on and the vocabulary size, so the engine
  // can reject an out-of-range id before it hands it to the embedding graph.
  // 0 uses the model vocabulary alone. -1 means no known stop token.
  void set_vocab(int vocab_size, int im_end_id);
  int im_end_id() const;
  int vocab_size() const;

 private:
  struct Impl;
  Impl* impl_;
};

}  // namespace cv84x6
