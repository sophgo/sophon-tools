// Host-side unit tests for 4-core static fused Qwen3.8-27B fast engine.
#include "bf16_fixture.h"
#include "fake_bm.h"
#include "qwen38_fast_engine.h"
#include "../../native/src/cv84x6_static_vit.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace cv84x6::q38;

namespace {

int g_pass = 0;
int g_fail = 0;

#define CHECK(cond, msg)                                                                   \
  do {                                                                                     \
    if (cond) {                                                                            \
      ++g_pass;                                                                            \
    } else {                                                                               \
      ++g_fail;                                                                            \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);                 \
    }                                                                                      \
  } while (0)

uint16_t f32_to_fp16_ref(float v) {
  uint32_t f;
  std::memcpy(&f, &v, 4);
  uint32_t sign = (f >> 16) & 0x8000u;
  int exp = static_cast<int>((f >> 23) & 0xFFu) - 127 + 15;
  uint32_t mant = f & 0x7FFFFFu;
  if (exp <= 0) {
    if (exp < -10) return static_cast<uint16_t>(sign);
    mant |= 0x800000u;
    uint32_t shift = static_cast<uint32_t>(14 - exp);
    return static_cast<uint16_t>(sign | (mant >> shift));
  }
  if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

struct FakeNetHolder {
  struct MultiStageBuf {
    std::vector<bm_stage_info_t> stages;
    std::vector<std::vector<bm_shape_t>> in_shapes;
    std::vector<std::vector<bm_shape_t>> out_shapes;
  };
  std::vector<std::unique_ptr<fake_bm::FakeNet>> owned;
  std::vector<std::unique_ptr<MultiStageBuf>> ms_owned;

  void add(const std::string& name,
           const std::vector<std::vector<int>>& in_shapes,
           const std::vector<bm_data_type_t>& in_dtypes,
           const std::vector<std::vector<int>>& out_shapes,
           const std::vector<bm_data_type_t>& out_dtypes,
           bool is_dynamic = false) {
    add_multi(name, {in_shapes}, in_dtypes, {out_shapes}, out_dtypes, is_dynamic);
  }

  void add_multi(const std::string& name,
                 const std::vector<std::vector<std::vector<int>>>& stage_in_shapes,
                 const std::vector<bm_data_type_t>& in_dtypes,
                 const std::vector<std::vector<std::vector<int>>>& stage_out_shapes,
                 const std::vector<bm_data_type_t>& out_dtypes,
                 bool is_dynamic = false) {
    auto n = std::make_unique<fake_bm::FakeNet>();
    auto ms = std::make_unique<MultiStageBuf>();
    n->name = name;
    n->in_dt = in_dtypes;
    n->out_dt = out_dtypes;
    const size_t nst = stage_in_shapes.size();
    ms->stages.resize(nst);
    ms->in_shapes.resize(nst);
    ms->out_shapes.resize(nst);
    for (size_t s = 0; s < nst; ++s) {
      ms->in_shapes[s].resize(stage_in_shapes[s].size());
      for (size_t i = 0; i < stage_in_shapes[s].size(); ++i) {
        ms->in_shapes[s][i].num_dims = static_cast<int>(stage_in_shapes[s][i].size());
        for (size_t d = 0; d < stage_in_shapes[s][i].size(); ++d)
          ms->in_shapes[s][i].dims[d] = stage_in_shapes[s][i][d];
      }
      ms->out_shapes[s].resize(stage_out_shapes[s].size());
      for (size_t i = 0; i < stage_out_shapes[s].size(); ++i) {
        ms->out_shapes[s][i].num_dims = static_cast<int>(stage_out_shapes[s][i].size());
        for (size_t d = 0; d < stage_out_shapes[s][i].size(); ++d)
          ms->out_shapes[s][i].dims[d] = stage_out_shapes[s][i][d];
      }
      ms->stages[s].input_shapes = ms->in_shapes[s].data();
      ms->stages[s].output_shapes = ms->out_shapes[s].data();
    }
    n->info.name = n->name.c_str();
    n->info.input_num = static_cast<int>(in_dtypes.size());
    n->info.output_num = static_cast<int>(out_dtypes.size());
    n->info.stage_num = static_cast<int>(nst);
    n->info.input_dtypes = n->in_dt.data();
    n->info.output_dtypes = n->out_dt.data();
    n->info.stages = ms->stages.data();
    n->info.addr_mode = ADDR_MODE_IO_TAG;
    n->info.is_dynamic = is_dynamic;
    fake_bm::nets.push_back(n.get());
    owned.push_back(std::move(n));
    ms_owned.push_back(std::move(ms));
  }

  ~FakeNetHolder() {
    fake_bm::nets.clear();
  }
};

struct ModelDims {
  int hidden = 2560;
  int vocab = 248320;
  int kv_heads = 2;
  int q_heads = 16;
  int head_dim = 256;
  int rot_dim = 64;
  int conv_dim = 8192;
  int lin_nh = 32;
  int lin_dk = 128;
  int lin_dv = 128;
  int vit_max_patches = 2304;
};

void populate_qwen35_fused4_nets(FakeNetHolder& h, const ModelDims& d,
                                 const std::vector<int>& windows,
                                 bool with_vit = true) {
  const int H = d.hidden;
  const int V = d.vocab;
  const int KVH = d.kv_heads;
  const int QH = d.q_heads;
  const int HD = d.head_dim;
  const int QDIM = QH * HD;
  const int RD = d.rot_dim;
  const int CD = d.conv_dim;
  const int CK = 4;
  const int LNH = d.lin_nh;
  const int LKH = 16;
  const int LDK = d.lin_dk;
  const int LDV = d.lin_dv;

  // 1. qwen35_shift_head: 7 ins, 5 outs
  h.add("qwen35_shift_head",
        {{1, 1, H}, {3, CK, CD}, {1, LNH, LDK, LDV}, {1, LNH, LDK, LDV}, {1, LNH, LDK, LDV},
         {1, 1, 1, RD}, {1, 1, 1, RD}},
        {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
        {{1, 1, H}, {3, CK, CD}, {1, 1, 2 * QDIM}, {1, 1, KVH, HD}, {1, 1, KVH, HD}},
        {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16});

  // 2. qwen35_shift_stage_{0..6} (multi-stage across windows): 11 ins, 5 outs
  for (int s = 0; s < 7; ++s) {
    std::vector<std::vector<std::vector<int>>> sin, sout;
    for (int w : windows) {
      sin.push_back({
          {1, 1, H}, {1, 1, 2 * QDIM}, {1, w, KVH, HD}, {1, w, KVH, HD}, {1, 1, 1, w},
          {3, CK, CD}, {1, LNH, LDK, LDV}, {1, LNH, LDK, LDV}, {1, LNH, LDK, LDV},
          {1, 1, 1, RD}, {1, 1, 1, RD},
      });
      sout.push_back({
          {1, 1, H}, {3, CK, CD}, {1, 1, 2 * QDIM}, {1, 1, KVH, HD}, {1, 1, KVH, HD},
      });
    }
    h.add_multi("qwen35_shift_stage_" + std::to_string(s),
                sin,
                std::vector<bm_data_type_t>(11, BM_BFLOAT16),
                sout,
                std::vector<bm_data_type_t>(5, BM_BFLOAT16));
  }

  // 3. qwen35_shift_tail (multi-stage across windows): 5 ins, 1 out
  {
    std::vector<std::vector<std::vector<int>>> sin, sout;
    for (int w : windows) {
      sin.push_back({
          {1, 1, H}, {1, 1, 2 * QDIM}, {1, w, KVH, HD}, {1, w, KVH, HD}, {1, 1, 1, w},
      });
      sout.push_back({{1, 1, H}});
    }
    h.add_multi("qwen35_shift_tail",
                sin, std::vector<bm_data_type_t>(5, BM_BFLOAT16),
                sout, {BM_BFLOAT16});
  }

  // 4. qwen35_lm_head: 1 in, 6 outs (4 logits chunks + [1,4] max_vals F32 + [1,4] max_idxs INT32)
  const int chunk = V / 4;
  h.add("qwen35_lm_head",
        {{1, 1, H}}, {BM_BFLOAT16},
        {{1, chunk}, {1, chunk}, {1, chunk}, {1, chunk}, {1, 4}, {1, 4}},
        {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32, BM_INT32});

  // 5. Prefill per-layer pre/post networks (L = 4, 16, 64, 256, 2048)
  const std::vector<int> pf_lens = {4, 16, 64, 256, 2048};
  for (int i = 0; i < 32; ++i) {
    const bool is_fa = ((i + 1) % 4 == 0);
    std::vector<std::vector<std::vector<int>>> pre_in, pre_out, post_in, post_out;
    for (int L : pf_lens) {
      if (!is_fa) {
        pre_in.push_back({{1, L, H}, {1, CK, CD}});
        pre_out.push_back({{1, L, LKH, LDK}, {1, L, LKH, LDK}, {1, L, LNH, LDV},
                           {1, L, LNH}, {1, L, LNH}, {1, L, LNH * LDV}, {1, CK, CD}});
        post_in.push_back({{1, L, H}, {1, L, LNH, LDV}, {1, L, LNH * LDV}});
        post_out.push_back({{1, L, H}});
      } else {
        pre_in.push_back({{1, L, H}, {1, L, 1, RD}, {1, L, 1, RD}});
        pre_out.push_back({{1, L, QH, HD}, {1, L, KVH, HD}, {1, L, KVH, HD}, {1, L, QDIM}});
        post_in.push_back({{1, L, H}, {1, L, QH, HD}, {1, L, QDIM}});
        post_out.push_back({{1, L, H}});
      }
    }
    if (!is_fa) {
      h.add_multi("qwen35_pf_L" + std::to_string(i) + "_pre",
                  pre_in, {BM_BFLOAT16, BM_BFLOAT16},
                  pre_out, std::vector<bm_data_type_t>(7, BM_BFLOAT16));
      h.add_multi("qwen35_pf_L" + std::to_string(i) + "_post",
                  post_in, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
                  post_out, {BM_BFLOAT16});
    } else {
      h.add_multi("qwen35_pf_L" + std::to_string(i) + "_pre",
                  pre_in, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
                  pre_out, std::vector<bm_data_type_t>(4, BM_BFLOAT16));
      h.add_multi("qwen35_pf_L" + std::to_string(i) + "_post",
                  post_in, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
                  post_out, {BM_BFLOAT16});
    }
  }

  // 6. qwen35_pf_gdn (L = 4, 16, 64, 256, 1024): 10 ins, 2 outs
  {
    const std::vector<int> gdn_lens = {4, 16, 64, 256, 1024};
    std::vector<std::vector<std::vector<int>>> gin, gout;
    for (int L : gdn_lens) {
      int C = std::min(L, 32);
      int n_steps = 0;
      for (int v = C; v > 1; v >>= 1) ++n_steps;
      int stop_step = (C >= 32) ? (n_steps - 1) : n_steps;
      gin.push_back({
          {1, L, LKH, LDK}, {1, L, LKH, LDK}, {1, L, LNH, LDV},
          {1, L, LNH}, {1, L, LNH}, {1, LNH, LDK, LDV},
          {C, C}, {1, 1, C, C}, {stop_step, 1, C, C}, {1, 1, C, C},
      });
      gout.push_back({{1, L, LNH, LDV}, {1, LNH, LDK, LDV}});
    }
    h.add_multi("qwen35_pf_gdn",
                gin, std::vector<bm_data_type_t>(10, BM_BFLOAT16),
                gout, {BM_BFLOAT16, BM_BFLOAT16});
  }

  // 7. qwen35_pf_fa_causal (0-mask fast buckets)
  {
    const std::vector<std::pair<int, int>> buckets = {
        {4, 4}, {16, 16}, {64, 64}, {256, 256}, {2048, 2048}, {2048, 4096},
    };
    std::vector<std::vector<std::vector<int>>> fin, fout;
    for (auto [mq, mk] : buckets) {
      fin.push_back({{1, mq, QH, HD}, {1, mk, KVH, HD}, {1, mk, KVH, HD}});
      fout.push_back({{1, mq, QH, HD}});
    }
    h.add_multi("qwen35_pf_fa_causal",
                fin, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
                fout, {BM_BFLOAT16});
  }

  // 8. qwen35_pf_fa (explicit mask fallback)
  {
    std::vector<std::vector<std::vector<int>>> fin, fout;
    for (int mq : {1, 4, 16, 64, 256}) {
      for (int mk : windows) {
        if (mk < mq) continue;
        fin.push_back({{1, mq, QH, HD}, {1, mk, KVH, HD}, {1, mk, KVH, HD}, {1, 1, mq, mk}});
        fout.push_back({{1, mq, QH, HD}});
      }
    }
    h.add_multi("qwen35_pf_fa",
                fin, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
                fout, {BM_BFLOAT16});
  }

  // 9. Optional ViT
  if (with_vit) {
    h.add("vit",
          {{d.vit_max_patches, 1536}, {d.vit_max_patches, 2},
           {d.vit_max_patches, 4}, {d.vit_max_patches, 4}},
          {BM_FLOAT32, BM_INT32, BM_INT32, BM_FLOAT32},
          {{d.vit_max_patches / 4, H}},
          {BM_BFLOAT16},
          /*is_dynamic=*/true);
  }
  (void)V;
}

std::string write_temp_embed_w8(const std::string& dir, int vocab, int hidden) {
  const std::string p = dir + "/embed_w8.bin";
  std::ofstream f(p, std::ios::binary);
  const int groups = hidden / static_cast<int>(kEmbedGroupSize);
  EmbedW8Header hdr{};
  hdr.magic = kEmbedW8Magic;
  hdr.version = kEmbedW8Version;
  hdr.vocab_size = static_cast<uint32_t>(vocab);
  hdr.hidden_size = static_cast<uint32_t>(hidden);
  hdr.group_size = kEmbedGroupSize;
  hdr.row_stride = static_cast<uint32_t>(hidden + groups * 2);
  hdr.data_offset = kEmbedW8HeaderBytes;
  uint8_t header_buf[kEmbedW8HeaderBytes] = {};
  std::memcpy(header_buf, &hdr, sizeof(hdr));
  f.write(reinterpret_cast<const char*>(header_buf), sizeof(header_buf));

  std::vector<uint8_t> row(hdr.row_stride, 0);
  // Format: [hidden uint8 codes (val = code - 128) | groups fp16 scales]
  for (int r = 0; r < vocab; ++r) {
    for (int j = 0; j < hidden; ++j) {
      row[j] = static_cast<uint8_t>((r * 13 + j * 7) % 255);
    }
    for (int g = 0; g < groups; ++g) {
      const float sc = 0.01f * static_cast<float>(1 + ((r + g) % 7));
      const uint16_t sc16 = f32_to_fp16_ref(sc);
      std::memcpy(row.data() + hidden + g * 2, &sc16, 2);
    }
    f.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
  }
  f.close();
  // Dummy bmodel file beside embed_w8.bin
  const std::string bm = dir + "/model.bmodel";
  std::ofstream fb(bm, std::ios::binary);
  fb << "FAKE";
  fb.close();
  return bm;
}

void test_bf16_and_embed_unpack() {
  CHECK(fp16_to_f32(0x0000u) == 0.0f, "fp16 +0");
  CHECK(fp16_to_f32(0x3C00u) == 1.0f, "fp16 +1");
  CHECK(fp16_to_f32(0xBC00u) == -1.0f, "fp16 -1");
  CHECK(bf16_to_f32(f32_to_bf16(-8192.0f)) == -8192.0f, "bf16 exact -8192");
  {
    uint32_t pos_tie = 0x3b568000u, neg_tie = 0xbb568000u;
    float pf, nf;
    std::memcpy(&pf, &pos_tie, 4);
    std::memcpy(&nf, &neg_tie, 4);
    CHECK(f32_to_bf16(pf) == 0x3b57u, "bf16 TPU RNA +half tie");
    CHECK(f32_to_bf16(nf) == 0xbb57u, "bf16 TPU RNA -half tie");
  }

  for (int H : {5120}) {
    const int groups = H / static_cast<int>(kEmbedGroupSize);
    std::vector<uint8_t> raw(static_cast<size_t>(H + groups * 2));
    for (int j = 0; j < H; ++j) {
      raw[j] = static_cast<uint8_t>(j % 256);
    }
    for (int g = 0; g < groups; ++g) {
      uint16_t sc16 = f32_to_fp16_ref(0.03125f * static_cast<float>(1 + (g % 5)));
      std::memcpy(raw.data() + H + g * 2, &sc16, 2);
    }
    std::vector<uint16_t> out(static_cast<size_t>(H));
    embed_unpack_row_bf16(raw.data(), H, out.data());
    bool all_ok = true;
    for (int g = 0; g < groups && all_ok; ++g) {
      uint16_t sc16 = 0;
      std::memcpy(&sc16, raw.data() + H + g * 2, 2);
      const float sc = fp16_to_f32(sc16);
      for (int i = 0; i < 128; ++i) {
        int j = g * 128 + i;
        uint16_t ref = f32_to_bf16(static_cast<float>(static_cast<int>(raw[j]) - 128) * sc);
        if (out[j] != ref) {
          all_ok = false;
          break;
        }
      }
    }
    CHECK(all_ok, "embed_unpack_row_bf16 H=5120 exact");
  }
}

void test_mrope_and_dp_and_gdn_consts() {
  MRopeTable rope;
  rope.init(64, 10000000.0);
  uint16_t cos1[64], sin1[64], cos3[64], sin3[64];
  rope.compute_1d_bf16(137, cos1, sin1);
  rope.compute_3d_bf16(137, 137, 137, cos3, sin3);
  CHECK(std::memcmp(cos1, cos3, sizeof(cos1)) == 0, "mrope 1d == 3d(p,p,p) cos");
  CHECK(std::memcmp(sin1, sin3, sizeof(sin1)) == 0, "mrope 1d == 3d(p,p,p) sin");

  // Check 3D interleaved [11, 11, 10]: T={0,3..30} (11), H={1,4..31} (11), W={2,5..29} (10)
  uint16_t cos_t[64], sin_t[64], cos_h[64], sin_h[64], cos_w[64], sin_w[64], cos_mix[64], sin_mix[64];
  rope.compute_1d_bf16(5, cos_t, sin_t);
  rope.compute_1d_bf16(11, cos_h, sin_h);
  rope.compute_1d_bf16(19, cos_w, sin_w);
  rope.compute_3d_bf16(5, 11, 19, cos_mix, sin_mix);
  bool interleave_ok = true;
  for (int i = 0; i < 32; ++i) {
    uint16_t ec = (i % 3 == 1) ? cos_h[i] : ((i < 30 && i % 3 == 2) ? cos_w[i] : cos_t[i]);
    uint16_t es = (i % 3 == 1) ? sin_h[i] : ((i < 30 && i % 3 == 2) ? sin_w[i] : sin_t[i]);
    if (cos_mix[i] != ec || cos_mix[i + 32] != ec || sin_mix[i] != es || sin_mix[i + 32] != es) {
      interleave_ok = false;
      break;
    }
  }
  CHECK(interleave_ok, "mrope 3d interleaved [11,11,10] exact");

  const std::vector<int> pf_lens = {4, 16, 64, 256, 512, 1024, 2048};
  auto c0 = plan_prefill_chunks_dp(3, pf_lens);
  CHECK(c0.empty(), "dp count=3 -> 0 prefill chunks");
  auto c1 = plan_prefill_chunks_dp(2051, pf_lens);
  CHECK(c1.size() == 1 && c1[0] == 2048, "dp count=2051 -> [2048] + 3 tail");
  auto c2 = plan_prefill_chunks_dp(260, pf_lens);
  CHECK(c2.size() == 2 && c2[0] == 256 && c2[1] == 4, "dp count=260 -> [256, 4]");
  auto c3 = plan_prefill_chunks_dp(4096, pf_lens);
  CHECK(c3.size() == 2 && c3[0] == 2048 && c3[1] == 2048, "dp count=4096 -> [2048, 2048]");

  GdnConstsBf16 gc;
  gc.build(32);
  const uint16_t one = f32_to_bf16(1.0f);
  CHECK(gc.stop_step == 4, "gdn C=32 Schur stop_step == 4");
  CHECK(gc.tril_inc[0 * 32 + 0] == one && gc.tril_inc[1 * 32 + 0] == one &&
            gc.tril_inc[0 * 32 + 1] == 0,
        "gdn tril_inc lower mask");
  CHECK(gc.tril_t[0 * 32 + 0] == one && gc.tril_t[0 * 32 + 1] == one &&
            gc.tril_t[1 * 32 + 0] == 0,
        "gdn tril_t upper transpose mask");
  CHECK(gc.eye[0 * 32 + 0] == one && gc.eye[31 * 32 + 31] == one && gc.eye[0 * 32 + 1] == 0,
        "gdn eye identity");
}

void test_engine_lifecycle_and_features(const ModelDims& dims, const char* embed_mode, const char* tag) {
  std::string tmpl = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : ".")
                     + "/q38_test_XXXXXX";
  char* dir = mkdtemp(tmpl.data());
  CHECK(dir != nullptr, "mkdtemp");
  if (!dir) return;
  const std::string bmodel_path = write_temp_embed_w8(dir, 128, dims.hidden);

  fake_bm::reset();
  fake_bm::poison_alloc_u16 = 0x7FC0u;  // Simulate uninitialized recycled ION pages (BF16 NaN!)
  FakeNetHolder holder;
  const std::vector<int> windows = {256, 512, 1024, 2304};
  populate_qwen35_fused4_nets(holder, dims, windows, /*with_vit=*/true);

  for (const auto* net : {"qwen38_mtp_pre", "qwen38_mtp_post", "qwen38_verify_rec"}) {
    holder.add(net, {{1}}, {BM_BFLOAT16}, {{1}}, {BM_BFLOAT16});
  }
  int draft_calls = 0;
  int verify_calls = 0, rec_row = 0;
  bool gate_values = true;
  bool rec_aligned = true, mask_aligned = true;
  bool reject = false;
  bool drafting = false;
  const bool batch = std::string(embed_mode) == "mmap";
  if (batch) {
    holder.add("qwen38_cb_fa", {}, {}, {}, {});
    for (int b : {2, 4}) {
      auto suffix = "_b" + std::to_string(b);
      holder.add("qwen38_cb_lm" + suffix, {{1, b, dims.hidden}}, {BM_BFLOAT16},
                 {{b, 32}, {b, 32}, {b, 32}, {b, 32}, {b, 4}, {b, 4}},
                 {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32, BM_INT32});
      for (int stage = 0; stage <= 8; ++stage)
        holder.add("qwen38_cb_" + std::to_string(stage) + suffix, {}, {}, {}, {});
    }
  }
  int fa_calls = 0;
  // Mock lm_head returning deterministic winning token from 4-way split argmax
  int expected_winner = 17;
  int vit_launches = 0;
  int fa_causal_launches = 0;
  int fa_mask_launches = 0;
  int gdn_launches = 0, max_pf_pending = 0;
  bool rec_seen_clean = true;
  bool conv_seen_clean = true;
  bool kv_tail_seen_clean = true;

  fake_bm::on_launch = [&](const char* name, const bm_tensor_t* ins, int in_num,
                           bm_tensor_t* outs, int out_num) {
    std::string net(name);
    if (net.find("qwen35_pf_L") == 0 && in_num && ins[0].shape.dims[1] >= 256)
      max_pf_pending = std::max(max_pf_pending, fake_bm::pending);
    if (net == "qwen38_cb_fa") {
      ++fa_calls;
    } else if (net == "qwen38_cb_0_b4") {
      for (int i = 0; i < 4; ++i)
        for (int j = 0; j < i; ++j)
          CHECK(ins[4 + i*4].device_mem.u.device.device_addr !=
                ins[4 + j*4].device_mem.u.device.device_addr, "disjoint recurrent rows");
    } else if (net.find("qwen38_cb_lm_b") == 0) {
      auto vals = static_cast<float*>(fake_bm::host_ptr(outs[4].device_mem.u.device.device_addr));
      auto idx = static_cast<int32_t*>(fake_bm::host_ptr(outs[5].device_mem.u.device.device_addr));
      for (int i = 0; i < ins[0].shape.dims[1] * 4; ++i) {
        vals[i] = (i % 4 == i / 4) ? 3 : 0;
        idx[i] = i / 4;
      }
    } else if (net == "qwen35_shift_head") {
      // Check initial rec & conv are NOT 0x7FC0 NaN
      if (void* p = fake_bm::host_ptr(ins[1].device_mem.u.device.device_addr)) {
        const auto* u = static_cast<const uint16_t*>(p);
        if (u[0] == 0x7FC0u) conv_seen_clean = false;
      }
      if (void* p = fake_bm::host_ptr(ins[2].device_mem.u.device.device_addr)) {
        const auto* u = static_cast<const uint16_t*>(p);
        if (u[0] == 0x7FC0u) rec_seen_clean = false;
      }
    } else if (net == "qwen35_shift_stage_0") {
      // Check KV buffer tail slot (last slot in current window) is zeroed, not 0x7FC0 NaN
      const int win = ins[2].shape.dims[1];
      const size_t stride = static_cast<size_t>(dims.kv_heads) * dims.head_dim;
      if (void* p = fake_bm::host_ptr(ins[2].device_mem.u.device.device_addr)) {
        const auto* u = static_cast<const uint16_t*>(p);
        if (u[(win - 1) * stride] == 0x7FC0u) kv_tail_seen_clean = false;
      }
    } else if (net.find("qwen35_pf_L") == 0 && out_num == 7 && outs[3].device_mem.size == 4 * 96) {
      rec_row = 0;
      for (int i : {3, 4}) {
        auto* data = static_cast<unsigned char*>(fake_bm::host_ptr(bm_mem_get_device_addr(outs[i].device_mem)));
        for (int r = 0; r < 4; ++r) std::memset(data + 96 * r, 10 * i + r, 96);
      }
    } else if (net == "qwen38_verify_rec") {
      ++verify_calls;
      for (int i : {3, 4}) {
        if (bm_mem_get_device_addr(ins[i].device_mem) % 4096 || ins[i].device_mem.size != 96)
          rec_aligned = false;
        auto* data = static_cast<unsigned char*>(fake_bm::host_ptr(bm_mem_get_device_addr(ins[i].device_mem)));
        if (!data || data[0] != 10 * i + rec_row || data[95] != 10 * i + rec_row) gate_values = false;
      }
      ++rec_row;
    } else if (net == "qwen38_mtp_post") {
      drafting = true;
      ++draft_calls;
    } else if (net == "qwen35_lm_head" && out_num == 6) {
      // outs[4] = [1, 4] F32 max vals (real tpu-mlir ArgOp output), outs[5] = [1, 4] INT32 local argmax indices
      const float vals[4] = {1.0f, 2.0f, 9.5f, 3.0f};
      const int32_t idxs[4] = {1, 2, expected_winner + (reject && drafting), 4};
      drafting = false;
      if (void* p = fake_bm::host_ptr(outs[4].device_mem.u.device.device_addr)) {
        std::memcpy(p, vals, sizeof(vals));
      }
      if (void* p = fake_bm::host_ptr(outs[5].device_mem.u.device.device_addr)) {
        std::memcpy(p, idxs, sizeof(idxs));
      }
    } else if (net == "qwen35_pf_fa_causal") {
      ++fa_causal_launches;
    } else if (net == "qwen35_pf_fa") {
      ++fa_mask_launches;
      if (ins[0].shape.dims[1] == 1 && bm_mem_get_device_addr(ins[3].device_mem) % 4096)
        mask_aligned = false;
    } else if (net == "qwen35_pf_gdn") {
      ++gdn_launches;
    } else if (net == "vit") {
      ++vit_launches;
      // Write known BF16 marker into vit output
      if (void* p = fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr)) {
        auto* u = static_cast<uint16_t*>(p);
        int rows = outs[0].shape.dims[0];
        for (int i = 0; i < rows * dims.hidden; ++i) u[i] = f32_to_bf16(0.25f);
      }
    }
    (void)in_num;
  };

  setenv("CV_Q38F_EMBED_MEM", embed_mode, 1);
  // Note: synthetic embed_w8.bin has vocab=128; real lm_head vocab is 248320, so override dims.vocab=128
  if (std::string(embed_mode) == "mmap") {
    for (auto* net : fake_bm::nets) {
      if (net->name != "qwen35_lm_head") continue;
      net->info.output_num = 4;
      auto bad = cv_q38f_open(bmodel_path.c_str(), 0, 127, 2304);
      CHECK(!bad, "missing dense ArgMax outputs rejected before binding");
      if (bad) cv_q38f_close(bad);
      net->info.output_num = 6;
    }
    check_bf16_open(dir, 128, dims.hidden, [&] { return cv_q38f_open(bmodel_path.c_str(), 0, 127, 2304); }, cv_q38f_close);
  }
  void* h = cv_q38f_open(bmodel_path.c_str(), 0, 127, 2304);
  const std::string open_msg = std::string("cv_q38f_open ") + tag + " (" + embed_mode + ")";
  CHECK(h != nullptr, open_msg.c_str());
  if (!h) {
    std::fprintf(stderr, "  err: %s\n", cv_q38f_last_error());
    return;
  }

  CHECK(cv_q38f_net_count(h) == (batch ? 102 : 81), "network inventory");
  CHECK(cv_q38f_hidden_size(h) == dims.hidden, "hidden_size auto-detected");
  CHECK(cv_q38f_vocab_size(h) == 128, "vocab_size from embed_w8.bin");
  CHECK(cv_q38f_has_vision(h) == 1, "has_vision == 1");
  CHECK(cv_q38f_vit_max_patches(h) == dims.vit_max_patches, "vit_max_patches");
  CHECK(cv_q38f_kv_bytes_per_token(h) == static_cast<size_t>(8 * 2 * dims.kv_heads * dims.head_dim * 2),
        "kv_bytes_per_token exact");
  CHECK(cv_q38f_linear_state_bytes(h) > 20 * 1024 * 1024, "linear_state_bytes ~25 MiB");

  // 1. Cold batched prefill L=16 -> must use qwen35_pf_fa_causal (0 mask bandwidth!)
  std::vector<int32_t> p16(16);
  for (int i = 0; i < 16; ++i) p16[i] = i + 1;
  int next_tok = -1;
  CHECK(cv_q38f_append(h, p16.data(), 16, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr),
        "cold prefill L=16");
  CHECK(!cv_q38f_append(h, p16.data(), INT32_MAX, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr),
        "reject overflowing context length before reading tokens");
  CHECK(!cv_q38f_append(h, p16.data(), 1, nullptr, 1, nullptr, nullptr, nullptr, &next_tok, nullptr),
        "reject null image spans");
  {
    int32_t off = 1, count = INT32_MAX;
    uint16_t row = 0;
    CHECK(!cv_q38f_append(h, p16.data(), 1, nullptr, 1, &off, &count, &row, &next_tok, nullptr),
          "reject overflowing image span");
  }
  const int quarter = (128 + 3) / 4;
  CHECK(next_tok == 2 * quarter + expected_winner, "4-way split argmax exact winner");
  CHECK(cv_q38f_length(h) == 16, "length == 16 after prefill");
  CHECK(fa_causal_launches == 8 && fa_mask_launches == 0, "cold L=16 uses zero-mask pf_fa_causal");
  CHECK(gdn_launches == 24, "cold L=16 runs 24 pf_gdn layers");

  // 2. Fast L=1 decode step (verify NaN poison was cleared on rec/conv/KV!)
  int32_t tok1 = 5;
  int next2 = -1;
  CHECK(cv_q38f_append(h, &tok1, 1, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr),
        "fast L=1 decode");
  CHECK(cv_q38f_length(h) == 17, "length == 17 after decode");
  CHECK(rec_seen_clean && conv_seen_clean && kv_tail_seen_clean,
        "0x7FC0 ION NaN poison completely zeroed on rec/conv/KV");

  // 3. Snapshot save & restore (Host-RAM prefix cache)
  const size_t snap_sz = cv_q38f_snapshot_size(h);
  CHECK(snap_sz > 0, "snapshot_size > 0");
  std::vector<uint8_t> snap(snap_sz);
  size_t written = 0;
  CHECK(cv_q38f_snapshot_save(h, snap.data(), snap.size(), &written) && written == snap_sz,
        "snapshot_save exact size");
  // Advance 4 more tokens (warm prefill L=4 -> uses pf_fa explicit mask because kv_len=17)
  int32_t warm4[4] = {10, 11, 12, 13};
  CHECK(cv_q38f_append(h, warm4, 4, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr),
        "warm prefill L=4");
  CHECK(cv_q38f_length(h) == 21, "length == 21");
  CHECK(fa_mask_launches == 8, "warm L=4 uses explicit-mask pf_fa");
  // Restore back to 17
  CHECK(cv_q38f_snapshot_restore(h, snap.data(), snap.size()), "snapshot_restore");
  CHECK(cv_q38f_length(h) == 17, "length restored to 17");
  CHECK(!cv_q38f_snapshot_restore(h, snap.data(), 16), "truncated snapshot rejected");

  // 4. O10 multi-slot isolation + lazy KV growth across 256 -> 512 boundary
  int slot1 = cv_q38f_session_create(h);
  CHECK(slot1 > 0, "O10 session_create");
  CHECK(cv_q38f_session_select(h, slot1), "select slot1");
  CHECK(cv_q38f_length(h) == 0, "new slot1 starts at len 0");
  std::vector<int32_t> p260(260, 7);  // DP: 256 + 4, crosses 256 -> 512 KV window!
  auto kv_pairs = [&]() {
    return std::count_if(fake_bm::active_allocs.begin(), fake_bm::active_allocs.end(),
                         [&](const auto& item) {
                           return item.second == 512u * dims.kv_heads * dims.head_dim * 2;
                         });
  };
  const auto before = kv_pairs();
  fake_bm::fail_memset_after = 2;
  CHECK(!cv_q38f_append(h, p260.data(), 260, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr),
        "KV growth can fail after the first layer");
  CHECK(cv_q38f_length(h) == 0 && kv_pairs() == before + 2,
        "per-layer growth preserves one completed pair and never advances the cursor");
  CHECK(cv_q38f_append(h, p260.data(), 260, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr),
        "slot1 prefill 260 crosses 256->512 KV window");
  CHECK(max_pf_pending > 0 && max_pf_pending <= 6, "bound long prefill queue to one layer");
  CHECK(cv_q38f_length(h) == 260, "slot1 len == 260");
  CHECK(cv_q38f_session_select(h, 0), "switch back to slot0");
  CHECK(cv_q38f_length(h) == 17, "slot0 unaffected (still len 17)");

  // 5. Dynamic 4-core BF16 ViT + multimodal pos3 append + decode
  {
    int slot_v = cv_q38f_session_create(h);
    CHECK(slot_v > 0 && cv_q38f_session_select(h, slot_v), "create/select vision slot");
    const int patches = 16;  // -> 4 merged image tokens
    std::vector<float> px(patches * 1536, 0.5f);
    std::vector<int32_t> pid(patches * 2, 0);
    std::vector<int32_t> pidx(patches * 4, 0);
    std::vector<float> pw(patches * 4, 0.25f);
    std::vector<uint16_t> vit_out((patches / 4) * dims.hidden, 0);
    CHECK(cv_q38f_vit(h, patches, px.data(), pid.data(), pidx.data(), pw.data(), vit_out.data()),
          "cv_q38f_vit dynamic launch");
    CHECK(vit_launches == 1 && vit_out[0] == f32_to_bf16(0.25f), "vit output received");

    // 7-token multimodal prompt: [tok0, img0, img1, img2, img3, tok5, tok6]
    // 3D M-RoPE [3, 7] where image tokens share T=1, H=1..2, W=1..2 -> max pos = 4 (not 6!)
    int32_t vtoks[7] = {1, 2, 2, 2, 2, 3, 4};
    int32_t pos3[21] = {
        0, 1, 1, 1, 1, 3, 4,  // T
        0, 1, 1, 2, 2, 3, 4,  // H
        0, 1, 2, 1, 2, 3, 4,  // W
    };
    int32_t img_off[1] = {1};
    int32_t img_cnt[1] = {4};
    CHECK(cv_q38f_append(h, vtoks, 7, pos3, 1, img_off, img_cnt, vit_out.data(), &next2, nullptr),
          "multimodal append with pos3 + vit embeds");
    CHECK(cv_q38f_length(h) == 7, "vision slot len == 7");
    // Follow-up text decode step (must run cleanly using next_rope_pos = 5)
    CHECK(cv_q38f_append(h, &tok1, 1, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr),
          "multimodal follow-up decode step");
    CHECK(cv_q38f_length(h) == 8, "vision slot len == 8");
    CHECK(cv_q38f_session_destroy(h, slot_v), "destroy vision slot");
  }

  int ids[] = {slot1, 0, cv_q38f_session_create(h), cv_q38f_session_create(h)};
  int lens[] = {260, 17, 0, 0};
  int32_t tokens[] = {1, 2, 3, 4};
  int dup[] = {0, 0}, result[4]{};
  CHECK(!cv_q38f_step_batch(h, dup, tokens, 2, result, nullptr), "reject duplicate slots");
  CHECK(!cv_q38f_step_batch(h, ids, tokens, 5, result, nullptr), "reject oversize batch");
  for (int n : {1, 2, 3, 4}) {
    std::vector<float> logits(n * dims.vocab);
    fa_calls = 0;
    CHECK(cv_q38f_step_batch(h, ids, tokens, n, result, logits.data()), "batch decode");
    CHECK(fa_calls == (batch && n > 1 ? n * 8 : 0), "no FA for inactive rows");
    for (int i = 0; i < 4; ++i) {
      if (i < n) {
        ++lens[i];
        if (batch && n > 1) CHECK(result[i] == i * 33, "row-specific argmax");
      }
      CHECK(cv_q38f_session_select(h, ids[i]) && cv_q38f_length(h) == lens[i], "slot isolation");
    }
  }
  for (int i : {2, 3}) CHECK(cv_q38f_session_destroy(h, ids[i]), "release extra slot");
  CHECK(cv_q38f_session_destroy(h, slot1), "destroy slot1");
  CHECK(cv_q38f_reset(h), "reset slot0");
  fake_bm::defer_device_writes = true;
  int predictions[4] = {};
  int token = 2;
  CHECK(cv_q38f_append(h, &token, 1, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr), "seed");
  CHECK(cv_q38f_speculate(h, next2, 3, predictions) < 0, "missing MTP normalization");
  CHECK(cv_q38f_length(h) == 1, "missing weights do not consume seed");
  {
    std::vector<float> gain(5120, 1.f);
    std::ofstream norm(std::string(dir) + "/mtp_norm.bin", std::ios::binary);
    norm.write(reinterpret_cast<const char*>(gain.data()), gain.size() * sizeof(float));
  }
  CHECK(cv_q38f_speculate(h, next2, 3, predictions) == 4, "all three correct");
  CHECK(cv_q38f_length(h) == 5 && predictions[3] == 81, "commit four rows");
  reject = true;
  CHECK(cv_q38f_speculate(h, 81, 2, predictions) == 1, "first draft rejected");
  CHECK(cv_q38f_length(h) == 6 && predictions[0] == 81, "roll back extra rows");
  // Eight mock stages each need to retire their six convolution copies
  // before swapping a source into the next stage's destination.
  CHECK(std::count(fake_bm::sync_points.begin(), fake_bm::sync_points.end(),
                   fake_bm::launches.size()) >= 1 + 8 + 2 + 1,
        "rejected draft retires each convolution splice before rotating buffers");
  CHECK(verify_calls == 24 * (4 + 3) && rec_aligned, "all 96-byte gate rows use aligned TPU inputs");
  CHECK(mask_aligned, "single-row FA masks always start on separate aligned pages");
  CHECK(gate_values, "aligned GDN gate rows keep the original values");
  CHECK(draft_calls == 5, "MTP requested for each draft");
  CHECK(cv_q38f_speculate(h, 81, 4, predictions) < 0 && cv_q38f_length(h) == 6, "invalid K");
  if (batch) {
    const int extra = cv_q38f_session_create(h);
    const int pair[] = {extra, 0};
    CHECK(cv_q38f_step_batch(h, pair, tokens, 2, result, nullptr), "MTP to batch");
    CHECK(fake_bm::pending_writes.empty(), "release scratch only after committing both hidden rows");
    CHECK(cv_q38f_session_select(h, 0) && cv_q38f_length(h) == 7, "verified slot advanced once");
    CHECK(cv_q38f_speculate(h, result[1], 2, predictions) == 1 && draft_calls == 7,
          "immediately resume MTP after batch");
    CHECK(cv_q38f_session_destroy(h, extra), "discard other slot");
  }
  CHECK(cv_q38f_reset(h), "recycle after a rejection");
  CHECK(cv_q38f_length(h) == 0, "slot0 len == 0 after reset");

  const int calls_before_padding = gdn_launches;
  CHECK(cv_q38f_append(h, p16.data(), 15, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr),
        "cold upward padding");
  CHECK(gdn_launches == calls_before_padding + 24 && cv_q38f_length(h) == 15,
        "padded cold prefix consumes only real rows in one pass");
  CHECK(cv_q38f_append(h, p16.data(), 3, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr)
            && cv_q38f_length(h) == 18, "continuation is never padded");

  CHECK(fake_bm::deferred_writes > 0 && !fake_bm::stale_device_reads,
        "D2D checkpoints and padded KV rows are visible before reuse");
  fake_bm::defer_device_writes = false;

  // 6. Test bmrt_destroy throw safety + zero ION leak / alignment / unmap errors
  fake_bm::bmrt_destroy_throws = true;
  cv_q38f_close(h);
  CHECK(fake_bm::free_while_mapped_errors == 0, "0 free-while-mapped errors");
  CHECK(fake_bm::unaligned_mmap_errors == 0, "0 unaligned mmap errors");
  CHECK(fake_bm::active_mmaps.empty(), "0 leaked ION mmaps after close");
  CHECK(fake_bm::active_allocs.empty(), "0 leaked ION allocs after close");

  std::remove((std::string(dir) + "/embed_w8.bin").c_str());
  std::remove((std::string(dir) + "/model.bmodel").c_str());
  std::remove((std::string(dir) + "/mtp_norm.bin").c_str());
  rmdir(dir);
  unsetenv("CV_Q38F_EMBED_MEM");
}

void test_adaptive_mtp_gating() {
  ModelDims d;
  d.hidden = 5120;
  d.kv_heads = 4;
  d.q_heads = 24;
  d.lin_nh = 48;
  d.conv_dim = 10240;
  d.vocab = 128;

  std::string tmpl = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : ".") + "/q38f_mtp_gate_XXXXXX";
  char* dir = mkdtemp(tmpl.data());
  CHECK(dir != nullptr, "mkdtemp adaptive mtp");
  if (!dir) return;
  const std::string bmodel_path = write_temp_embed_w8(dir, d.vocab, d.hidden);
  const std::string norm_path = std::string(dir) + "/mtp_norm.bin";
  {
    std::vector<float> gain(5120, 1.f);
    std::ofstream norm(norm_path, std::ios::binary);
    norm.write(reinterpret_cast<const char*>(gain.data()), gain.size() * sizeof(float));
  }

  auto run_scenario = [&](const char* max_pos_env, const char* adaptive_env,
                          const char* min_acc_env, const char* win_env,
                          const char* cool_env, auto&& fn) {
    fake_bm::reset();
    FakeNetHolder holder;
    const std::vector<int> windows = {64, 256, 4352, 8448};
    populate_qwen35_fused4_nets(holder, d, windows, /*with_vit=*/false);
    for (const auto* net : {"qwen38_mtp_pre", "qwen38_mtp_post", "qwen38_verify_rec"}) {
      holder.add(net, {{1}}, {BM_BFLOAT16}, {{1}}, {BM_BFLOAT16});
    }

    if (max_pos_env) setenv("CV_Q38F_MTP_MAX_POS", max_pos_env, 1); else unsetenv("CV_Q38F_MTP_MAX_POS");
    if (adaptive_env) setenv("CV_Q38F_MTP_ADAPTIVE", adaptive_env, 1); else unsetenv("CV_Q38F_MTP_ADAPTIVE");
    if (min_acc_env) setenv("CV_Q38F_MTP_MIN_ACCEPT", min_acc_env, 1); else unsetenv("CV_Q38F_MTP_MIN_ACCEPT");
    if (win_env) setenv("CV_Q38F_MTP_WINDOW", win_env, 1); else unsetenv("CV_Q38F_MTP_WINDOW");
    if (cool_env) setenv("CV_Q38F_MTP_COOLDOWN", cool_env, 1); else unsetenv("CV_Q38F_MTP_COOLDOWN");
    setenv("CV_Q38F_EMBED_MEM", "mmap", 1);

    int draft_calls = 0;
    int decode_head_calls = 0;
    bool reject = false;
    bool drafting = false;
    fake_bm::on_launch = [&](const char* name, const bm_tensor_t*, int,
                             bm_tensor_t* outs, int out_num) {
      std::string net(name);
      if (net == "qwen38_mtp_post") {
        ++draft_calls;
        drafting = true;
      } else if (net == "qwen35_shift_head") {
        ++decode_head_calls;
        drafting = false;
      } else if (net == "qwen35_lm_head" && out_num >= 6) {
        const int tok = (reject && !drafting) ? 77 : 81;
        drafting = false;
        if (auto* v = static_cast<float*>(fake_bm::host_ptr(outs[4].device_mem.u.device.device_addr))) {
          v[0] = 1.f; v[1] = 2.f; v[2] = 9.f; v[3] = 3.f;
        }
        if (auto* ix = static_cast<int32_t*>(fake_bm::host_ptr(outs[5].device_mem.u.device.device_addr))) {
          ix[0] = 1; ix[1] = 2; ix[2] = tok - 64; ix[3] = 4;
        }
      }
    };

    void* h = cv_q38f_open(bmodel_path.c_str(), 0, 127, 8448);
    CHECK(h != nullptr, "open q38f for adaptive mtp scenario");
    if (h) {
      fn(h, draft_calls, decode_head_calls, reject);
      cv_q38f_close(h);
      CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(),
            "0 leaked ION allocs after adaptive mtp scenario");
    }
    unsetenv("CV_Q38F_MTP_MAX_POS");
    unsetenv("CV_Q38F_MTP_ADAPTIVE");
    unsetenv("CV_Q38F_MTP_MIN_ACCEPT");
    unsetenv("CV_Q38F_MTP_WINDOW");
    unsetenv("CV_Q38F_MTP_COOLDOWN");
    unsetenv("CV_Q38F_EMBED_MEM");
  };

  // 1) Context-length cutoff (CV_Q38F_MTP_MAX_POS=10):
  //    pos < 10 uses MTP; once pos >= 10 falls back to decode_one_fast (draft_calls stops growing).
  run_scenario("10", "0", nullptr, nullptr, nullptr,
               [&](void* h, int& draft_calls, int& decode_head_calls, bool& reject) {
    reject = false;
    int32_t p8[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    int next_tok = -1, preds[4]{};
    CHECK(cv_q38f_append(h, p8, 8, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr),
          "prefill 8 for max_pos test");
    // pos=8 < 10 -> runs MTP (k=2 -> commits 3 rows -> pos=11)
    const int d0 = draft_calls;
    const int n1 = cv_q38f_speculate(h, next_tok, 2, preds);
    CHECK(n1 == 3 && draft_calls == d0 + 2 && cv_q38f_length(h) == 11,
          "pos=8 < max_pos=10 runs MTP");
    // pos=11 >= 10 -> falls back to decode_one_fast (0 drafts, +1 shift_head, returns 1)
    const int d1 = draft_calls;
    const int dh1 = decode_head_calls;
    const int n2 = cv_q38f_speculate(h, preds[n1 - 1], 2, preds);
    CHECK(n2 == 1 && draft_calls == d1 && decode_head_calls == dh1 + 1 &&
          cv_q38f_length(h) == 12 && preds[0] == 81,
          "pos=11 >= max_pos=10 falls back to decode_one_fast");
  });

  // 2) CV_Q38F_MTP_MAX_POS=0 disables MTP from pos=0.
  run_scenario("0", "1", nullptr, nullptr, nullptr,
               [&](void* h, int& draft_calls, int& decode_head_calls, bool& reject) {
    reject = false;
    int32_t tok = 5;
    int next_tok = -1, preds[4]{};
    CHECK(cv_q38f_append(h, &tok, 1, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr),
          "seed max_pos=0");
    const int dh0 = decode_head_calls;
    CHECK(cv_q38f_speculate(h, next_tok, 2, preds) == 1 && draft_calls == 0 &&
          decode_head_calls == dh0 + 1,
          "CV_Q38F_MTP_MAX_POS=0 forces decode_one_fast immediately");
  });

  // 3) Sliding-window acceptance-rate gate + cooldown + re-probe + per-slot isolation.
  run_scenario("4096", "1", "0.35", "4", "3",
               [&](void* h, int& draft_calls, int& decode_head_calls, bool& reject) {
    reject = true;  // 0% draft acceptance (draft=81, target=77)
    int32_t tok = 3;
    int next_tok = -1, preds[4]{};
    CHECK(cv_q38f_append(h, &tok, 1, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr),
          "seed slot0 for adaptive acceptance gate");
    // 4 probe steps populate sliding window W=4 with 0% acceptance -> triggers cooldown=3.
    for (int i = 0; i < 4; ++i) {
      const int d_before = draft_calls;
      const int n = cv_q38f_speculate(h, next_tok, 2, preds);
      CHECK(n == 1 && draft_calls == d_before + 2 && preds[0] == 77,
            "window warmup step runs MTP");
      next_tok = preds[0];
    }
    // Next 3 steps MUST be in cooldown (decode_one_fast, zero drafts!).
    const int d_cool = draft_calls;
    const int dh_cool = decode_head_calls;
    for (int i = 0; i < 3; ++i) {
      const int n = cv_q38f_speculate(h, next_tok, 2, preds);
      CHECK(n == 1 && draft_calls == d_cool && preds[0] == 77,
            "cooldown step bypasses MTP and runs decode_one_fast");
      next_tok = preds[0];
    }
    CHECK(decode_head_calls == dh_cool + 3, "3 cooldown steps ran shift_head");

    // Multi-slot isolation: create slot1 while slot0 was cooling; slot1 starts fresh in MTP!
    const int slot1 = cv_q38f_session_create(h);
    CHECK(slot1 > 0 && cv_q38f_session_select(h, slot1), "create & select slot1");
    int next1 = -1;
    CHECK(cv_q38f_append(h, &tok, 1, nullptr, 0, nullptr, nullptr, nullptr, &next1, nullptr),
          "seed slot1");
    reject = false;  // 100% acceptance on slot1
    const int d_s1 = draft_calls;
    CHECK(cv_q38f_speculate(h, next1, 2, preds) == 3 && draft_calls == d_s1 + 2,
          "slot1 runs MTP independently of slot0 cooldown");
    CHECK(cv_q38f_session_destroy(h, slot1) && cv_q38f_session_select(h, 0), "back to slot0");

    // Step after cooldown expired MUST re-probe MTP and stay in MTP when acceptance recovers!
    const int d_reprobe = draft_calls;
    CHECK(cv_q38f_speculate(h, next_tok, 2, preds) == 3 && draft_calls == d_reprobe + 2,
          "slot0 re-probes MTP after cooldown and recovers on high acceptance");
  });

  std::remove((std::string(dir) + "/embed_w8.bin").c_str());
  std::remove((std::string(dir) + "/model.bmodel").c_str());
  std::remove(norm_path.c_str());
  rmdir(dir);
}

void test_vit_silent_timeout_latches_fault() {
  char tmpl[] = "/tmp/q38_vitfault_XXXXXX";
  char* dir = mkdtemp(tmpl);
  CHECK(dir != nullptr, "mkdtemp q38 vitfault");
  if (!dir) return;
  ModelDims d;
  d.hidden = 5120;
  d.kv_heads = 4;
  d.q_heads = 24;
  d.lin_nh = 48;
  d.conv_dim = 10240;
  d.vocab = 128;
  const std::string bmodel_path = write_temp_embed_w8(dir, d.vocab, d.hidden);
  setenv("CV_Q38F_EMBED_MEM", "mmap", 1);
  fake_bm::reset();
  FakeNetHolder holder;
  populate_qwen35_fused4_nets(holder, d, {256, 512}, /*with_vit=*/true);
  int launches = 0;
  fake_bm::on_launch = [&](const std::string& net, const bm_tensor_t*, int, bm_tensor_t* outs, int out_num) {
    ++launches;
    if (net == "vit" && out_num > 0) {
      // Undo fake_bm's default 4-byte output stamp so outs[0] models an untouched sentinel
      // from Bmruntime::launch_ir() silently swallowing -ETIMEDOUT.
      if (void* p = fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr)) {
        std::fill_n(static_cast<uint16_t*>(p), 32, uint16_t(0x7FC1u));
      }
    }
  };
  void* h = cv_q38f_open(bmodel_path.c_str(), 0, 127, 512);
  CHECK(h != nullptr, "q38 vitfault open");
  if (h) {
    const int np = 16;
    std::vector<float> px(size_t(np) * 1536, 0.1f);
    std::vector<int32_t> pid(size_t(np) * 2, 0);
    std::vector<int32_t> pidx(size_t(np) * 4, 0);
    std::vector<float> pw(size_t(np) * 4, 0.25f);
    std::vector<uint16_t> vout(size_t(np / 4) * size_t(d.hidden), 0);
    CHECK(!cv_q38f_vit(h, np, px.data(), pid.data(), pidx.data(), pw.data(), vout.data()),
          "q38 vit fails on untouched sentinel");
    const int after_vit = launches;
    int32_t tok = 5;
    int next_tok = -1;
    CHECK(!cv_q38f_append(h, &tok, 1, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr),
          "q38 follow-on append blocked after vit fault");
    CHECK(launches == after_vit, "q38 0 follow-on TPU launches after vit fault");
    cv_q38f_close(h);
  }
  unsetenv("CV_Q38F_EMBED_MEM");
  std::remove((std::string(dir) + "/embed_w8.bin").c_str());
  std::remove((std::string(dir) + "/model.bmodel").c_str());
  rmdir(dir);
}

void test_static_multi_bucket_vit() {
  char tmpl[] = "/tmp/q38_staticvit_XXXXXX";
  char* dir = mkdtemp(tmpl);
  CHECK(dir != nullptr, "mkdtemp q38 staticvit");
  if (!dir) return;
  ModelDims d;
  d.hidden = 5120;
  d.kv_heads = 4;
  d.q_heads = 24;
  d.lin_nh = 48;
  d.conv_dim = 10240;
  d.vocab = 128;
  const std::string bmodel_path = write_temp_embed_w8(dir, d.vocab, d.hidden);
  setenv("CV_Q38F_EMBED_MEM", "mmap", 1);

  fake_bm::reset();
  fake_bm::poison_alloc_u16 = 0x7FC0u;  // Simulate recycled 0x7FC0 NaN ION pages
  FakeNetHolder holder;
  populate_qwen35_fused4_nets(holder, d, {256, 512}, /*with_vit=*/false);
  {
    const std::vector<int> desc_buckets = {2304, 1536, 1024, 768, 576, 256};
    std::vector<std::vector<std::vector<int>>> vins, vouts;
    for (int N : desc_buckets) {
      vins.push_back({{N, 16}, {N, 2}, {N, 4}, {N, 4, 1}, {1, 1, 1, N}});
      vouts.push_back({{N / 4, d.hidden}});
    }
    holder.add_multi("vit", vins,
                     {BM_BFLOAT16, BM_INT32, BM_INT32, BM_BFLOAT16, BM_BFLOAT16},
                     vouts, {BM_BFLOAT16}, /*is_dynamic=*/false);
  }

  int expected_bucket = 0;
  int expected_valid = 0;
  int static_vit_launches = 0;
  bool launch_checks_ok = true;
  bool force_untouched_sentinel = false;
  const uint16_t neg_bf16 = cv84x6_vit::f32_to_bf16_rne(-10000.0f);

  fake_bm::on_launch = [&](const std::string& net, const bm_tensor_t* ins, int in_num,
                           bm_tensor_t* outs, int out_num) {
    if (net != "vit") return;
    ++static_vit_launches;
    if (in_num != 5 || out_num != 1) {
      launch_checks_ok = false;
      return;
    }
    const int N = ins[0].shape.dims[0];
    if (N != expected_bucket || ins[4].shape.num_dims != 4 || ins[4].shape.dims[3] != N ||
        outs[0].shape.dims[0] != N / 4 || outs[0].shape.dims[1] != d.hidden) {
      launch_checks_ok = false;
      return;
    }
    const auto* px = static_cast<const uint16_t*>(fake_bm::host_ptr(ins[0].device_mem.u.device.device_addr));
    const auto* pid = static_cast<const int32_t*>(fake_bm::host_ptr(ins[1].device_mem.u.device.device_addr));
    const auto* pidx = static_cast<const int32_t*>(fake_bm::host_ptr(ins[2].device_mem.u.device.device_addr));
    const auto* pw = static_cast<const uint16_t*>(fake_bm::host_ptr(ins[3].device_mem.u.device.device_addr));
    const auto* mk = static_cast<const uint16_t*>(fake_bm::host_ptr(ins[4].device_mem.u.device.device_addr));
    if (!px || !pid || !pidx || !pw || !mk) {
      launch_checks_ok = false;
      return;
    }
    for (int i = 0; i < N; ++i) {
      const uint16_t want_mk = (i < expected_valid) ? 0u : neg_bf16;
      if (mk[i] != want_mk) launch_checks_ok = false;
      if (i >= expected_valid) {
        if (px[size_t(i) * 16u] != 0u || pid[size_t(i) * 2u] != 0 ||
            pidx[size_t(i) * 4u] != 0 || pw[size_t(i) * 4u] != 0u) {
          launch_checks_ok = false;
        }
      }
    }
    auto* dst = static_cast<uint16_t*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
    if (dst) {
      if (force_untouched_sentinel) {
        std::fill_n(dst, 32, uint16_t(0x7FC1u));
        return;
      }
      const int valid_m = expected_valid / 4;
      for (int r = 0; r < N / 4; ++r) {
        const uint16_t val = (r < valid_m) ? f32_to_bf16(float((r % 32) + 1)) : 0x7FC0u;
        for (int c = 0; c < d.hidden; ++c) dst[size_t(r) * size_t(d.hidden) + size_t(c)] = val;
      }
    }
  };

  void* h = cv_q38f_open(bmodel_path.c_str(), 0, 127, 512);
  CHECK(h != nullptr, "q38 static-vit engine loaded");
  if (h) {
    CHECK(cv_q38f_has_vision(h) == 1 && cv_q38f_vit_max_patches(h) == 2304,
          "q38 static vit detected with max_patches=2304");
    const std::pair<int, int> cases[] = {
        {2304, 2304}, {2160, 2304}, {1296, 1536}, {768, 768}, {576, 576}, {196, 256},
    };
    for (const auto& tc : cases) {
      expected_valid = tc.first;
      expected_bucket = tc.second;
      std::vector<float> px(size_t(tc.first) * 16u, 0.5f);
      std::vector<int32_t> pid(size_t(tc.first) * 2u, 3);
      std::vector<int32_t> pidx(size_t(tc.first) * 4u, 5);
      std::vector<float> pw(size_t(tc.first) * 4u, 0.25f);
      std::vector<uint16_t> out(size_t(tc.first / 4) * size_t(d.hidden), 0u);
      CHECK(cv_q38f_vit(h, tc.first, px.data(), pid.data(), pidx.data(), pw.data(), out.data()),
            ("q38 static vit launch np=" + std::to_string(tc.first)).c_str());
      const int valid_m = tc.first / 4;
      CHECK(out[0] == f32_to_bf16(1.0f) &&
                out[size_t(valid_m - 1) * size_t(d.hidden)] ==
                    f32_to_bf16(float(((valid_m - 1) % 32) + 1)),
            ("q38 static vit output cropped accurately np=" + std::to_string(tc.first)).c_str());
    }
    CHECK(static_vit_launches == 6 && launch_checks_ok,
          "q38 all 6 static multi-bucket launches verified clean with zero pad contamination");

    // Verify untouched sentinel latches fault on static path too
    force_untouched_sentinel = true;
    expected_valid = 196;
    expected_bucket = 256;
    std::vector<float> px(196u * 16u, 0.5f);
    std::vector<int32_t> pid(196u * 2u, 1);
    std::vector<int32_t> pidx(196u * 4u, 1);
    std::vector<float> pw(196u * 4u, 0.25f);
    std::vector<uint16_t> out(49u * size_t(d.hidden), 0u);
    CHECK(!cv_q38f_vit(h, 196, px.data(), pid.data(), pidx.data(), pw.data(), out.data()),
          "q38 static vit fails on untouched sentinel");
    cv_q38f_close(h);
    CHECK(fake_bm::active_allocs.empty(), "q38 static vit 0 leaked ION allocs after close");
  }
  unsetenv("CV_Q38F_EMBED_MEM");
  std::remove((std::string(dir) + "/embed_w8.bin").c_str());
  std::remove((std::string(dir) + "/model.bmodel").c_str());
  rmdir(dir);
}

}  // namespace

void test_speculative_prefix() {
  int tokens[] = {123, 42, 17, 9};
  int predicted[] = {42, 17, 9, 38};
  CHECK(verified_rows(tokens, predicted, 4) == 4, "all drafts accepted");
  predicted[1] = 19;
  CHECK(verified_rows(tokens, predicted, 4) == 2, "stop at first rejection");
  predicted[0] = 99;
  CHECK(verified_rows(tokens, predicted, 2) == 1, "seed committed on first rejection");
  CHECK(verified_rows(tokens, predicted, 5) == 0, "reject invalid batch size");
  CHECK(choose_kv_target(4096, 131072, {8448, 4352, 256}) == 4352, "headroom");
  CHECK(choose_kv_target(4352, 131072, {8448, 4352}) == 8448, "next decode row");
  CHECK(choose_kv_target(4352, 4352, {8448, 4352}) == 4352, "at capacity");
  CHECK(choose_kv_target(4353, 4352, {8448, 4352}) < 0, "reject overflow");

  const std::vector<int> wins = {
      64, 256, 1024, 2304, 4352, 8448, 12544, 16640,
      24832, 33024, 49408, 65792, 98560, 131072};
  CHECK(kv_prefix_pages(8448, wins, 2048) == 0, "no packed pages at 8448");
  CHECK(kv_prefix_pages(12544, wins, 2048) == 4, "4 packed pages at 12544");
  CHECK(kv_prefix_pages(16640, wins, 2048) == 6, "6 packed pages at 16640");
  CHECK(kv_prefix_pages(65792, wins, 2048) == 24, "24 packed pages at 65792");
  CHECK(kv_prefix_pages(131072, wins, 2048) == 48, "48 packed pages at 131072");

  const std::vector<int> b8 = {2, 3, 4, 5, 6, 7, 8};
  CHECK(pick_cb_batch(3, b8) == 3, "exact width b=3");
  CHECK(pick_cb_batch(8, b8) == 8, "exact width b=8");
  CHECK(pick_cb_batch(9, b8) == -1, "reject width > 8");
  CHECK(pick_cb_batch(3, {2, 4}) == 4, "legacy width pads 3 -> 4");

  std::unordered_map<int, std::vector<int>> mqs = {
      {20480, {256}},
      {24832, {256, 64, 16, 1}},
      {36864, {128}},
      {49408, {128, 64, 16, 1}},
  };
  int out_mk = 0, out_mq = 0;
  CHECK(pick_pf_fa_tile(18432, 2048, 24832, mqs, out_mk, out_mq) &&
            out_mk == 20480 && out_mq == 256,
        "interpolated K-window 20480 selected for 18K+2K");
  CHECK(pick_pf_fa_tile(34816, 2048, 49408, mqs, out_mk, out_mq) &&
            out_mk == 36864 && out_mq == 128,
        "interpolated K-window 36864 selected for 34K+2K");
  CHECK(pick_pf_fa_tile(34816, 4, 49408, mqs, out_mk, out_mq) &&
            out_mk == 49408 && out_mq == 1,
        "short continuation falls back to q=1 canonical window");
}

int main() {
  test_speculative_prefix();
  test_bf16_and_embed_unpack();
  test_mrope_and_dp_and_gdn_consts();

  ModelDims d;
  d.hidden = 5120;
  d.kv_heads = 4;
  d.q_heads = 24;
  d.lin_nh = 48;
  d.conv_dim = 10240;
  d.vocab = 128;
  for (auto mode : {"mmap", "host", "ion"}) {
    test_engine_lifecycle_and_features(d, mode, "27B");
  }
  test_adaptive_mtp_gating();
  test_vit_silent_timeout_latches_fault();
  test_static_multi_bucket_vit();

  std::printf("test_qwen38_fast_engine: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
