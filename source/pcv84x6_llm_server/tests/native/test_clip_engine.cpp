// Host unit tests for ClipEngine + C ABI + CLIP/SigLIP image preprocessing.
// Runs without NPU via fake_bm, under both normal GCC and ASan/UBSan/LSan.
#include "clip_engine.h"
#include "fake_bm.h"
#include "vision.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>
#include <zlib.h>

extern "C" {
void* cv_clip_create_with_cores(const char* model_path, const char* config_dir, int dev,
                                const char** err, const int* ids, int count, int declared);
void* cv_clip_create(const char* model_path, const char* config_dir, int dev, const char** err);
void cv_clip_destroy(void* h);
int cv_clip_fault(void* h);
int cv_clip_info(void* h, int* embed_dim, int* image_size, int* max_seq_len,
                 int* max_v_batch, int* max_t_batch, int* num_cores);
int cv_clip_preprocess_image(void* h, const unsigned char* data, int len,
                             float* out_chw, const char** err);
int cv_clip_encode_images(void* h, const float* pixels_chw, int count,
                          float* out_embeds, double* elapsed_ms, const char** err);
int cv_clip_encode_texts(void* h, const int32_t* token_ids, const int32_t* lengths, int count,
                         float* out_embeds, double* elapsed_ms, const char** err);
}

namespace {

int checks = 0;
int failures = 0;

void check(bool ok, const char* msg) {
  ++checks;
  if (!ok) {
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", msg);
  }
}

uint16_t f32_to_bf16(float f) {
  uint32_t u = 0;
  std::memcpy(&u, &f, 4);
  return static_cast<uint16_t>(u >> 16);
}

float bf16_to_f32(uint16_t b) {
  uint32_t u = static_cast<uint32_t>(b) << 16;
  float f = 0.0f;
  std::memcpy(&f, &u, 4);
  return f;
}

// Build a minimal valid RGB PNG in memory (no external tools).
std::string make_png(int w, int h, uint8_t r, uint8_t g, uint8_t b) {
  auto put_be32 = [](std::string& s, uint32_t v) {
    s.push_back(static_cast<char>((v >> 24) & 0xFF));
    s.push_back(static_cast<char>((v >> 16) & 0xFF));
    s.push_back(static_cast<char>((v >> 8) & 0xFF));
    s.push_back(static_cast<char>(v & 0xFF));
  };
  auto add_chunk = [&](std::string& s, const char* type, const std::string& data) {
    put_be32(s, static_cast<uint32_t>(data.size()));
    s.append(type, 4);
    s.append(data);
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, reinterpret_cast<const Bytef*>(type), 4);
    if (!data.empty()) {
      crc = crc32(crc, reinterpret_cast<const Bytef*>(data.data()), static_cast<uInt>(data.size()));
    }
    put_be32(s, static_cast<uint32_t>(crc));
  };

  std::string out("\x89PNG\r\n\x1a\n", 8);
  std::string ihdr;
  put_be32(ihdr, static_cast<uint32_t>(w));
  put_be32(ihdr, static_cast<uint32_t>(h));
  ihdr.push_back(8);  // bit depth
  ihdr.push_back(2);  // RGB
  ihdr.push_back(0);
  ihdr.push_back(0);
  ihdr.push_back(0);
  add_chunk(out, "IHDR", ihdr);

  std::string raw;
  for (int y = 0; y < h; ++y) {
    raw.push_back(0);  // filter None
    for (int x = 0; x < w; ++x) {
      raw.push_back(static_cast<char>((r + x) & 0xFF));
      raw.push_back(static_cast<char>((g + y) & 0xFF));
      raw.push_back(static_cast<char>(b));
    }
  }
  uLongf comp_len = compressBound(static_cast<uLong>(raw.size()));
  std::string comp(comp_len, '\0');
  compress2(reinterpret_cast<Bytef*>(&comp[0]), &comp_len,
            reinterpret_cast<const Bytef*>(raw.data()), static_cast<uLong>(raw.size()), 6);
  comp.resize(comp_len);
  add_chunk(out, "IDAT", comp);
  add_chunk(out, "IEND", "");
  return out;
}

struct TempDir {
  std::string path;
  TempDir() {
    char tmpl[] = "/tmp/clip_ut_XXXXXX";
    char* p = mkdtemp(tmpl);
    path = p ? p : "";
  }
  ~TempDir() {
    if (!path.empty()) {
      std::string cmd = "rm -rf " + path;
      (void)std::system(cmd.c_str());
    }
  }
};

void write_embf(const std::string& path, uint32_t vocab, uint32_t hidden) {
  std::ofstream out(path, std::ios::binary);
  uint32_t hdr[16] = {0x46424D45u, 1u, vocab, hidden, 0u, hidden * 2u, 64u,
                      0, 0, 0, 0, 0, 0, 0, 0, 0};
  out.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
  std::vector<uint16_t> rows(static_cast<size_t>(vocab) * hidden, 0);
  for (uint32_t v = 0; v < vocab; ++v) {
    for (uint32_t c = 0; c < hidden; ++c) {
      rows[static_cast<size_t>(v) * hidden + c] = f32_to_bf16(static_cast<float>((v + 1) * 0.25f + c * 0.01f));
    }
  }
  out.write(reinterpret_cast<const char*>(rows.data()), static_cast<std::streamsize>(rows.size() * 2));
}

struct MultiStageNet {
  fake_bm::FakeNet* net = nullptr;
  std::vector<bm_stage_info_t> stages;
  std::vector<std::vector<bm_shape_t>> in_shapes;
  std::vector<std::vector<bm_shape_t>> out_shapes;
  std::vector<std::vector<bm_device_mem_t>> in_mems;
  std::vector<std::vector<bm_device_mem_t>> out_mems;
};

void clear_nets(std::vector<MultiStageNet>& owned) {
  fake_bm::reset();
  for (auto* n : fake_bm::nets) delete n;
  fake_bm::nets.clear();
  owned.clear();
}

void build_clip_fixture(std::vector<MultiStageNet>& owned,
                        int image_size, int seq_len, int text_hidden, int embed_dim,
                        bool has_mask, bool has_pool_idx, int num_core = 4,
                        const std::vector<int>& batches = {1, 4, 8}) {
  clear_nets(owned);
  owned.resize(2);

  // Vision encoder: [B, 3, H, W] F32 -> [B, embed_dim] F32
  {
    auto& ms = owned[0];
    ms.net = new fake_bm::FakeNet();
    ms.net->name = "vision_encoder";
    ms.net->in_dt = {BM_FLOAT32};
    ms.net->out_dt = {BM_FLOAT32};
    ms.stages.resize(batches.size());
    ms.in_shapes.resize(batches.size());
    ms.out_shapes.resize(batches.size());
    ms.in_mems.resize(batches.size());
    ms.out_mems.resize(batches.size());
    for (size_t i = 0; i < batches.size(); ++i) {
      const int b = batches[i];
      ms.in_shapes[i] = {fake_bm::shape4(b, 3, image_size, image_size)};
      ms.out_shapes[i] = {fake_bm::shape2(b, embed_dim)};
      ms.in_mems[i] = {fake_bm::mem(0, static_cast<unsigned int>(b * 3 * image_size * image_size * 4))};
      ms.out_mems[i] = {fake_bm::mem(0, static_cast<unsigned int>(b * embed_dim * 4))};
      ms.stages[i].input_shapes = ms.in_shapes[i].data();
      ms.stages[i].output_shapes = ms.out_shapes[i].data();
      ms.stages[i].input_mems = ms.in_mems[i].data();
      ms.stages[i].output_mems = ms.out_mems[i].data();
    }
    auto& info = ms.net->info;
    info.name = ms.net->name.c_str();
    info.is_dynamic = false;
    info.core_num = num_core;
    info.input_num = 1;
    info.output_num = 1;
    info.input_dtypes = ms.net->in_dt.data();
    info.output_dtypes = ms.net->out_dt.data();
    info.stage_num = static_cast<int>(batches.size());
    info.stages = ms.stages.data();
    fake_bm::nets.push_back(ms.net);
  }

  // Text encoder: [B, S, C] BF16 (+ optional mask [B, 1, S, S] BF16) (+ optional pool [B] INT32) -> [B, embed_dim] F32
  {
    auto& ms = owned[1];
    ms.net = new fake_bm::FakeNet();
    ms.net->name = "text_encoder";
    ms.net->in_dt = {BM_BFLOAT16};
    if (has_mask) ms.net->in_dt.push_back(BM_BFLOAT16);
    if (has_pool_idx) ms.net->in_dt.push_back(BM_INT32);
    ms.net->out_dt = {BM_FLOAT32};
    ms.stages.resize(batches.size());
    ms.in_shapes.resize(batches.size());
    ms.out_shapes.resize(batches.size());
    ms.in_mems.resize(batches.size());
    ms.out_mems.resize(batches.size());
    for (size_t i = 0; i < batches.size(); ++i) {
      const int b = batches[i];
      ms.in_shapes[i] = {fake_bm::shape3(b, seq_len, text_hidden)};
      ms.in_mems[i] = {fake_bm::mem(0, static_cast<unsigned int>(b * seq_len * text_hidden * 2))};
      if (has_mask) {
        ms.in_shapes[i].push_back(fake_bm::shape4(b, 1, seq_len, seq_len));
        ms.in_mems[i].push_back(fake_bm::mem(0, static_cast<unsigned int>(b * seq_len * seq_len * 2)));
      }
      if (has_pool_idx) {
        bm_shape_t p{};
        p.num_dims = 1;
        p.dims[0] = b;
        ms.in_shapes[i].push_back(p);
        ms.in_mems[i].push_back(fake_bm::mem(0, static_cast<unsigned int>(b * 4)));
      }
      ms.out_shapes[i] = {fake_bm::shape2(b, embed_dim)};
      ms.out_mems[i] = {fake_bm::mem(0, static_cast<unsigned int>(b * embed_dim * 4))};
      ms.stages[i].input_shapes = ms.in_shapes[i].data();
      ms.stages[i].output_shapes = ms.out_shapes[i].data();
      ms.stages[i].input_mems = ms.in_mems[i].data();
      ms.stages[i].output_mems = ms.out_mems[i].data();
    }
    auto& info = ms.net->info;
    info.name = ms.net->name.c_str();
    info.is_dynamic = false;
    info.core_num = num_core;
    info.input_num = static_cast<int>(ms.net->in_dt.size());
    info.output_num = 1;
    info.input_dtypes = ms.net->in_dt.data();
    info.output_dtypes = ms.net->out_dt.data();
    info.stage_num = static_cast<int>(batches.size());
    info.stages = ms.stages.data();
    fake_bm::nets.push_back(ms.net);
  }
}

void write_clip_config(const std::string& path, const std::string& family,
                       int img_sz, const std::string& resample, bool crop,
                       int vocab, int hidden, int seq_len, int embed_dim,
                       const std::string& mask_mode) {
  std::ofstream out(path);
  out << "{\n"
      << "  \"model_type\": \"clip_dual_tower\",\n"
      << "  \"clip_family\": \"" << family << "\",\n"
      << "  \"embed_dim\": " << embed_dim << ",\n"
      << "  \"vision\": {\n"
      << "    \"image_size\": " << img_sz << ",\n"
      << "    \"resample\": \"" << resample << "\",\n"
      << "    \"do_center_crop\": " << (crop ? "true" : "false") << ",\n"
      << "    \"mean\": [0.5, 0.5, 0.5],\n"
      << "    \"std\": [0.5, 0.5, 0.5]\n"
      << "  },\n"
      << "  \"text\": {\n"
      << "    \"vocab_size\": " << vocab << ",\n"
      << "    \"hidden_size\": " << hidden << ",\n"
      << "    \"max_seq_len\": " << seq_len << ",\n"
      << "    \"mask_mode\": \"" << mask_mode << "\"\n"
      << "  }\n"
      << "}\n";
}

void test_siglip_and_batching() {
  TempDir tmp;
  const std::string cfg_dir = tmp.path + "/config";
  (void)std::system(("mkdir -p " + cfg_dir).c_str());
  const std::string model_path = tmp.path + "/siglip2-test.bmodel";
  write_embf(tmp.path + "/embed_bf16.bin", 64, 16);
  write_clip_config(cfg_dir + "/clip_config.json", "siglip", 8, "bilinear", false,
                    64, 16, 6, 8, "none");

  std::vector<MultiStageNet> owned;
  build_clip_fixture(owned, 8, 6, 16, 8, false, false, 4, {1, 4, 8});

  // Deterministic fake compute: write non-zero vectors derived from first input element.
  fake_bm::on_launch = [](const char* name, const bm_tensor_t* in, int ni, bm_tensor_t* out, int no) {
    (void)ni;
    (void)no;
    const int b = out[0].shape.dims[0];
    const int d = out[0].shape.dims[1];
    std::vector<float> res(static_cast<size_t>(b) * d, 0.0f);
    if (std::strcmp(name, "vision_encoder") == 0) {
      const auto* px = static_cast<const float*>(fake_bm::host_ptr(in[0].device_mem.u.device.device_addr));
      const size_t stride = static_cast<size_t>(in[0].shape.dims[1]) * in[0].shape.dims[2] * in[0].shape.dims[3];
      for (int i = 0; i < b; ++i) {
        const float seed = px[static_cast<size_t>(i) * stride] + 1.0f;
        for (int j = 0; j < d; ++j) res[static_cast<size_t>(i) * d + j] = seed + 0.1f * (j + 1);
      }
    } else {
      const auto* emb = static_cast<const uint16_t*>(fake_bm::host_ptr(in[0].device_mem.u.device.device_addr));
      const size_t stride = static_cast<size_t>(in[0].shape.dims[1]) * in[0].shape.dims[2];
      for (int i = 0; i < b; ++i) {
        const float seed = bf16_to_f32(emb[static_cast<size_t>(i) * stride]) + 0.5f;
        for (int j = 0; j < d; ++j) res[static_cast<size_t>(i) * d + j] = seed + 0.2f * (j + 1);
      }
    }
    fake_bm::device_write(out[0].device_mem.u.device.device_addr,
                          reinterpret_cast<const unsigned char*>(res.data()),
                          res.size() * sizeof(float));
  };

  const char* err = nullptr;
  void* h = cv_clip_create(model_path.c_str(), cfg_dir.c_str(), 0, &err);
  check(h != nullptr, "cv_clip_create siglip succeeded");
  int ed = 0, isz = 0, msl = 0, mvb = 0, mtb = 0, nc = 0;
  check(cv_clip_info(h, &ed, &isz, &msl, &mvb, &mtb, &nc) == 0, "cv_clip_info ok");
  check(ed == 8 && isz == 8 && msl == 6 && mvb == 8 && mtb == 8 && nc == 4, "info matches config");

  // Preprocess PNG via C API
  const std::string png = make_png(16, 12, 128, 64, 32);
  std::vector<float> chw(3 * 8 * 8, 0.0f);
  check(cv_clip_preprocess_image(h, reinterpret_cast<const unsigned char*>(png.data()),
                                 static_cast<int>(png.size()), chw.data(), &err) == 0,
        "preprocess_image bilinear PNG ok");
  // Check normalized range [-1, 1] for mean=0.5, std=0.5
  bool in_range = true;
  for (float v : chw) if (v < -1.001f || v > 1.001f) in_range = false;
  check(in_range, "normalized pixels within [-1, 1]");

  // Encode 10 images -> splits into B=8 + B=1 + B=1 (or B=8 + ...); check exact L2 norm == 1.0
  std::vector<float> batch10(10 * 3 * 8 * 8, 0.25f);
  std::vector<float> img_out(10 * 8, 0.0f);
  double ms = -1.0;
  check(cv_clip_encode_images(h, batch10.data(), 10, img_out.data(), &ms, &err) == 0,
        "encode_images count=10 ok");
  check(ms >= 0.0, "vision elapsed_ms populated");
  for (int i = 0; i < 10; ++i) {
    double n2 = 0.0;
    for (int j = 0; j < 8; ++j) n2 += img_out[i * 8 + j] * img_out[i * 8 + j];
    check(std::fabs(std::sqrt(n2) - 1.0) < 1e-5, "image embedding L2-normalized");
  }

  // Encode 5 texts -> selects B=8 stage (tail rows 5..7 zeroed), check L2 norm == 1.0
  std::vector<int32_t> tids(5 * 6, 0);
  std::vector<int32_t> lens(5, 3);
  for (int i = 0; i < 5; ++i) {
    tids[i * 6 + 0] = i + 1;
    tids[i * 6 + 1] = i + 2;
    tids[i * 6 + 2] = 1;
  }
  std::vector<float> txt_out(5 * 8, 0.0f);
  check(cv_clip_encode_texts(h, tids.data(), lens.data(), 5, txt_out.data(), &ms, &err) == 0,
        "encode_texts count=5 ok");
  for (int i = 0; i < 5; ++i) {
    double n2 = 0.0;
    for (int j = 0; j < 8; ++j) n2 += txt_out[i * 8 + j] * txt_out[i * 8 + j];
    check(std::fabs(std::sqrt(n2) - 1.0) < 1e-5, "text embedding L2-normalized");
  }

  // Out-of-vocab token rejected cleanly WITHOUT faulting engine
  tids[0] = 999;
  check(cv_clip_encode_texts(h, tids.data(), lens.data(), 1, txt_out.data(), nullptr, &err) != 0,
        "out-of-vocab token rejected");
  check(cv_clip_fault(h) == 0, "bad input does not latch hardware fault");

  // Clean destroy frees ALL allocated ION buffers (even if bmrt_destroy throws!)
  fake_bm::bmrt_destroy_throws = true;
  cv_clip_destroy(h);
  check(fake_bm::active_allocs.empty(), "all NPU ION buffers freed on destroy");
  clear_nets(owned);
}

void test_clip_causal_mask_pool_and_cores() {
  TempDir tmp;
  const std::string cfg_dir = tmp.path + "/config";
  (void)std::system(("mkdir -p " + cfg_dir).c_str());
  const std::string model_path = tmp.path + "/clip-l14.bmodel";
  write_embf(tmp.path + "/embed_bf16.bin", 128, 16);
  write_clip_config(cfg_dir + "/clip_config.json", "clip", 8, "bicubic", true,
                    128, 16, 6, 8, "causal");

  std::vector<MultiStageNet> owned;
  build_clip_fixture(owned, 8, 6, 16, 8, true, true, 2, {1, 4});

  bool saw_causal_mask = false;
  bool saw_pool_idx = false;
  fake_bm::on_launch = [&](const char* name, const bm_tensor_t* in, int ni, bm_tensor_t* out, int no) {
    (void)no;
    if (std::strcmp(name, "text_encoder") == 0 && ni == 3) {
      const auto* m = static_cast<const uint16_t*>(fake_bm::host_ptr(in[1].device_mem.u.device.device_addr));
      // Valid length = 4 -> row 2 sees cols 0..2 (0), cols 3..5 (0xC61C); row 4 sees cols 0..3 (0), cols 4..5 (0xC61C)
      if (m[2 * 6 + 0] == 0 && m[2 * 6 + 2] == 0 && m[2 * 6 + 3] == 0xC61Cu &&
          m[4 * 6 + 3] == 0 && m[4 * 6 + 4] == 0xC61Cu) {
        saw_causal_mask = true;
      }
      const auto* pi = static_cast<const int32_t*>(fake_bm::host_ptr(in[2].device_mem.u.device.device_addr));
      if (pi[0] == 3) saw_pool_idx = true;  // b=0 * S=6 + (len=4 - 1) = 3
    }
    const int b = out[0].shape.dims[0];
    const int d = out[0].shape.dims[1];
    std::vector<float> res(static_cast<size_t>(b) * d, 1.0f);
    fake_bm::device_write(out[0].device_mem.u.device.device_addr,
                          reinterpret_cast<const unsigned char*>(res.data()),
                          res.size() * sizeof(float));
  };

  // Mismatched core_list (3 cores vs 2-core bmodel) rejected
  const char* err = nullptr;
  const int bad_cores[1] = {3};
  void* bad = cv_clip_create_with_cores(model_path.c_str(), cfg_dir.c_str(), 0, &err, bad_cores, 1, 1);
  check(bad == nullptr, "mismatched core_list rejected");

  // Valid 2-core physical affinity [2, 3]
  const int cores2[2] = {2, 3};
  void* h = cv_clip_create_with_cores(model_path.c_str(), cfg_dir.c_str(), 0, &err, cores2, 2, 2);
  check(h != nullptr, "2-core physical affinity [2,3] load ok");

  // Center-crop preprocess on non-square image (20x10 -> resize to 16x8 -> crop 8x8)
  const std::string png = make_png(20, 10, 200, 100, 50);
  std::vector<float> chw(3 * 8 * 8, 0.0f);
  check(cv_clip_preprocess_image(h, reinterpret_cast<const unsigned char*>(png.data()),
                                 static_cast<int>(png.size()), chw.data(), &err) == 0,
        "preprocess_image bicubic+center_crop ok");

  int32_t tids[6] = {10, 20, 30, 40, 40, 40};
  int32_t len = 4;
  float out[8] = {};
  check(cv_clip_encode_texts(h, tids, &len, 1, out, nullptr, &err) == 0, "clip text encode ok");
  check(saw_causal_mask, "causal attention mask verified");
  check(saw_pool_idx, "EOS pool_indices verified");
  check(!fake_bm::core_lists.empty() && fake_bm::core_lists.back() == std::vector<int>({2, 3}),
        "launched with physical cores [2,3]");

  // Fault latching on launch failure
  fake_bm::fail_launch = true;
  check(cv_clip_encode_texts(h, tids, &len, 1, out, nullptr, &err) != 0, "launch failure reported");
  check(cv_clip_fault(h) == 1, "hardware fault latched");
  const size_t launches_after_fault = fake_bm::launches.size();
  check(cv_clip_encode_texts(h, tids, &len, 1, out, nullptr, &err) != 0, "subsequent call blocked");
  check(fake_bm::launches.size() == launches_after_fault, "no launch issued while faulted");

  cv_clip_destroy(h);
  check(fake_bm::active_allocs.empty(), "ION freed after faulted destroy");
  clear_nets(owned);
}

void test_chinese_clip_bidirectional_mask() {
  TempDir tmp;
  const std::string cfg_dir = tmp.path + "/config";
  (void)std::system(("mkdir -p " + cfg_dir).c_str());
  const std::string model_path = tmp.path + "/cn-clip.bmodel";
  write_embf(tmp.path + "/embed_bf16.bin", 128, 16);
  write_clip_config(cfg_dir + "/clip_config.json", "chinese_clip", 8, "bicubic", false,
                    128, 16, 6, 8, "bidirectional");

  std::vector<MultiStageNet> owned;
  build_clip_fixture(owned, 8, 6, 16, 8, true, false, 1, {1, 4});

  bool saw_bidi_mask = false;
  fake_bm::on_launch = [&](const char* name, const bm_tensor_t* in, int ni, bm_tensor_t* out, int no) {
    (void)no;
    if (std::strcmp(name, "text_encoder") == 0 && ni == 2) {
      const auto* m = static_cast<const uint16_t*>(fake_bm::host_ptr(in[1].device_mem.u.device.device_addr));
      // Valid length = 3 -> row 0 sees cols 0..2 (0), cols 3..5 (0xC61C) -- bidirectional!
      if (m[0 * 6 + 0] == 0 && m[0 * 6 + 2] == 0 && m[0 * 6 + 3] == 0xC61Cu) {
        saw_bidi_mask = true;
      }
    }
    const int b = out[0].shape.dims[0];
    const int d = out[0].shape.dims[1];
    std::vector<float> res(static_cast<size_t>(b) * d, 2.0f);
    fake_bm::device_write(out[0].device_mem.u.device.device_addr,
                          reinterpret_cast<const unsigned char*>(res.data()),
                          res.size() * sizeof(float));
  };

  const char* err = nullptr;
  const int core1[1] = {3};
  void* h = cv_clip_create_with_cores(model_path.c_str(), cfg_dir.c_str(), 0, &err, core1, 1, 1);
  check(h != nullptr, "1-core chinese_clip load ok");
  int32_t tids[6] = {101, 5, 102, 0, 0, 0};
  int32_t len = 3;
  float out[8] = {};
  check(cv_clip_encode_texts(h, tids, &len, 1, out, nullptr, &err) == 0, "cn-clip encode ok");
  check(saw_bidi_mask, "bidirectional padding mask verified");
  cv_clip_destroy(h);
  check(fake_bm::active_allocs.empty(), "cn-clip ION freed");
  clear_nets(owned);
}

}  // namespace

int main() {
  test_siglip_and_batching();
  test_clip_causal_mask_pool_and_cores();
  test_chinese_clip_bidirectional_mask();
  std::printf("test_clip_engine: %d passed, %d failed\n", checks - failures, failures);
  return failures ? 1 : 0;
}
