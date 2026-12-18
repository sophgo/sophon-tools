#include "clip_engine.h"

#include "bmruntime_interface.h"
#include "bmlib_runtime.h"
#include "cv84x6_device.h"
#include "cv84x6_embed_table.h"
#include "json_lite.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace cv84x6 {

namespace {

constexpr int kNpuHeapMask = 3;
constexpr uint16_t kBf16Neg10000 = 0xC61Cu;  // -10000.0f in IEEE-754 bfloat16

enum class MaskMode { None, Bidirectional, Causal };

std::string parent_dir(const std::string& path) {
  const auto pos = path.find_last_of("/\\");
  return pos == std::string::npos ? "." : path.substr(0, pos);
}

void l2_normalize_rows(float* data, int rows, int dim) {
  for (int r = 0; r < rows; ++r) {
    float* row = data + static_cast<size_t>(r) * dim;
    double sum_sq = 0.0;
    for (int i = 0; i < dim; ++i) {
      const double v = static_cast<double>(row[i]);
      sum_sq += v * v;
    }
    const double norm = std::sqrt(sum_sq);
    if (norm > 0.0) {
      const double inv = 1.0 / norm;
      for (int i = 0; i < dim; ++i) row[i] = static_cast<float>(row[i] * inv);
    }
  }
}

// Pick the optimal static stage batch for `remaining` items from sorted `batches`.
// Exact match wins immediately; otherwise choose the largest stage <= remaining,
// or if remaining > smallest and <= a stage <= 2*remaining (e.g. rem=3 with {1,4,8}
// -> 4 avoids 3 serial B=1 launches), pick the smallest covering stage.
int select_stage_index(const std::vector<int>& batches, int remaining) {
  for (size_t i = 0; i < batches.size(); ++i) {
    if (batches[i] == remaining) return static_cast<int>(i);
  }
  // If remaining exceeds largest stage, consume the largest stage.
  if (remaining > batches.back()) return static_cast<int>(batches.size()) - 1;
  // Find smallest stage >= remaining; use it when remaining >= stage / 2 + 1
  // (e.g. rem=3 -> B=4, rem=5..7 -> B=8), else largest stage < remaining.
  int cover = -1;
  int under = 0;
  for (size_t i = 0; i < batches.size(); ++i) {
    if (batches[i] < remaining) under = static_cast<int>(i);
    if (batches[i] >= remaining && cover < 0) cover = static_cast<int>(i);
  }
  if (cover >= 0 && remaining * 2 > batches[static_cast<size_t>(cover)]) {
    return cover;
  }
  return under;
}

size_t dtype_bytes(bm_data_type_t dt) {
  switch (dt) {
    case BM_FLOAT32:
    case BM_INT32:
    case BM_UINT32:
      return 4;
    case BM_FLOAT16:
    case BM_BFLOAT16:
    case BM_INT16:
    case BM_UINT16:
      return 2;
    case BM_INT8:
    case BM_UINT8:
      return 1;
    default:
      return 4;
  }
}

size_t shape_elems(const bm_shape_t& s) {
  size_t n = 1;
  for (int i = 0; i < s.num_dims; ++i) {
    if (s.dims[i] <= 0) return 0;
    n *= static_cast<size_t>(s.dims[i]);
  }
  return n;
}

}  // namespace

struct ClipEngine::Impl {
  LaunchPlan plan;
  bm_handle_t handle = nullptr;
  void* bmrt = nullptr;
  EmbedTable embed_table;
  std::mutex mu;
  std::atomic<bool> fault{false};
  std::string last_error;

  const bm_net_info_t* net_vision = nullptr;
  const bm_net_info_t* net_text = nullptr;

  // Stage metadata sorted ascending by batch size.
  struct StageDesc {
    int stage_idx = 0;
    int batch = 0;
  };
  std::vector<StageDesc> v_stages;
  std::vector<int> v_batches;
  std::vector<StageDesc> t_stages;
  std::vector<int> t_batches;

  // Model dimensions & contracts
  int embed_dim = 0;
  int image_size = 0;
  int max_seq_len = 0;
  int text_hidden = 0;
  int vocab_size = 0;
  MaskMode mask_mode = MaskMode::None;
  bool text_has_mask = false;
  bool text_has_pool_idx = false;
  ClipVisionConfig vision_cfg;

  // Reusable NPU ION buffers sized for max stage of each tower.
  std::vector<bm_device_mem_t> v_in_mems;
  std::vector<bm_device_mem_t> v_out_mems;
  std::vector<bm_device_mem_t> t_in_mems;
  std::vector<bm_device_mem_t> t_out_mems;

  // Reusable host staging buffers.
  std::vector<float> v_host_in;
  std::vector<float> v_host_out;
  std::vector<uint16_t> t_host_embeds;
  std::vector<uint16_t> t_host_mask;
  std::vector<int32_t> t_host_pool_idx;
  std::vector<float> t_host_out;

  bool fail(const std::string& msg) {
    last_error = msg;
    return false;
  }

  bool fail_fault(const std::string& msg) {
    fault.store(true, std::memory_order_relaxed);
    last_error = msg;
    return false;
  }

  void release_ion() {
    auto free_vec = [&](std::vector<bm_device_mem_t>& v) {
      if (handle) {
        for (auto& m : v) bm_free_device(handle, m);
      }
      v.clear();
    };
    free_vec(v_in_mems);
    free_vec(v_out_mems);
    free_vec(t_in_mems);
    free_vec(t_out_mems);
  }

  void close() {
    release_ion();
    embed_table.close();
    if (bmrt) {
      try {
        bmrt_destroy(bmrt);
      } catch (...) {
      }
      bmrt = nullptr;
    }
    net_vision = nullptr;
    net_text = nullptr;
    v_stages.clear();
    v_batches.clear();
    t_stages.clear();
    t_batches.clear();
  }

  bool parse_config(const std::string& config_dir) {
    const std::string path = config_dir + "/clip_config.json";
    std::ifstream in(path);
    if (!in) return fail("cannot open clip_config.json at " + path);
    std::string text((std::istreambuf_iterator<char>(in)), {});
    json::Value root;
    std::string jerr;
    if (!json::parse(text, &root, &jerr) || !root.is_object()) {
      return fail("invalid clip_config.json: " + jerr);
    }
    const auto* mtype = root.get("model_type");
    if (!mtype || !mtype->is_string() || mtype->str() != "clip_dual_tower") {
      return fail("clip_config.json model_type must be 'clip_dual_tower'");
    }
    const auto* vis = root.get("vision");
    const auto* txt = root.get("text");
    if (!vis || !vis->is_object() || !txt || !txt->is_object()) {
      return fail("clip_config.json missing vision/text sections");
    }

    vision_cfg = ClipVisionConfig{};
    vision_cfg.image_size = static_cast<int>(vis->get_int("image_size", 224));
    vision_cfg.do_center_crop = vis->get_bool("do_center_crop", false);
    vision_cfg.bilinear = (vis->get_string("resample") == "bilinear");

    const auto* mean = vis->get_array("mean");
    const auto* stdv = vis->get_array("std");
    if (!mean || mean->array().size() != 3 || !stdv || stdv->array().size() != 3) {
      return fail("clip_config.json vision mean/std must have 3 floats");
    }
    for (int i = 0; i < 3; ++i) {
      vision_cfg.mean[i] = static_cast<float>(mean->array()[static_cast<size_t>(i)].num());
      vision_cfg.std[i] = static_cast<float>(stdv->array()[static_cast<size_t>(i)].num());
      if (vision_cfg.std[i] <= 0.0f) return fail("clip_config.json vision std must be > 0");
    }

    vocab_size = static_cast<int>(txt->get_int("vocab_size", 0));
    text_hidden = static_cast<int>(txt->get_int("hidden_size", 0));
    max_seq_len = static_cast<int>(txt->get_int("max_seq_len", 0));
    embed_dim = static_cast<int>(root.get_int("embed_dim", 0));
    if (vocab_size <= 0 || text_hidden <= 0 || max_seq_len <= 0 || embed_dim <= 0) {
      return fail("clip_config.json invalid dimensions");
    }

    const std::string mode_str = txt->get_string("mask_mode", "none");
    if (mode_str == "none") mask_mode = MaskMode::None;
    else if (mode_str == "bidirectional") mask_mode = MaskMode::Bidirectional;
    else if (mode_str == "causal") mask_mode = MaskMode::Causal;
    else return fail("unsupported mask_mode in clip_config.json: " + mode_str);

    return true;
  }

  bool alloc_tower_buffers(const bm_net_info_t* net, const StageDesc& max_st,
                           std::vector<bm_device_mem_t>& in_mems,
                           std::vector<bm_device_mem_t>& out_mems) {
    const auto& st = net->stages[max_st.stage_idx];
    in_mems.resize(static_cast<size_t>(net->input_num));
    for (int i = 0; i < net->input_num; ++i) {
      const size_t bytes = shape_elems(st.input_shapes[i]) * dtype_bytes(net->input_dtypes[i]);
      if (!bytes) return fail("zero input tensor size");
      const unsigned int aligned = static_cast<unsigned int>((bytes + 4095u) & ~size_t(4095));
      if (bm_malloc_device_byte_heap_mask(handle, &in_mems[static_cast<size_t>(i)],
                                          kNpuHeapMask, aligned) != BM_SUCCESS) {
        in_mems.resize(static_cast<size_t>(i));
        return fail("NPU ION allocation failed for input buffer");
      }
    }
    out_mems.resize(static_cast<size_t>(net->output_num));
    for (int i = 0; i < net->output_num; ++i) {
      const size_t bytes = shape_elems(st.output_shapes[i]) * dtype_bytes(net->output_dtypes[i]);
      if (!bytes) return fail("zero output tensor size");
      const unsigned int aligned = static_cast<unsigned int>((bytes + 4095u) & ~size_t(4095));
      if (bm_malloc_device_byte_heap_mask(handle, &out_mems[static_cast<size_t>(i)],
                                          kNpuHeapMask, aligned) != BM_SUCCESS) {
        out_mems.resize(static_cast<size_t>(i));
        return fail("NPU ION allocation failed for output buffer");
      }
    }
    return true;
  }
};

ClipEngine::ClipEngine() : impl_(new Impl()) {}

ClipEngine::~ClipEngine() {
  if (!impl_) return;
  impl_->close();
  delete impl_;
}

int ClipEngine::embed_dim() const { return impl_->embed_dim; }
int ClipEngine::image_size() const { return impl_->image_size; }
int ClipEngine::max_seq_len() const { return impl_->max_seq_len; }
int ClipEngine::max_vision_batch() const {
  return impl_->v_batches.empty() ? 0 : impl_->v_batches.back();
}
int ClipEngine::max_text_batch() const {
  return impl_->t_batches.empty() ? 0 : impl_->t_batches.back();
}
int ClipEngine::num_cores() const { return impl_->plan.cores(); }
bool ClipEngine::faulted() const { return impl_->fault.load(std::memory_order_relaxed); }
std::string ClipEngine::last_error() const { return impl_->last_error; }

bool ClipEngine::load(const std::string& model_path, const std::string& config_dir, int dev_id) {
  return load_with_cores(model_path, config_dir, dev_id, {});
}

bool ClipEngine::load_with_cores(const std::string& model_path, const std::string& config_dir,
                                 int dev_id, CoreOptions cores) {
  Impl& e = *impl_;
  std::lock_guard<std::mutex> guard(e.mu);
  e.close();
  e.fault.store(false, std::memory_order_relaxed);

  if (!e.parse_config(config_dir)) return false;

  const std::string model_dir = parent_dir(model_path);
  const std::string emb_path = table_path(model_dir, "embed");
  if (emb_path.empty()) return e.fail("cannot resolve external embed_bf16.bin path");

  e.handle = open_device(dev_id, e.plan, cores);
  if (!e.handle) return e.fail("cannot open CV84X6 device with requested core_list");

  e.bmrt = bmrt_create(e.handle);
  if (!e.bmrt) return e.fail("bmrt_create failed");
  bmrt_set_flags(e.bmrt, BM_RUNTIME_SHARE_MEM);
  if (!bmrt_load_bmodel(e.bmrt, model_path.c_str())) {
    e.close();
    return e.fail("bmrt_load_bmodel failed for " + model_path);
  }
  if (!e.plan.inspect(e.bmrt)) {
    e.close();
    return e.fail("inconsistent BModel core count or core_list mismatch");
  }

  e.net_vision = bmrt_get_network_info(e.bmrt, "vision_encoder");
  e.net_text = bmrt_get_network_info(e.bmrt, "text_encoder");
  if (!e.net_vision || !e.net_text) {
    e.close();
    return e.fail("bmodel must contain both 'vision_encoder' and 'text_encoder' networks");
  }
  if (e.net_vision->is_dynamic || e.net_text->is_dynamic) {
    e.close();
    return e.fail("dynamic CLIP/SigLIP graphs are not allowed on CV84X6");
  }
  if (e.net_vision->input_num != 1 || e.net_vision->output_num != 1 ||
      e.net_vision->input_dtypes[0] != BM_FLOAT32 ||
      e.net_vision->output_dtypes[0] != BM_FLOAT32) {
    e.close();
    return e.fail("vision_encoder must have 1 F32 input and 1 F32 output");
  }
  if (e.net_text->input_num < 1 || e.net_text->input_num > 3 || e.net_text->output_num != 1 ||
      e.net_text->input_dtypes[0] != BM_BFLOAT16 ||
      e.net_text->output_dtypes[0] != BM_FLOAT32) {
    e.close();
    return e.fail("text_encoder must have BF16 inputs_embeds and F32 output");
  }

  // Validate vision_encoder stages.
  for (int i = 0; i < e.net_vision->stage_num; ++i) {
    const auto& in_s = e.net_vision->stages[i].input_shapes[0];
    const auto& out_s = e.net_vision->stages[i].output_shapes[0];
    if (in_s.num_dims != 4 || in_s.dims[1] != 3 ||
        in_s.dims[2] != e.vision_cfg.image_size || in_s.dims[3] != e.vision_cfg.image_size ||
        out_s.num_dims != 2 || out_s.dims[0] != in_s.dims[0] || out_s.dims[1] != e.embed_dim) {
      e.close();
      return e.fail("vision_encoder stage shape mismatch against clip_config.json");
    }
    e.v_stages.push_back({i, in_s.dims[0]});
  }
  std::sort(e.v_stages.begin(), e.v_stages.end(),
            [](const Impl::StageDesc& a, const Impl::StageDesc& b) { return a.batch < b.batch; });
  for (const auto& s : e.v_stages) e.v_batches.push_back(s.batch);
  e.image_size = e.vision_cfg.image_size;

  // Validate text_encoder stages and optional mask / pool_indices inputs.
  e.text_has_mask = (e.mask_mode != MaskMode::None);
  const int expected_min_in = 1 + (e.text_has_mask ? 1 : 0);
  if (e.net_text->input_num < expected_min_in) {
    e.close();
    return e.fail("text_encoder missing required attention_mask input");
  }
  e.text_has_pool_idx = (e.net_text->input_num == expected_min_in + 1);
  if (e.text_has_mask && e.net_text->input_dtypes[1] != BM_BFLOAT16) {
    e.close();
    return e.fail("text_encoder attention_mask must be BF16");
  }
  if (e.text_has_pool_idx && e.net_text->input_dtypes[expected_min_in] != BM_INT32) {
    e.close();
    return e.fail("text_encoder pool_indices must be INT32");
  }

  for (int i = 0; i < e.net_text->stage_num; ++i) {
    const auto& st = e.net_text->stages[i];
    const auto& in0 = st.input_shapes[0];
    const auto& out0 = st.output_shapes[0];
    if (in0.num_dims != 3 || in0.dims[1] != e.max_seq_len || in0.dims[2] != e.text_hidden ||
        out0.num_dims != 2 || out0.dims[0] != in0.dims[0] || out0.dims[1] != e.embed_dim) {
      e.close();
      return e.fail("text_encoder stage shape mismatch against clip_config.json");
    }
    const int b = in0.dims[0];
    if (e.text_has_mask) {
      const auto& ms = st.input_shapes[1];
      if (ms.num_dims != 4 || ms.dims[0] != b || ms.dims[1] != 1 ||
          ms.dims[2] != e.max_seq_len || ms.dims[3] != e.max_seq_len) {
        e.close();
        return e.fail("text_encoder attention_mask shape mismatch");
      }
    }
    if (e.text_has_pool_idx) {
      const auto& ps = st.input_shapes[expected_min_in];
      if (ps.num_dims != 1 || ps.dims[0] != b) {
        e.close();
        return e.fail("text_encoder pool_indices shape mismatch");
      }
    }
    e.t_stages.push_back({i, b});
  }
  std::sort(e.t_stages.begin(), e.t_stages.end(),
            [](const Impl::StageDesc& a, const Impl::StageDesc& b) { return a.batch < b.batch; });
  for (const auto& s : e.t_stages) e.t_batches.push_back(s.batch);

  if (e.v_stages.empty() || e.t_stages.empty()) {
    e.close();
    return e.fail("empty vision or text stage list");
  }

  // Load lossless external EMBF v1 BF16 token table (mmap: zero NPU ION).
  if (!e.embed_table.load(emb_path, e.handle, static_cast<uint32_t>(e.vocab_size),
                          static_cast<uint32_t>(e.text_hidden), "mmap")) {
    e.close();
    return e.fail("failed to load EMBF v1 token table: " + emb_path);
  }

  // Allocate reusable ION buffers for max vision and max text stages.
  if (!e.alloc_tower_buffers(e.net_vision, e.v_stages.back(), e.v_in_mems, e.v_out_mems) ||
      !e.alloc_tower_buffers(e.net_text, e.t_stages.back(), e.t_in_mems, e.t_out_mems)) {
    e.close();
    return false;
  }

  const int max_vb = e.v_batches.back();
  const int max_tb = e.t_batches.back();
  e.v_host_in.resize(static_cast<size_t>(max_vb) * 3 * e.image_size * e.image_size);
  e.v_host_out.resize(static_cast<size_t>(max_vb) * e.embed_dim);
  e.t_host_embeds.resize(static_cast<size_t>(max_tb) * e.max_seq_len * e.text_hidden);
  if (e.text_has_mask) {
    e.t_host_mask.resize(static_cast<size_t>(max_tb) * e.max_seq_len * e.max_seq_len);
  }
  if (e.text_has_pool_idx) {
    e.t_host_pool_idx.resize(static_cast<size_t>(max_tb));
  }
  e.t_host_out.resize(static_cast<size_t>(max_tb) * e.embed_dim);
  return true;
}

bool ClipEngine::preprocess_image(const uint8_t* data, int len, float* out_chw) {
  Impl& e = *impl_;
  if (!data || len <= 0 || !out_chw || e.image_size <= 0) {
    return e.fail("preprocess_image: invalid arguments");
  }
  std::vector<float> tmp;
  std::string why;
  if (!preprocess_clip_image(std::string(reinterpret_cast<const char*>(data), static_cast<size_t>(len)),
                             e.vision_cfg, &tmp, &why)) {
    return e.fail(why);
  }
  std::memcpy(out_chw, tmp.data(), tmp.size() * sizeof(float));
  return true;
}

bool ClipEngine::encode_images(const float* pixels_chw, int count, float* out_embeds,
                               double* elapsed_ms) {
  Impl& e = *impl_;
  std::lock_guard<std::mutex> guard(e.mu);
  if (e.fault.load(std::memory_order_relaxed)) {
    return e.fail("engine is in hardware fault state; reload required");
  }
  if (!e.bmrt || !e.net_vision || !pixels_chw || !out_embeds || count <= 0) {
    return e.fail("encode_images: invalid arguments");
  }

  const auto t0 = std::chrono::steady_clock::now();
  const size_t img_elems = static_cast<size_t>(3) * e.image_size * e.image_size;

  int done = 0;
  while (done < count) {
    const int rem = count - done;
    const int idx = select_stage_index(e.v_batches, rem);
    const auto& sd = e.v_stages[static_cast<size_t>(idx)];
    const int stage_b = sd.batch;
    const int take = std::min(rem, stage_b);

    // Stage into contiguous host buffer; zero padding slots to guard against NaN poison.
    const float* src_ptr = pixels_chw + static_cast<size_t>(done) * img_elems;
    const float* upload_ptr = src_ptr;
    if (take < stage_b) {
      std::memcpy(e.v_host_in.data(), src_ptr, static_cast<size_t>(take) * img_elems * sizeof(float));
      std::memset(e.v_host_in.data() + static_cast<size_t>(take) * img_elems, 0,
                  static_cast<size_t>(stage_b - take) * img_elems * sizeof(float));
      upload_ptr = e.v_host_in.data();
    }

    const unsigned int in_bytes =
        static_cast<unsigned int>(static_cast<size_t>(stage_b) * img_elems * sizeof(float));
    if (bm_memcpy_s2d_partial(e.handle, e.v_in_mems[0], const_cast<float*>(upload_ptr),
                              in_bytes) != BM_SUCCESS) {
      return e.fail_fault("vision_encoder: s2d copy failed");
    }

    const auto& st = e.net_vision->stages[sd.stage_idx];
    bm_tensor_t in_t{};
    bm_tensor_t out_t{};
    bmrt_tensor_with_device(&in_t, e.v_in_mems[0], e.net_vision->input_dtypes[0],
                            st.input_shapes[0]);
    bmrt_tensor_with_device(&out_t, e.v_out_mems[0], e.net_vision->output_dtypes[0],
                            st.output_shapes[0]);

    if (!e.plan.launch(e.bmrt, e.net_vision->name, &in_t, 1, &out_t, 1, true, false)) {
      return e.fail_fault("vision_encoder: launch failed");
    }
    if (e.plan.sync(e.handle) != BM_SUCCESS) {
      return e.fail_fault("vision_encoder: sync failed");
    }

    const unsigned int out_bytes =
        static_cast<unsigned int>(static_cast<size_t>(take) * e.embed_dim * sizeof(float));
    float* dst = out_embeds + static_cast<size_t>(done) * e.embed_dim;
    if (bm_memcpy_d2s_partial(e.handle, dst, e.v_out_mems[0], out_bytes) != BM_SUCCESS) {
      return e.fail_fault("vision_encoder: d2s copy failed");
    }
    l2_normalize_rows(dst, take, e.embed_dim);
    done += take;
  }

  if (elapsed_ms) {
    *elapsed_ms = std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  }
  return true;
}

bool ClipEngine::encode_texts(const int32_t* token_ids, const int32_t* lengths, int count,
                              float* out_embeds, double* elapsed_ms) {
  Impl& e = *impl_;
  std::lock_guard<std::mutex> guard(e.mu);
  if (e.fault.load(std::memory_order_relaxed)) {
    return e.fail("engine is in hardware fault state; reload required");
  }
  if (!e.bmrt || !e.net_text || !token_ids || !lengths || !out_embeds || count <= 0) {
    return e.fail("encode_texts: invalid arguments");
  }
  for (int i = 0; i < count; ++i) {
    if (lengths[i] <= 0 || lengths[i] > e.max_seq_len) {
      return e.fail("encode_texts: token length out of range [1, max_seq_len]");
    }
    const int32_t* row = token_ids + static_cast<size_t>(i) * e.max_seq_len;
    for (int j = 0; j < e.max_seq_len; ++j) {
      if (row[j] < 0 || row[j] >= e.vocab_size) {
        return e.fail("encode_texts: token id out of vocabulary range");
      }
    }
  }

  const auto t0 = std::chrono::steady_clock::now();
  const int S = e.max_seq_len;
  const int C = e.text_hidden;

  int done = 0;
  while (done < count) {
    const int rem = count - done;
    const int idx = select_stage_index(e.t_batches, rem);
    const auto& sd = e.t_stages[static_cast<size_t>(idx)];
    const int stage_b = sd.batch;
    const int take = std::min(rem, stage_b);

    // 1. Lookup BF16 rows from EMBF v1 table; zero padding batch rows.
    for (int b = 0; b < take; ++b) {
      const int32_t* ids = token_ids + static_cast<size_t>(done + b) * S;
      uint16_t* dst_b = e.t_host_embeds.data() + static_cast<size_t>(b) * S * C;
      for (int s = 0; s < S; ++s) {
        e.embed_table.lookup_bf16(ids[s], dst_b + static_cast<size_t>(s) * C);
      }
    }
    if (take < stage_b) {
      std::memset(e.t_host_embeds.data() + static_cast<size_t>(take) * S * C, 0,
                  static_cast<size_t>(stage_b - take) * S * C * sizeof(uint16_t));
    }

    const unsigned int emb_bytes =
        static_cast<unsigned int>(static_cast<size_t>(stage_b) * S * C * sizeof(uint16_t));
    if (bm_memcpy_s2d_partial(e.handle, e.t_in_mems[0], e.t_host_embeds.data(),
                              emb_bytes) != BM_SUCCESS) {
      return e.fail_fault("text_encoder: s2d inputs_embeds failed");
    }

    int in_idx = 1;
    // 2. Optional BF16 attention_mask [stage_b, 1, S, S].
    if (e.text_has_mask) {
      for (int b = 0; b < stage_b; ++b) {
        const int valid = (b < take) ? lengths[done + b] : 1;
        uint16_t* mb = e.t_host_mask.data() + static_cast<size_t>(b) * S * S;
        if (e.mask_mode == MaskMode::Bidirectional) {
          for (int q = 0; q < S; ++q) {
            uint16_t* row = mb + static_cast<size_t>(q) * S;
            for (int k = 0; k < valid; ++k) row[k] = 0;
            for (int k = valid; k < S; ++k) row[k] = kBf16Neg10000;
          }
        } else {  // Causal (OpenAI CLIP)
          for (int q = 0; q < S; ++q) {
            uint16_t* row = mb + static_cast<size_t>(q) * S;
            const int lim = std::min(q + 1, valid);
            for (int k = 0; k < lim; ++k) row[k] = 0;
            for (int k = lim; k < S; ++k) row[k] = kBf16Neg10000;
          }
        }
      }
      const unsigned int m_bytes =
          static_cast<unsigned int>(static_cast<size_t>(stage_b) * S * S * sizeof(uint16_t));
      if (bm_memcpy_s2d_partial(e.handle, e.t_in_mems[static_cast<size_t>(in_idx)],
                                e.t_host_mask.data(), m_bytes) != BM_SUCCESS) {
        return e.fail_fault("text_encoder: s2d attention_mask failed");
      }
      ++in_idx;
    }

    // 3. Optional INT32 pool_indices [stage_b] (EOS index = b * S + (len - 1)).
    if (e.text_has_pool_idx) {
      for (int b = 0; b < stage_b; ++b) {
        const int pos = (b < take) ? (lengths[done + b] - 1) : 0;
        e.t_host_pool_idx[static_cast<size_t>(b)] = b * S + pos;
      }
      const unsigned int p_bytes =
          static_cast<unsigned int>(static_cast<size_t>(stage_b) * sizeof(int32_t));
      if (bm_memcpy_s2d_partial(e.handle, e.t_in_mems[static_cast<size_t>(in_idx)],
                                e.t_host_pool_idx.data(), p_bytes) != BM_SUCCESS) {
        return e.fail_fault("text_encoder: s2d pool_indices failed");
      }
      ++in_idx;
    }

    const auto& st = e.net_text->stages[sd.stage_idx];
    std::vector<bm_tensor_t> in_ts(static_cast<size_t>(e.net_text->input_num));
    for (int i = 0; i < e.net_text->input_num; ++i) {
      bmrt_tensor_with_device(&in_ts[static_cast<size_t>(i)],
                              e.t_in_mems[static_cast<size_t>(i)],
                              e.net_text->input_dtypes[i], st.input_shapes[i]);
    }
    bm_tensor_t out_t{};
    bmrt_tensor_with_device(&out_t, e.t_out_mems[0], e.net_text->output_dtypes[0],
                            st.output_shapes[0]);

    if (!e.plan.launch(e.bmrt, e.net_text->name, in_ts.data(), e.net_text->input_num,
                       &out_t, 1, true, false)) {
      return e.fail_fault("text_encoder: launch failed");
    }
    if (e.plan.sync(e.handle) != BM_SUCCESS) {
      return e.fail_fault("text_encoder: sync failed");
    }

    const unsigned int out_bytes =
        static_cast<unsigned int>(static_cast<size_t>(take) * e.embed_dim * sizeof(float));
    float* dst = out_embeds + static_cast<size_t>(done) * e.embed_dim;
    if (bm_memcpy_d2s_partial(e.handle, dst, e.t_out_mems[0], out_bytes) != BM_SUCCESS) {
      return e.fail_fault("text_encoder: d2s copy failed");
    }
    l2_normalize_rows(dst, take, e.embed_dim);
    done += take;
  }

  if (elapsed_ms) {
    *elapsed_ms = std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  }
  return true;
}

}  // namespace cv84x6
