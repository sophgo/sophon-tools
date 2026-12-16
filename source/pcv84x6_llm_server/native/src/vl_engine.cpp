// Static PaddleOCR-VL-1.8 and PP-OCRv6 recognition. Both use tagged I/O.
// Every stage is resolved by shape: model_tool can reorder stages on combine.
#include "cv84x6_device.h"
#include "vl_engine.h"

#include "bmlib_runtime.h"
#include "bmruntime_interface.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <numeric>
#include <stdexcept>
#include <utility>
#include <vector>

namespace cv84x6 {
namespace {
using Mem = bm_device_mem_t;
using Shape = std::vector<int>;
using Shapes = std::vector<Shape>;
using Clock = std::chrono::steady_clock;

double now_ms() {
  return std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count();
}

uint16_t bf16(float v) {
  uint32_t b;
  std::memcpy(&b, &v, sizeof(b));
  return static_cast<uint16_t>((b + 0x7fff + ((b >> 16) & 1)) >> 16);
}

Mem view(Mem mem, size_t offset, size_t bytes) {
  if (offset > mem.size || bytes > mem.size - offset)
    throw std::out_of_range("OCR device buffer size");
  return bm_mem_from_device(bm_mem_get_device_addr(mem) + offset, bytes);
}

struct Graph {
  const bm_net_info_t* net;
  int stage;
};

struct Device {
  LaunchPlan plan_;
  bm_handle_t handle = nullptr;
  void* rt = nullptr;
  std::vector<Mem> owned;
  bool fault = false;

  ~Device() {
    for (auto mem : owned) bm_free_device(handle, mem);
    if (rt) {
      try {
        bmrt_destroy(rt);
      } catch (...) {
        // BMRT can throw on pool resize. Always release the device handle.
      }
    }
  }

  void check(bool ok, const char* why) {
    if (!ok) {
      fault = true;
      throw std::runtime_error(why);
    }
  }

  void load(const char* path, int dev, CoreOptions cores,
            LaunchPlan::Legacy legacy = LaunchPlan::Legacy::None) {
    check(!rt, "OCR device already open");
    handle = cv84x6::open_device(dev, plan_, cores);
    check(handle, "cannot open OCR device with requested core_list");
    rt = bmrt_create(handle);
    if (rt) bmrt_set_flags(rt, BM_RUNTIME_SHARE_MEM);  // serialized stages reuse scratch
    check(rt && bmrt_load_bmodel(rt, path), "OCR model load failed");
    check(plan_.inspect(rt, legacy), "inconsistent OCR core count");
  }

  Mem alloc(size_t bytes) {
    Mem mem{};
    check(bm_malloc_device_byte_heap_mask(handle, &mem, 3, bytes) == BM_SUCCESS,
          "OCR NPU memory exhausted");
    owned.push_back(mem);
    return mem;
  }

  void upload(Mem dst, const void* src, size_t bytes) {
    check(!fault && bm_memcpy_s2d(handle, view(dst, 0, bytes), const_cast<void*>(src))
                    == BM_SUCCESS, "OCR upload failed");
  }

  void read(void* dst, Mem src, size_t bytes) {
    check(bm_memcpy_d2s(handle, dst, view(src, 0, bytes)) == BM_SUCCESS, "OCR read failed");
  }

  Graph resolve(const std::string& name, const Shapes& in, const Shapes& out,
                bm_data_type_t it = BM_BFLOAT16, bm_data_type_t ot = BM_BFLOAT16,
                bool positions = false) {
    auto* net = bmrt_get_network_info(rt, name.c_str());
    auto matches = [](const Shapes& want, const bm_shape_t* have,
                      const bm_data_type_t* types, bm_data_type_t dt, bool with_pos = false) {
      for (size_t i = 0; i < want.size(); ++i) {
        if (types[i] != (with_pos && i == 1 ? BM_INT32 : dt) ||
            int(want[i].size()) != have[i].num_dims ||
            !std::equal(want[i].begin(), want[i].end(), have[i].dims)) return false;
      }
      return true;
    };
    if (net && !net->is_dynamic && net->addr_mode == ADDR_MODE_IO_TAG &&
        net->input_num == int(in.size()) && net->output_num == int(out.size())) {
      for (int s = 0; s < net->stage_num; ++s) {
        auto& st = net->stages[s];
        if (matches(in, st.input_shapes, net->input_dtypes, it, positions) &&
            matches(out, st.output_shapes, net->output_dtypes, ot)) return {net, s};
      }
    }
    throw std::runtime_error("Missing or incompatible static OCR graph " + name);
  }

  void launch_async(Graph g, std::initializer_list<Mem> in, std::initializer_list<Mem> out) {
    auto& stage = g.net->stages[g.stage];
    std::array<bm_tensor_t, 8> a{}, b{};
    auto bind = [](auto& tensors, std::initializer_list<Mem> mem, int count,
                   const bm_shape_t* shapes, const bm_data_type_t* types) {
      if (int(mem.size()) != count || mem.size() > tensors.size())
        throw std::runtime_error("OCR graph arity mismatch");
      int i = 0;
      for (auto buf : mem) {
        size_t size = bmrt_data_type_size(types[i]);
        for (int j = 0; j < shapes[i].num_dims; ++j) size *= shapes[i].dims[j];
        bmrt_tensor_with_device(&tensors[i], view(buf, 0, size), types[i], shapes[i]);
        tensors[i++].st_mode = BM_STORE_1N;
      }
    };
    bind(a, in, g.net->input_num, stage.input_shapes, g.net->input_dtypes);
    bind(b, out, g.net->output_num, stage.output_shapes, g.net->output_dtypes);
    check(!fault && plan_.launch(rt, g.net->name, a.data(), in.size(), b.data(),
                                           out.size(), true, true), "OCR launch failed");
  }

  void sync() {
    check(plan_.sync(handle) == BM_SUCCESS, "OCR sync failed");
  }

  void run(Graph g, std::initializer_list<Mem> in, std::initializer_list<Mem> out) {
    launch_async(g, in, out);
    sync();
  }
};

constexpr int kSeq = 2048, kVocab = 103424, kGroups = 9;
constexpr int kHiddenBytes = 1024 * 2;
constexpr int kRow = 4 * 128 * 2;  // K or V, two adjacent copies per KV head
constexpr int kPlane = kSeq * kRow;
constexpr int kPatch = 3 * 14 * 14;
constexpr int kMaxGrid = 56;
constexpr int kMaxPatches = kMaxGrid * kMaxGrid;

// For one still image t stays at the start of the image. Text after the
// image advances from max(t,h,w)+1. Each rotary half has sections 16/24/24.
struct Rotary {
  std::array<double, 64> freq;
  std::vector<uint16_t> cos, sin;

  Rotary() : cos(kSeq*128), sin(kSeq*128) {
    for (int j = 0; j < 64; ++j) freq[j] = std::pow(500000., -j/64.);
  }
  void prepare(int head, int side) {
    for (int i = 0; i < kSeq; ++i) {
      int p = i - head;
      for (int j = 0; j < 64; ++j) {
        int pos = i;
        if (p >= side * side) pos = i - side * side + side;
        else if (p >= 0) pos = head + (j < 16 ? 0 : j < 40 ? p/side : p%side);
        auto angle = pos * freq[j];
        size_t k = i*128+j;
        cos[k] = cos[k+64] = bf16(std::cos(angle));
        sin[k] = sin[k+64] = bf16(std::sin(angle));
      }
    }
  }
};
}  // namespace

struct VlEngine::Impl : Device {
  using Blocks = std::array<Graph, kGroups>;
  std::map<int, Blocks> prefill, decode;
  std::map<int, Graph> vit;
  Graph embed{}, lookup{}, lm{};
  Mem positions{}, pixels{}, ids{}, hidden[2]{}, cos{}, sin{}, mask{}, kv{}, token{};
  Mem embed_table{};
  bool has_embed_table = false;
  std::vector<uint16_t> host_mask;
  Rotary rope;
  VlTimings tm{};
  std::string error;
  int pos = 0, last = -1;
  bool pending = false;

  void setup() {
    for (int grid : {32, 40, 56}) {
      int n = grid * grid;
      vit[grid] = resolve("vit", {{n, kPatch}, {n}}, {{n/4, 1024}}, BM_FLOAT32, BM_BFLOAT16, true);
    }
    embed = resolve("embedding", {{1, kSeq}}, {{1, kSeq, 1024}}, BM_INT32);
    lookup = resolve("embedding", {{1, 1}}, {{1, 1, 1024}}, BM_INT32);
    lm = resolve("lm_head", {{1, 1024}}, {{1, 1}}, BM_BFLOAT16, BM_INT32);
    // Direct device slice of the resident BF16 embedding table skips a 1-core
    // Gather launch + S2D upload on every decode token (fallback to `lookup` if absent).
    int coeff_count = 0;
    const auto* coeff = bmrt_get_coeff_info(rt, embed.net->name, 0, &coeff_count);
    if (coeff && coeff_count == 1 &&
        coeff->device_mem.size == static_cast<unsigned>(kVocab * kHiddenBytes)) {
      embed_table = coeff->device_mem;
      has_embed_table = true;
    }
    for (int i = 0; i < kGroups; ++i) {
      auto attach = [&](int n, int w) {
        Shape x{1,n,1024}, rot{1,n,1,128};
        Shapes in{x, rot, rot, {1,1,n,w}}, out{x};
        for (int a = 0; a < 4; ++a) {
          if (n == 1) in.push_back({1,w-1,4,128});
          out.push_back({1,n,4,128});
        }
        auto& groups = n == 1 ? decode : prefill;
        groups[w][i] = resolve((n == 1 ? "dec" : "pf") + std::to_string(i), in, out);
      };
      for (int n : {320, 512, 896, kSeq}) attach(n, n);
      for (int w = 512; w <= kSeq; w += 256) attach(1, w);
    }
    positions = alloc(kMaxPatches*sizeof(int32_t));
    pixels = alloc(kMaxPatches*kPatch*sizeof(float));
    ids = alloc(kSeq*sizeof(int32_t));
    for (auto& x : hidden) x = alloc(kSeq*kHiddenBytes);
    cos = alloc(kSeq*256);
    sin = alloc(kSeq*256);
    mask = alloc(kSeq*kSeq*2);
    kv = alloc(kGroups*4*kPlane);
    token = alloc(sizeof(int32_t));
    host_mask.resize(kSeq*kSeq);
  }

  int forward(bool step, double prefill_start = 0, int32_t decode_tok = -1) {
    auto it = (step ? decode : prefill).lower_bound(pos + int(step));
    const int w = it->first, n = step ? 1 : w;
    const int offset = step ? pos : 0;
    const uint16_t masked = bf16(-9984.f);
    if (step) {
      std::fill_n(host_mask.data(), pos, 0);
      std::fill(host_mask.data() + pos, host_mask.data() + w - 1, masked);
      host_mask[w - 1] = 0;  // current KV is appended after w-1 history rows
      upload(mask, host_mask.data(), static_cast<size_t>(w) * 2);
    } else {
      for (int i = 0; i < n; ++i) {
        const int allow = std::min(pos, i + 1);
        std::fill_n(host_mask.data() + i * w, allow, 0);
        std::fill(host_mask.data() + i * w + allow, host_mask.data() + (i + 1) * w, masked);
      }
      upload(mask, host_mask.data(), static_cast<size_t>(n) * w * 2);
      // Upload the full session RoPE table once per prefill; decode steps slice on-device.
      upload(cos, rope.cos.data(), static_cast<size_t>(kSeq) * 256);
      upload(sin, rope.sin.data(), static_cast<size_t>(kSeq) * 256);
    }
    Mem step_cos = view(cos, static_cast<size_t>(offset) * 256, static_cast<size_t>(n) * 256);
    Mem step_sin = view(sin, static_cast<size_t>(offset) * 256, static_cast<size_t>(n) * 256);
    Mem x = hidden[0], y = hidden[1];
    if (step && decode_tok >= 0 && has_embed_table) {
      x = view(embed_table, static_cast<size_t>(decode_tok) * kHiddenBytes, kHiddenBytes);
    }
    for (int i = 0; i < kGroups; ++i) {
      auto hist = [&](int j) { return view(kv, (4*i+j)*kPlane, (w-1)*kRow); };
      auto output = [&](int j) { return view(kv, (4*i+j)*kPlane+offset*kRow, n*kRow); };
      auto out = {y, output(0), output(1), output(2), output(3)};
      if (step)
        launch_async(it->second[i], {x, step_cos, step_sin, mask, hist(0), hist(1), hist(2), hist(3)}, out);
      else
        launch_async(it->second[i], {x, step_cos, step_sin, mask}, out);
      if (step && i == 0 && decode_tok >= 0 && has_embed_table) {
        x = hidden[1];
        y = hidden[0];
      } else {
        std::swap(x, y);
      }
    }
    if (!step) {
      sync();
      double start = now_ms();
      tm.prefill_ms = start - prefill_start;
      run(lm, {view(x, (pos-1)*kHiddenBytes, kHiddenBytes)}, {token});
      int32_t id;
      read(&id, token, sizeof(id));
      tm.lm_ms += now_ms() - start;
      check(id >= 0 && id < kVocab, "Invalid OCR token");
      return id;
    }
    double lm_start = now_ms();
    launch_async(lm, {view(x, 0, kHiddenBytes)}, {token});
    sync();
    int32_t id;
    read(&id, token, sizeof(id));
    tm.lm_ms += now_ms() - lm_start;
    check(id >= 0 && id < kVocab, "Invalid OCR token");
    return id;
  }
};

VlEngine::VlEngine() : impl_(new Impl) {}
VlEngine::~VlEngine() = default;
std::string VlEngine::last_error() const { return impl_->error; }
int VlEngine::seq_len() const { return kSeq; }
int VlEngine::num_layers() const { return 2*kGroups; }
int VlEngine::hidden_size() const { return 1024; }
int VlEngine::image_tokens() const { return kMaxPatches/4; }
int VlEngine::vit_patches() const { return kMaxPatches; }
size_t VlEngine::kv_bytes_per_layer() const { return 2*kPlane; }
VlTimings VlEngine::timings() const { return impl_->tm; }

bool VlEngine::load(const std::string& path, int dev) {
  return load_with_cores(path, dev, {});
}

bool VlEngine::load_with_cores(const std::string& path, int dev, CoreOptions cores) {
  try {
    impl_->load(path.c_str(), dev, cores, LaunchPlan::Legacy::OcrLookup);
    impl_->setup();
    return true;
  } catch (const std::exception& ex) {
    impl_->error = ex.what();
    return false;
  }
}

bool VlEngine::prefill(const int32_t* ids, int n, int head, int gh, int gw, const float* patches) {
  auto& e = *impl_;
  e.last = -1;
  e.pending = false;
  e.tm = {};
  if (!ids || !patches || gh != gw || !e.vit.count(gh) || n <= 0 || n >= kSeq || head < 0 ||
      head > n - gh*gw/4 || !std::all_of(ids, ids+n, [](int i){return i >= 0 && i < kVocab;})) {
    e.error = "Invalid OCR grid, token or prompt length";
    return false;
  }
  try {
    e.pos = n;
    e.tm.prompt_tokens = n;
    e.tm.image_tokens = gh*gw/4;
    double start = now_ms();
    // Prefill writes the padded rows. Clear every other row on every new
    // session, including the first: masked NaNs still poison attention.
    uint32_t zero = 0;
    e.check(!e.fault && bm_memset_device_ext(e.handle, &zero, 4, e.kv) == BM_SUCCESS,
            "OCR KV initialization failed");
    std::array<int32_t, kSeq> padded{};
    std::copy_n(ids, n, padded.data());
    e.upload(e.ids, padded.data(), sizeof(padded));
    e.run(e.embed, {e.ids}, {e.hidden[0]});
    e.tm.embed_ms = now_ms() - start;
    start = now_ms();
    e.upload(e.pixels, patches, gh*gw*kPatch*sizeof(float));
    // Concatenated row-major tables for grids 32, 40, 56, in this order.
    std::array<int32_t, kMaxPatches> indices;
    int start_row = gh == 32 ? 0 : gh == 40 ? 1024 : 2624;
    std::iota(indices.begin(), indices.begin()+gh*gw, start_row);
    e.upload(e.positions, indices.data(), gh*gw*sizeof(int32_t));
    e.run(e.vit.at(gh), {e.pixels, e.positions}, {view(e.hidden[0], head*kHiddenBytes, gh*gw/4*kHiddenBytes)});
    e.tm.vit_ms = now_ms() - start;
    start = now_ms();
    e.rope.prepare(head, gh/2);
    e.last = e.forward(false, start);
    e.pending = true;
    return true;
  } catch (const std::exception& ex) {
    e.error = ex.what();
    return false;
  }
}

int32_t VlEngine::step() {
  auto& e = *impl_;
  if (e.pending) {
    e.pending = false;
    return e.last;
  }
  if (e.last < 0 || e.pos + 1 >= kSeq) {
    e.error = e.last < 0 ? "step before prefill" : "sequence exhausted";
    return -1;
  }
  try {
    double start = now_ms();
    if (e.has_embed_table) {
      e.last = e.forward(true, 0, e.last);
    } else {
      e.upload(e.ids, &e.last, sizeof(e.last));
      e.launch_async(e.lookup, {e.ids}, {e.hidden[0]});
      e.last = e.forward(true);
    }
    e.tm.decode_ms += now_ms() - start;
    ++e.tm.decode_steps;
    ++e.pos;
    return e.last;
  } catch (const std::exception& ex) {
    e.error = ex.what();
    return -1;
  }
}
}  // namespace cv84x6

namespace {
struct Recognizer : cv84x6::Device {
  std::map<std::pair<int, int>, cv84x6::Graph> stages;
  cv84x6::Mem pixels{}, ids{}, scores{};

  Recognizer(const char* path, int dev, cv84x6::CoreOptions cores) {
    if (!path) throw std::invalid_argument("Missing recognition BModel");
    load(path, dev, cores);
    for (int w : {320, 640, 1600}) {
      for (int b : {1, 4, 8, 16}) {
        stages[{b, w}] = resolve("rec", {{b, 3, 48, w}}, {{b, w/8}, {b, w/8}},
                                 BM_FLOAT32, BM_FLOAT32);
      }
    }
    pixels = alloc(16*3*48*1600*sizeof(float));
    ids = alloc(16*200*sizeof(float));
    scores = alloc(16*200*sizeof(float));
  }
};

void rec_error(const char** err, const std::exception& ex) {
  thread_local std::string message;
  message = ex.what();
  if (err) *err = message.c_str();
}
}  // namespace

void* cv_ocr_rec_open_with_cores(const char* path, int device, const char** err,
                                 const int* ids, int count, int declared) {
  try {
    return new Recognizer(path, device, {ids, count, declared});
  } catch (const std::exception& ex) {
    rec_error(err, ex);
    return nullptr;
  }
}

void* cv_ocr_rec_open(const char* path, int device, const char** err) {
  return cv_ocr_rec_open_with_cores(path, device, err, nullptr, 0, 0);
}

int cv_ocr_rec_run(void* handle, int batch, int width, const float* input,
                   float* ids, float* confidence, const char** err) {
  try {
    auto* r = static_cast<Recognizer*>(handle);
    if (!r || !input || !ids || !confidence || !r->stages.count({batch, width}))
      throw std::invalid_argument("Invalid recognition buffer or shape");
    r->upload(r->pixels, input, batch*3*48*width*sizeof(float));
    r->run(r->stages.at({batch, width}), {r->pixels}, {r->ids, r->scores});
    r->read(ids, r->ids, batch*(width/8)*sizeof(float));
    r->read(confidence, r->scores, batch*(width/8)*sizeof(float));
    return 0;
  } catch (const std::exception& ex) {
    rec_error(err, ex);
    return -1;
  }
}

void cv_ocr_rec_close(void* handle) {
  delete static_cast<Recognizer*>(handle);
}

namespace {
// PP-DocLayoutV4 fused encoder -> top-300 -> decoder runner on one bm_handle_t.
// Keeps the 13.44 MB encoder memory [1, 13125, 256] resident on device (zero D2S/S2D).
struct DocLayoutRunner : cv84x6::Device {
  static constexpr int kAnchors = 13125;
  static constexpr int kTopK = 300;
  static constexpr int kFeatDim = 256;
  static constexpr int kBoxDim = 10;
  static constexpr int kClasses = 25;

  void* dec_rt = nullptr;
  cv84x6::Graph enc{}, dec{};
  cv84x6::Mem img{}, scores{}, refs{}, features{}, memory{}, warp{};
  cv84x6::Mem dec_refs{}, dec_features{};
  cv84x6::Mem out_boxes{}, out_logits{}, out_rel{}, out_succ{};
  std::vector<float> h_scores, h_refs, h_features, h_sel_refs, h_sel_features;
  std::vector<int> order;

  DocLayoutRunner(const char* enc_path, const char* dec_path, int dev, cv84x6::CoreOptions cores)
      : h_scores(kAnchors), h_refs(kAnchors * kBoxDim), h_features(kAnchors * kFeatDim),
        h_sel_refs(kTopK * kBoxDim), h_sel_features(kTopK * kFeatDim), order(kAnchors) {
    if (!enc_path || !dec_path) throw std::invalid_argument("Missing DocLayoutV4 BModel path");
    load(enc_path, dev, cores);
    dec_rt = bmrt_create(handle);
    if (dec_rt) bmrt_set_flags(dec_rt, BM_RUNTIME_SHARE_MEM);
    check(dec_rt && bmrt_load_bmodel(dec_rt, dec_path), "DocLayoutV4 decoder load failed");
    check(plan_.inspect(dec_rt), "inconsistent DocLayout decoder core count");
    enc = resolve("enc", {{1, 3, 800, 800}},
                  {{1, kAnchors}, {1, kAnchors, kBoxDim}, {1, kAnchors, kFeatDim},
                   {1, kAnchors, kFeatDim}, {1, 5}},
                  BM_FLOAT32, BM_FLOAT32);
    auto* dnet = bmrt_get_network_info(dec_rt, "dec");
    check(dnet && !dnet->is_dynamic && dnet->addr_mode == ADDR_MODE_IO_TAG &&
              dnet->input_num == 3 && dnet->output_num == 4 && dnet->stage_num >= 1,
          "Missing or incompatible DocLayoutV4 decoder graph");
    auto match_f32 = [](const cv84x6::Shapes& want, const bm_shape_t* have,
                        const bm_data_type_t* types) {
      for (size_t i = 0; i < want.size(); ++i) {
        if (types[i] != BM_FLOAT32 || int(want[i].size()) != have[i].num_dims ||
            !std::equal(want[i].begin(), want[i].end(), have[i].dims)) return false;
      }
      return true;
    };
    const cv84x6::Shapes dec_in = {{1, kTopK, kBoxDim}, {1, kTopK, kFeatDim},
                                   {1, kAnchors, kFeatDim}};
    const cv84x6::Shapes dec_out = {{1, kTopK, kBoxDim}, {1, kTopK, kClasses},
                                    {1, kTopK, kTopK}, {1, kTopK, kTopK}};
    int found = -1;
    for (int s = 0; s < dnet->stage_num; ++s) {
      if (match_f32(dec_in, dnet->stages[s].input_shapes, dnet->input_dtypes) &&
          match_f32(dec_out, dnet->stages[s].output_shapes, dnet->output_dtypes)) {
        found = s;
        break;
      }
    }
    check(found >= 0, "DocLayoutV4 decoder tensor shape mismatch");
    dec = {dnet, found};

    img = alloc(1u * 3 * 800 * 800 * sizeof(float));
    scores = alloc(kAnchors * sizeof(float));
    refs = alloc(kAnchors * kBoxDim * sizeof(float));
    features = alloc(kAnchors * kFeatDim * sizeof(float));
    memory = alloc(kAnchors * kFeatDim * sizeof(float));
    warp = alloc(5 * sizeof(float));
    dec_refs = alloc(kTopK * kBoxDim * sizeof(float));
    dec_features = alloc(kTopK * kFeatDim * sizeof(float));
    out_boxes = alloc(kTopK * kBoxDim * sizeof(float));
    out_logits = alloc(kTopK * kClasses * sizeof(float));
    out_rel = alloc(kTopK * kTopK * sizeof(float));
    out_succ = alloc(kTopK * kTopK * sizeof(float));
  }

  ~DocLayoutRunner() {
    if (handle) plan_.sync(handle);
    if (dec_rt) {
      try { bmrt_destroy(dec_rt); } catch (...) {}
      dec_rt = nullptr;
    }
  }

  void run_layout(const float* image, float* boxes, float* logits,
                  float* relative, float* successor) {
    if (!image || !boxes || !logits || !relative || !successor)
      throw std::invalid_argument("Null DocLayoutV4 buffer");
    upload(img, image, 1u * 3 * 800 * 800 * sizeof(float));
    run(enc, {img}, {scores, refs, features, memory, warp});
    read(h_scores.data(), scores, h_scores.size() * sizeof(float));
    for (float s : h_scores) {
      if (!std::isfinite(s)) throw std::runtime_error("Invalid PP-DocLayoutV4 proposal scores");
    }
    std::iota(order.begin(), order.end(), 0);
    // Exact stable descending top-300 matching np.argsort(-scores[0], kind="stable")[:300].
    std::partial_sort(order.begin(), order.begin() + kTopK, order.end(),
                      [&](int a, int b) {
                        if (h_scores[a] != h_scores[b]) return h_scores[a] > h_scores[b];
                        return a < b;
                      });
    read(h_refs.data(), refs, h_refs.size() * sizeof(float));
    read(h_features.data(), features, h_features.size() * sizeof(float));
    for (int i = 0; i < kTopK; ++i) {
      const int idx = order[i];
      std::memcpy(h_sel_refs.data() + i * kBoxDim, h_refs.data() + idx * kBoxDim,
                  kBoxDim * sizeof(float));
      std::memcpy(h_sel_features.data() + i * kFeatDim, h_features.data() + idx * kFeatDim,
                  kFeatDim * sizeof(float));
    }
    upload(dec_refs, h_sel_refs.data(), h_sel_refs.size() * sizeof(float));
    upload(dec_features, h_sel_features.data(), h_sel_features.size() * sizeof(float));

    // Launch decoder using encoder's device-resident `memory` directly (0 copy).
    auto& stage = dec.net->stages[dec.stage];
    std::array<bm_tensor_t, 3> a{};
    std::array<bm_tensor_t, 4> b{};
    cv84x6::Mem in_mems[3] = {dec_refs, dec_features, memory};
    cv84x6::Mem out_mems[4] = {out_boxes, out_logits, out_rel, out_succ};
    for (int i = 0; i < 3; ++i) {
      size_t sz = bmrt_data_type_size(dec.net->input_dtypes[i]);
      for (int j = 0; j < stage.input_shapes[i].num_dims; ++j) sz *= stage.input_shapes[i].dims[j];
      bmrt_tensor_with_device(&a[i], cv84x6::view(in_mems[i], 0, sz),
                              dec.net->input_dtypes[i], stage.input_shapes[i]);
      a[i].st_mode = BM_STORE_1N;
    }
    for (int i = 0; i < 4; ++i) {
      size_t sz = bmrt_data_type_size(dec.net->output_dtypes[i]);
      for (int j = 0; j < stage.output_shapes[i].num_dims; ++j) sz *= stage.output_shapes[i].dims[j];
      bmrt_tensor_with_device(&b[i], cv84x6::view(out_mems[i], 0, sz),
                              dec.net->output_dtypes[i], stage.output_shapes[i]);
      b[i].st_mode = BM_STORE_1N;
    }
    check(!fault && plan_.launch(dec_rt, dec.net->name, a.data(), 3, b.data(), 4,
                                           true, true), "DocLayoutV4 decoder launch failed");
    sync();
    read(boxes, out_boxes, kTopK * kBoxDim * sizeof(float));
    read(logits, out_logits, kTopK * kClasses * sizeof(float));
    read(relative, out_rel, kTopK * kTopK * sizeof(float));
    read(successor, out_succ, kTopK * kTopK * sizeof(float));
  }
};
}  // namespace

void* cv_doclayout_open_with_cores(const char* enc_path, const char* dec_path, int device, const char** err,
                                   const int* ids, int count, int declared) {
  try {
    return new DocLayoutRunner(enc_path, dec_path, device, {ids, count, declared});
  } catch (const std::exception& ex) {
    rec_error(err, ex);
    return nullptr;
  }
}

void* cv_doclayout_open(const char* enc_path, const char* dec_path, int device, const char** err) {
  return cv_doclayout_open_with_cores(enc_path, dec_path, device, err, nullptr, 0, 0);
}

int cv_doclayout_run(void* handle, const float* image,
                     float* boxes, float* logits, float* relative, float* successor,
                     const char** err) {
  try {
    auto* r = static_cast<DocLayoutRunner*>(handle);
    if (!r) throw std::invalid_argument("Invalid DocLayoutV4 handle");
    r->run_layout(image, boxes, logits, relative, successor);
    return 0;
  } catch (const std::exception& ex) {
    rec_error(err, ex);
    return -1;
  }
}

void cv_doclayout_close(void* handle) {
  delete static_cast<DocLayoutRunner*>(handle);
}
