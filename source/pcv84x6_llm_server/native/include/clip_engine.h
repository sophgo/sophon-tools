// Pure bmrt dual-tower CLIP / Chinese-CLIP / SigLIP 2 inference engine for CV84X6.
//
// Zero Torch / SAIL / OpenCV / Pillow dependencies. Uses the shared CV84X6
// resident device handle, LaunchPlan (1/2/4-core physical affinity), lossless
// EMBF v1 host/mmap token embedding table, and Pillow-compatible vision.cpp.

#pragma once

#include "cv84x6_cores.h"
#include "vision.h"

#include <cstdint>
#include <string>

namespace cv84x6 {

class ClipEngine {
 public:
  ClipEngine();
  ~ClipEngine();
  ClipEngine(const ClipEngine&) = delete;
  ClipEngine& operator=(const ClipEngine&) = delete;

  bool load(const std::string& model_path, const std::string& config_dir, int dev_id = 0);
  bool load_with_cores(const std::string& model_path, const std::string& config_dir,
                       int dev_id, CoreOptions cores);

  int embed_dim() const;
  int image_size() const;
  int max_seq_len() const;
  int max_vision_batch() const;
  int max_text_batch() const;
  int num_cores() const;
  bool faulted() const;
  std::string last_error() const;

  // Decode JPEG/PNG bytes and preprocess into CHW float32 [3, image_size, image_size]
  // according to config/clip_config.json (bilinear/bicubic, center crop, mean/std).
  bool preprocess_image(const uint8_t* data, int len, float* out_chw);

  // Batch-encode preprocessed CHW images [count, 3, image_size, image_size] into
  // L2-normalized float32 embeddings [count, embed_dim].
  bool encode_images(const float* pixels_chw, int count, float* out_embeds,
                     double* elapsed_ms = nullptr);

  // Batch-encode padded token IDs [count, max_seq_len] with per-item valid lengths
  // [count] into L2-normalized float32 embeddings [count, embed_dim].
  bool encode_texts(const int32_t* token_ids, const int32_t* lengths, int count,
                    float* out_embeds, double* elapsed_ms = nullptr);

 private:
  struct Impl;
  Impl* impl_;
};

}  // namespace cv84x6
