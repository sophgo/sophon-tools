#include "clip_engine.h"

#include <exception>
#include <memory>
#include <string>

namespace {
thread_local std::string clip_error_text;
void set_clip_error(const char** out, const std::string& msg) {
  clip_error_text = msg;
  if (out) *out = clip_error_text.c_str();
}
}  // namespace

extern "C" {

void* cv_clip_create_with_cores(const char* model_path, const char* config_dir, int dev,
                                const char** err, const int* ids, int count, int declared) {
  try {
    if (!model_path || !config_dir) {
      set_clip_error(err, "null model_path or config_dir");
      return nullptr;
    }
    auto engine = std::make_unique<cv84x6::ClipEngine>();
    if (!engine->load_with_cores(model_path, config_dir, dev, {ids, count, declared})) {
      set_clip_error(err, engine->last_error());
      return nullptr;
    }
    return engine.release();
  } catch (const std::exception& e) {
    set_clip_error(err, e.what());
    return nullptr;
  }
}

void* cv_clip_create(const char* model_path, const char* config_dir, int dev, const char** err) {
  return cv_clip_create_with_cores(model_path, config_dir, dev, err, nullptr, 0, 0);
}

void cv_clip_destroy(void* h) {
  delete static_cast<cv84x6::ClipEngine*>(h);
}

int cv_clip_fault(void* h) {
  return !h || static_cast<cv84x6::ClipEngine*>(h)->faulted();
}

int cv_clip_info(void* h, int* embed_dim, int* image_size, int* max_seq_len,
                 int* max_v_batch, int* max_t_batch, int* num_cores) {
  if (!h) return -1;
  auto* e = static_cast<cv84x6::ClipEngine*>(h);
  if (embed_dim) *embed_dim = e->embed_dim();
  if (image_size) *image_size = e->image_size();
  if (max_seq_len) *max_seq_len = e->max_seq_len();
  if (max_v_batch) *max_v_batch = e->max_vision_batch();
  if (max_t_batch) *max_t_batch = e->max_text_batch();
  if (num_cores) *num_cores = e->num_cores();
  return 0;
}

int cv_clip_preprocess_image(void* h, const unsigned char* data, int len,
                             float* out_chw, const char** err) {
  try {
    if (!h) {
      set_clip_error(err, "null clip handle");
      return -1;
    }
    auto* e = static_cast<cv84x6::ClipEngine*>(h);
    if (!e->preprocess_image(data, len, out_chw)) {
      set_clip_error(err, e->last_error());
      return -1;
    }
    return 0;
  } catch (const std::exception& e) {
    set_clip_error(err, e.what());
    return -1;
  }
}

int cv_clip_encode_images(void* h, const float* pixels_chw, int count,
                          float* out_embeds, double* elapsed_ms, const char** err) {
  try {
    if (!h) {
      set_clip_error(err, "null clip handle");
      return -1;
    }
    auto* e = static_cast<cv84x6::ClipEngine*>(h);
    if (!e->encode_images(pixels_chw, count, out_embeds, elapsed_ms)) {
      set_clip_error(err, e->last_error());
      return -1;
    }
    return 0;
  } catch (const std::exception& e) {
    set_clip_error(err, e.what());
    return -1;
  }
}

int cv_clip_encode_texts(void* h, const int32_t* token_ids, const int32_t* lengths, int count,
                         float* out_embeds, double* elapsed_ms, const char** err) {
  try {
    if (!h) {
      set_clip_error(err, "null clip handle");
      return -1;
    }
    auto* e = static_cast<cv84x6::ClipEngine*>(h);
    if (!e->encode_texts(token_ids, lengths, count, out_embeds, elapsed_ms)) {
      set_clip_error(err, e->last_error());
      return -1;
    }
    return 0;
  } catch (const std::exception& e) {
    set_clip_error(err, e.what());
    return -1;
  }
}

}  // extern "C"
