// Static PaddleOCR-VL-1.8. One resident BModel, one serialized session.
// ViT writes into the placeholder span. Each two-layer decoder stage writes
// four new KV rows directly into caller-owned, zero-initialized storage.

#pragma once

#include "cv84x6_cores.h"

#include <cstdint>
#include <memory>
#include <string>

namespace cv84x6 {

// Wall-clock milliseconds of the last request's stages, so the service can log
// what an OCR request actually cost instead of a single opaque total.
struct VlTimings {
  double vit_ms;
  double embed_ms;
  double prefill_ms;
  double decode_ms;
  double lm_ms;
  int prompt_tokens;
  int image_tokens;
  int decode_steps;
};

// One loaded PaddleOCR-VL bmodel plus the persistent KV cache.
//
// Not thread-safe: the NPU is one device and the worker serialises requests in
// front of it. There is one session at a time by construction (single KV
// buffer), which is what the card asks for.
class VlEngine {
 public:
  VlEngine();
  ~VlEngine();
  VlEngine(const VlEngine&) = delete;
  VlEngine& operator=(const VlEngine&) = delete;

  bool load(const std::string& bmodel_path, int dev_id);
  bool load_with_cores(const std::string& bmodel_path, int dev_id, CoreOptions cores);
  std::string last_error() const;

  int seq_len() const;         // the decode graphs' SEQLEN (2048)
  int num_layers() const;      // 18
  int hidden_size() const;     // 1024
  int image_tokens() const;    // vit rows / spatial_merge^2, for a square grid
  int vit_patches() const;     // the vit graph's own patch count
  size_t kv_bytes_per_layer() const;

  // Runs one whole prompt: vit -> embedding -> splice -> prefill -> lm_head,
  // and leaves the first generated token ready for step().
  //
  // `ids` is the prompt with `head_len` text tokens before the image block and
  // `grid_h/2 * grid_w/2` placeholder rows there; `patches` is
  // grid_h*grid_w*3*14*14 floats, patch-major, already normalised (see
  // app/engine/paddle_vl.py -- the preprocessing is the same arithmetic
  // tools/ocr/vl_native_prep.py uses).
  bool prefill(const int32_t* ids, int n_ids, int head_len,
               int grid_h, int grid_w, const float* patches);

  // The next token: the one prefill left ready, then one decode step each call.
  // Returns -1 on error (see last_error()).
  int32_t step();

  VlTimings timings() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace cv84x6

// PP-OCRv6 static recognition. Each accepted (batch, width) consumes
// batch*3*48*width floats and returns batch*width/8 floats per output.
// Errors are borrowed until the next call on this thread.
extern "C" {
void* cv_ocr_rec_open(const char* path, int device, const char** err);
int cv_ocr_rec_run(void* handle, int batch, int width, const float* input,
                   float* ids, float* confidence, const char** err);
void cv_ocr_rec_close(void* handle);
// PP-DocLayoutV4 fused encoder->top300->decoder runner keeping 13.4 MB memory on-device.
void* cv_doclayout_open(const char* enc_path, const char* dec_path, int device, const char** err);
int cv_doclayout_run(void* handle, const float* image,
                     float* boxes, float* logits, float* relative, float* successor,
                     const char** err);
void cv_doclayout_close(void* handle);
}
