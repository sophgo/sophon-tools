// Host-side unit tests for 4-core static fused Qwen3.6-35B-A3B (128K MoE + Vision) fast engine.
#include "bf16_fixture.h"
#include "fake_bm.h"
#include "qwen36_moe_fast_engine.h"
#include "../../native/src/cv84x6_static_vit.h"
#include "../../native/src/cv84x6_vit_guard.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace cv84x6::q36m;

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
  uint32_t f = 0;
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
    fake_bm::coeff_infos.clear();
  }
};

void populate_qwen36_moe_fused4_nets(FakeNetHolder& h, const std::vector<int>& windows,
                                     int vocab, bool with_vit) {
  constexpr int H = 2048;
  constexpr int KVH = 2;
  constexpr int QH = 16;
  constexpr int HD = 256;
  constexpr int QDIM = QH * HD;
  constexpr int RD = 64;
  constexpr int CD = 8192;
  constexpr int CK = 4;
  constexpr int LNH = 32;
  constexpr int LKH = 16;
  constexpr int LDK = 128;
  constexpr int LDV = 128;
  constexpr int TOPK = 8;
  constexpr int VIT_MAX = 2304;
  constexpr int VIT_PDIM = 1536;

  // 1. qwen36_shift_head (7 ins, 5 outs)
  h.add("qwen36_shift_head",
        {{1, 1, H}, {3, CK, CD}, {1, LNH, LDK, LDV}, {1, LNH, LDK, LDV}, {1, LNH, LDK, LDV},
         {1, 1, 1, RD}, {1, 1, 1, RD}},
        std::vector<bm_data_type_t>(7, BM_BFLOAT16),
        {{1, 1, H}, {3, CK, CD}, {1, 1, 2 * QDIM}, {1, 1, KVH, HD}, {1, 1, KVH, HD}},
        std::vector<bm_data_type_t>(5, BM_BFLOAT16));

  // 2. qwen36_shift_stage_{0..8} (14 ins Even/Odd Split-K, 5 outs)
  for (int s = 0; s < 9; ++s) {
    std::vector<std::vector<std::vector<int>>> sin, sout;
    for (int w : windows) {
      sin.push_back({
          {1, 1, H}, {1, 1, 2 * QDIM}, {1, w, KVH, HD}, {1, w, KVH, HD},
          {1, 1, 1, w / 2}, {1, 1, KVH, HD}, {1, 1, KVH, HD}, {1, 1, 1, 1},
          {3, CK, CD}, {1, LNH, LDK, LDV}, {1, LNH, LDK, LDV}, {1, LNH, LDK, LDV},
          {1, 1, 1, RD}, {1, 1, 1, RD},
      });
      sout.push_back({
          {1, 1, H}, {3, CK, CD}, {1, 1, 2 * QDIM}, {1, 1, KVH, HD}, {1, 1, KVH, HD},
      });
    }
    h.add_multi("qwen36_shift_stage_" + std::to_string(s),
                sin, std::vector<bm_data_type_t>(14, BM_BFLOAT16),
                sout, std::vector<bm_data_type_t>(5, BM_BFLOAT16));
  }

  // 3. qwen36_shift_tail (8 ins Even/Odd Split-K, 1 out)
  {
    std::vector<std::vector<std::vector<int>>> sin, sout;
    for (int w : windows) {
      sin.push_back({
          {1, 1, H}, {1, 1, 2 * QDIM}, {1, w, KVH, HD}, {1, w, KVH, HD},
          {1, 1, 1, w / 2}, {1, 1, KVH, HD}, {1, 1, KVH, HD}, {1, 1, 1, 1},
      });
      sout.push_back({{1, 1, H}});
    }
    h.add_multi("qwen36_shift_tail",
                sin, std::vector<bm_data_type_t>(8, BM_BFLOAT16),
                sout, {BM_BFLOAT16});
  }

  // 4. qwen36_lm_head (1 in, 6 outs: 4 logits chunks + [1,4] F32 max + [1,4] INT32 idx)
  const int chunk = vocab / 4;
  h.add("qwen36_lm_head",
        {{1, 1, H}}, {BM_BFLOAT16},
        {{1, chunk}, {1, chunk}, {1, chunk}, {1, chunk}, {1, 4}, {1, 4}},
        {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32, BM_INT32});

  // 5. Prefill per-layer pre/mid (40 layers, L = 4, 16, 64, 256)
  const std::vector<int> pf_lens = {4, 16, 64, 256};
  for (int lid = 0; lid < 40; ++lid) {
    const bool is_fa = ((lid + 1) % 4 == 0);
    std::vector<std::vector<std::vector<int>>> pre_in, pre_out, mid_in, mid_out;
    for (int L : pf_lens) {
      if (!is_fa) {
        pre_in.push_back({{1, L, H}, {1, CK, CD}});
        pre_out.push_back({{1, L, LKH, LDK}, {1, L, LKH, LDK}, {1, L, LNH, LDV},
                           {1, L, LNH}, {1, L, LNH}, {1, L, LNH * LDV}, {1, CK, CD}});
        mid_in.push_back({{1, L, H}, {1, L, LNH, LDV}, {1, L, LNH * LDV}});
      } else {
        pre_in.push_back({{1, L, H}, {1, L, 1, RD}, {1, L, 1, RD}});
        pre_out.push_back({{1, L, QH, HD}, {1, L, KVH, HD}, {1, L, KVH, HD}, {1, L, QDIM}});
        mid_in.push_back({{1, L, H}, {1, L, QH, HD}, {1, L, QDIM}});
      }
      mid_out.push_back({{1, L, H}, {1, L, H}, {1, L, TOPK}, {1, L, TOPK}});
    }
    if (!is_fa) {
      h.add_multi("qwen36_pf_L" + std::to_string(lid) + "_pre",
                  pre_in, {BM_BFLOAT16, BM_BFLOAT16},
                  pre_out, std::vector<bm_data_type_t>(7, BM_BFLOAT16));
    } else {
      h.add_multi("qwen36_pf_L" + std::to_string(lid) + "_pre",
                  pre_in, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
                  pre_out, std::vector<bm_data_type_t>(4, BM_BFLOAT16));
    }
    h.add_multi("qwen36_pf_L" + std::to_string(lid) + "_mid",
                mid_in, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
                mid_out, {BM_BFLOAT16, BM_BFLOAT16, BM_INT32, BM_FLOAT32});
  }

  // 6. qwen36_pf_gdn (L = 4, 16, 64, 256)
  {
    std::vector<std::vector<std::vector<int>>> gin, gout;
    for (int L : pf_lens) {
      const int C = std::min(L, 32);
      int n_steps = 0;
      for (int v = C; v > 1; v >>= 1) ++n_steps;
      const int stop_step = (C >= 32) ? (n_steps - 1) : n_steps;
      gin.push_back({
          {1, L, LKH, LDK}, {1, L, LKH, LDK}, {1, L, LNH, LDV},
          {1, L, LNH}, {1, L, LNH}, {1, LNH, LDK, LDV},
          {C, C}, {1, 1, C, C}, {stop_step, 1, C, C}, {1, 1, C, C},
      });
      gout.push_back({{1, L, LNH, LDV}, {1, LNH, LDK, LDV}});
    }
    h.add_multi("qwen36_pf_gdn",
                gin, std::vector<bm_data_type_t>(10, BM_BFLOAT16),
                gout, {BM_BFLOAT16, BM_BFLOAT16});
  }

  // 7. qwen36_pf_res_add
  {
    std::vector<std::vector<std::vector<int>>> ain, aout;
    for (int L : pf_lens) {
      ain.push_back({{1, L, H}, {1, L, H}});
      aout.push_back({{1, L, H}});
    }
    h.add_multi("qwen36_pf_res_add", ain, {BM_BFLOAT16, BM_BFLOAT16}, aout, {BM_BFLOAT16});
  }

  // 8. qwen36_pf_fa_causal
  {
    const std::vector<std::pair<int, int>> buckets = {{4, 4}, {16, 16}, {64, 64}, {256, 256}};
    std::vector<std::vector<std::vector<int>>> fin, fout;
    for (auto [mq, mk] : buckets) {
      fin.push_back({{1, mq, QH, HD}, {1, mk, KVH, HD}, {1, mk, KVH, HD}});
      fout.push_back({{1, mq, QH, HD}});
    }
    h.add_multi("qwen36_pf_fa_causal", fin, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16}, fout, {BM_BFLOAT16});
  }

  // 9. qwen36_pf_fa
  {
    std::vector<std::vector<std::vector<int>>> fin, fout;
    for (int mq : {4, 16, 64, 256}) {
      for (int mk : windows) {
        if (mk < mq) continue;
        fin.push_back({{1, mq, QH, HD}, {1, mk, KVH, HD}, {1, mk, KVH, HD}, {1, 1, mq, mk}});
        fout.push_back({{1, mq, QH, HD}});
      }
    }
    h.add_multi("qwen36_pf_fa", fin, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16}, fout, {BM_BFLOAT16});
  }

  // 10. qwen36_pf_expert_mlp{,_2x,_4x} (packed scales: 5 / 9 / 17 inputs)
  auto add_exp_net = [&](const std::string& name, int mult, const std::vector<int>& ms) {
    std::vector<std::vector<std::vector<int>>> ein, eout;
    std::vector<bm_data_type_t> idts = {BM_BFLOAT16};
    for (int k = 0; k < mult; ++k) {
      idts.push_back(BM_UINT8);
      idts.push_back(BM_UINT8);
      idts.push_back(BM_UINT8);
      idts.push_back(BM_BFLOAT16);
    }
    for (int m : ms) {
      std::vector<std::vector<int>> st_in = {{1, mult * m, H}};
      for (int k = 0; k < mult; ++k) {
        st_in.push_back({512, 1024});
        st_in.push_back({512, 1024});
        st_in.push_back({2048, 256});
        st_in.push_back({49152});
      }
      ein.push_back(st_in);
      eout.push_back({{1, mult * m, H}});
    }
    h.add_multi(name, ein, idts, eout, {BM_BFLOAT16});
  };
  add_exp_net("qwen36_pf_expert_mlp", 1, {1, 2, 4, 8, 16, 32});
  add_exp_net("qwen36_pf_expert_mlp_2x", 2, {1, 2, 4, 8, 16});
  add_exp_net("qwen36_pf_expert_mlp_4x", 4, {1, 2, 4, 8});

  // 11. qwen36_pf_row_gather
  {
    std::vector<std::vector<std::vector<int>>> rin, rout;
    for (int R : {32, 64, 128, 256}) {
      rin.push_back({{256, H}, {R}});
      rout.push_back({{R, H}});
    }
    h.add_multi("qwen36_pf_row_gather", rin, {BM_BFLOAT16, BM_INT32}, rout, {BM_BFLOAT16});
  }

  // 12. Optional dynamic 4-core BF16 ViT
  if (with_vit) {
    h.add("vit",
          {{VIT_MAX, VIT_PDIM}, {VIT_MAX, 2}, {VIT_MAX, 4}, {VIT_MAX, 4, 1}},
          {BM_FLOAT32, BM_INT32, BM_INT32, BM_FLOAT32},
          {{VIT_MAX / 4, H}},
          {BM_BFLOAT16},
          /*is_dynamic=*/true);
  }

  // 13. Expert coeff_infos (zero-copy pointers for shift_head, shift_stage_{0..8}, shift_tail).
  // Use one shared readable 4 MiB scale slab in fake_bm heap so init_packed_expert_scales reads valid memory.
  constexpr size_t kScaleSlabBytes = 256u * 8192u * 2u;  // 4 MiB
  const unsigned long long scale_addr = fake_bm::alloc_addr(kScaleSlabBytes);
  if (auto* p = static_cast<uint16_t*>(fake_bm::host_ptr(scale_addr))) {
    const uint16_t one = f32_to_bf16(0.5f);
    for (size_t i = 0; i < 256u * 8192u; ++i) p[i] = one;
  }
  const unsigned long long w_addr = 0x20000000ull;  // non-dereferenced device weight address
  auto add_coeffs = [&](const std::string& net_name, int n_layers) {
    std::vector<bm_coeff_info_t> cis;
    for (int l = 0; l < n_layers; ++l) {
      auto push = [&](const char* path, unsigned long long addr, unsigned int sz) {
        bm_coeff_info_t c{};
        std::snprintf(c.path, sizeof(c.path), "%s", path);
        c.device_mem = bm_mem_from_device(addr, sz);
        cis.push_back(c);
      };
      push("tpu.Mlp.1", w_addr, 256u * 512u * 1024u);
      push("tpu.Mlp.2", scale_addr, static_cast<unsigned int>(kScaleSlabBytes));
      push("tpu.Mlp.5", w_addr, 256u * 512u * 1024u);
      push("tpu.Mlp.6", scale_addr, static_cast<unsigned int>(kScaleSlabBytes));
      push("tpu.Mlp.9", w_addr, 256u * 2048u * 256u);
      push("tpu.Mlp.10", scale_addr, static_cast<unsigned int>(kScaleSlabBytes));
    }
    fake_bm::coeff_infos[net_name] = std::move(cis);
  };
  add_coeffs("qwen36_shift_head", 3);
  for (int s = 0; s < 9; ++s) add_coeffs("qwen36_shift_stage_" + std::to_string(s), 4);
  add_coeffs("qwen36_shift_tail", 1);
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
  f.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));

  std::vector<uint8_t> row(hdr.row_stride, 0);
  for (int r = 0; r < vocab; ++r) {
    for (int j = 0; j < hidden; ++j) row[j] = static_cast<uint8_t>((r * 13 + j * 7) % 255);
    for (int g = 0; g < groups; ++g) {
      const uint16_t sc16 = f32_to_fp16_ref(0.01f * static_cast<float>(1 + ((r + g) % 7)));
      std::memcpy(row.data() + hidden + g * 2, &sc16, 2);
    }
    f.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
  }
  f.close();
  const std::string bm = dir + "/model.bmodel";
  std::ofstream fb(bm, std::ios::binary);
  fb << "FAKE";
  fb.close();
  return bm;
}

void test_cpu_helpers() {
  CHECK(fp16_to_f32(0x0000u) == 0.0f, "fp16 +0");
  CHECK(fp16_to_f32(0x3C00u) == 1.0f, "fp16 +1");
  CHECK(fp16_to_f32(0xBC00u) == -1.0f, "fp16 -1");
  CHECK(bf16_to_f32(f32_to_bf16(-10000.0f)) == -10000.0f || std::fabs(bf16_to_f32(f32_to_bf16(-10000.0f)) + 10000.0f) < 64.0f,
        "bf16 -10000 approx");

  // TPU round-half-away-from-zero check
  {
    uint32_t pos_tie = 0x3b568000u, neg_tie = 0xbb568000u;
    float pf = 0.0f, nf = 0.0f;
    std::memcpy(&pf, &pos_tie, 4);
    std::memcpy(&nf, &neg_tie, 4);
    CHECK(f32_to_bf16(pf) == 0x3b57u, "bf16 TPU RNA +half tie");
    CHECK(f32_to_bf16(nf) == 0xbb57u, "bf16 TPU RNA -half tie");
  }

  // embed_unpack_row_bf16 H=2048 exact check
  {
    constexpr int H = 2048;
    constexpr int groups = H / 128;
    std::vector<uint8_t> raw(H + groups * 2);
    for (int j = 0; j < H; ++j) raw[j] = static_cast<uint8_t>(j % 256);
    for (int g = 0; g < groups; ++g) {
      const uint16_t sc16 = f32_to_fp16_ref(0.03125f * static_cast<float>(1 + (g % 5)));
      std::memcpy(raw.data() + H + g * 2, &sc16, 2);
    }
    std::vector<uint16_t> out(H);
    embed_unpack_row_bf16(raw.data(), H, out.data());
    bool ok = true;
    for (int g = 0; g < groups && ok; ++g) {
      uint16_t sc16 = 0;
      std::memcpy(&sc16, raw.data() + H + g * 2, 2);
      const float sc = fp16_to_f32(sc16);
      for (int i = 0; i < 128; ++i) {
        const int j = g * 128 + i;
        if (out[j] != f32_to_bf16(static_cast<float>(static_cast<int>(raw[j]) - 128) * sc)) {
          ok = false;
          break;
        }
      }
    }
    CHECK(ok, "embed_unpack_row_bf16 H=2048 exact");
  }

  // Interleaved 3D M-RoPE [11, 11, 10]
  {
    MRopeTable rope;
    rope.init(64, 10000000.0, {11, 11, 10});
    uint16_t cos1[64], sin1[64], cos3[64], sin3[64];
    rope.compute_1d_bf16(42, cos1, sin1);
    rope.compute_3d_bf16(42, 42, 42, cos3, sin3);
    CHECK(std::memcmp(cos1, cos3, sizeof(cos1)) == 0, "mrope 1d == 3d(p,p,p) cos");
    CHECK(std::memcmp(sin1, sin3, sizeof(sin1)) == 0, "mrope 1d == 3d(p,p,p) sin");

    uint16_t ct[64], st[64], ch[64], sh[64], cw[64], sw[64], cm[64], sm[64];
    rope.compute_1d_bf16(5, ct, st);
    rope.compute_1d_bf16(11, ch, sh);
    rope.compute_1d_bf16(19, cw, sw);
    rope.compute_3d_bf16(5, 11, 19, cm, sm);
    bool ok = true;
    for (int i = 0; i < 32; ++i) {
      uint16_t ec = (i % 3 == 1) ? ch[i] : ((i < 30 && i % 3 == 2) ? cw[i] : ct[i]);
      uint16_t es = (i % 3 == 1) ? sh[i] : ((i < 30 && i % 3 == 2) ? sw[i] : st[i]);
      if (cm[i] != ec || cm[i + 32] != ec || sm[i] != es || sm[i + 32] != es) {
        ok = false;
        break;
      }
    }
    CHECK(ok, "mrope 3d interleaved [11,11,10] exact");
  }

  // Even/Odd 4-core Split-K mask plan & fill
  {
    const auto p0 = make_splitk_mask_plan(64, 0);
    CHECK(p0.half_win == 32 && p0.full_pairs == 0 && p0.cur_active, "splitk pos=0 even");
    const auto p1 = make_splitk_mask_plan(64, 1);
    CHECK(p1.half_win == 32 && p1.full_pairs == 1 && !p1.cur_active, "splitk pos=1 odd");
    const auto p2 = make_splitk_mask_plan(64, 2);
    CHECK(p2.half_win == 32 && p2.full_pairs == 1 && p2.cur_active, "splitk pos=2 even");
    const auto p63 = make_splitk_mask_plan(64, 63);
    CHECK(p63.half_win == 32 && p63.full_pairs == 32 && !p63.cur_active, "splitk pos=63 full");
    const auto p65791 = make_splitk_mask_plan(65792, 65791);
    CHECK(p65791.half_win == 32896 && p65791.full_pairs == 32896 && !p65791.cur_active, "splitk 64K edge");

    std::vector<uint16_t> mh(32, 0x7FC0u);
    fill_splitk_mask_half_bf16(mh.data(), 64, 5);  // full_pairs=3 -> [0,1,2] == 0, [3..31] == -10000
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);
    CHECK(mh[0] == 0 && mh[2] == 0 && mh[3] == bf_neg && mh[31] == bf_neg,
          "fill_splitk_mask_half_bf16 pos=5 exact");
    CHECK(pick_window(1025, {64, 256, 1280, 2304}) == 1280, "pick_window +256 headroom 1280");
  }
}

void populate_batch(FakeNetHolder& h, const std::vector<int>& windows, int vocab) {
  using Shapes = std::vector<std::vector<int>>;
  auto bf = [](size_t count) { return std::vector<bm_data_type_t>(count, BM_BFLOAT16); };
  std::vector<Shapes> fa_in, fa_out;
  for (int w : windows) {
    fa_in.push_back({{1,1,16,256}, {1,w,2,256}, {1,w,2,256}, {1,1,1,w/2},
                     {1,1,2,256}, {1,1,2,256}, {1,1,1}});
    fa_out.push_back({{1,1,4096}});
  }
  h.add_multi("qwen36_cb_fa", fa_in, bf(7), fa_out, bf(1));
  for (int b : {2,4}) {
    const std::string suffix = "_b" + std::to_string(b);
    const std::vector<int> x{1,b,2048}, att{1,b,4096}, rot{1,b,1,64}, conv{1,4,8192};
    Shapes logits(4, {b,vocab/4});
    logits.insert(logits.end(), 2, {b,4});
    auto types = bf(4);
    types.insert(types.end(), {BM_FLOAT32, BM_INT32});
    h.add("qwen36_lm_head" + suffix, {x}, bf(1), logits, types);
    for (int i = 0; i < 40; ++i) {
      const auto tag = (i < 10 ? "0" : "") + std::to_string(i) + suffix;
      if (i % 4 == 3) {
        Shapes out{{1,b,16,256}, att};
        out.insert(out.end(), b*2, {1,1,2,256});
        h.add("qwen36_cb_pre_" + tag, {x,rot,rot}, bf(3), out, bf(out.size()));
        h.add("qwen36_cb_post_" + tag, {x,att,att}, bf(3), {x,{1,b,8}}, bf(2));
      } else {
        Shapes in{x}, out{x};
        for (int j = 0; j < b; ++j) {
          in.insert(in.end(), {conv, {1,32,128,128}});
          out.push_back(conv);
        }
        out.push_back({1,b,8});
        h.add("qwen36_cb_gdn_" + tag, in, bf(in.size()), out, bf(out.size()));
      }
    }
  }
}

void test_engine_full_lifecycle(const char* embed_mode, const char* packed_mode, const char* tag) {
  char tmpl[] = "/tmp/q36m_test_XXXXXX";
  char* dir = mkdtemp(tmpl);
  CHECK(dir != nullptr, "mkdtemp");
  if (!dir) return;

  constexpr int kVocab = 128;
  constexpr int kHidden = 2048;
  const std::string bmodel_path = write_temp_embed_w8(dir, kVocab, kHidden);

  fake_bm::reset();
  fake_bm::poison_alloc_u16 = 0x7FC0u;  // Simulate uninitialized recycled ION pages (BF16 qNaN!)
  FakeNetHolder holder;
  const std::vector<int> windows = {64, 256, 1280};
  populate_qwen36_moe_fused4_nets(holder, windows, kVocab, /*with_vit=*/true);

  const int expected_winner = 19;
  int fa_causal_launches = 0;
  int fa_mask_launches = 0;
  int gdn_launches = 0;
  int exp_launches = 0;
  int res_add_launches = 0;
  int vit_launches = 0;
  bool rec_seen_clean = true;
  bool conv_seen_clean = true;
  bool kv_tail_seen_clean = true;
  bool vit_scratch_clean = true;

  int last_tail_win = 0;
  int last_tail_full_pairs = -1;
  uint16_t last_tail_cur_mask = 0xFFFFu;
  uint64_t hk0_addr_observed = 0;

  fake_bm::on_launch = [&](const char* name, const bm_tensor_t* ins, int in_num,
                           bm_tensor_t* outs, int out_num) {
    std::string net(name);
    if (net == "qwen36_shift_head") {
      if (void* p = fake_bm::host_ptr(ins[1].device_mem.u.device.device_addr)) {
        if (static_cast<const uint16_t*>(p)[0] == 0x7FC0u) conv_seen_clean = false;
      }
      if (void* p = fake_bm::host_ptr(ins[2].device_mem.u.device.device_addr)) {
        if (static_cast<const uint16_t*>(p)[0] == 0x7FC0u) rec_seen_clean = false;
      }
    } else if (net == "qwen36_shift_stage_0") {
      hk0_addr_observed = ins[2].device_mem.u.device.device_addr;
      const int win = ins[2].shape.dims[1];
      if (void* p = fake_bm::host_ptr(ins[2].device_mem.u.device.device_addr)) {
        const auto* u = static_cast<const uint16_t*>(p);
        if (u[size_t(win - 1) * 512u] == 0x7FC0u) kv_tail_seen_clean = false;
      }
    } else if (net == "qwen36_shift_tail" && in_num == 8) {
      last_tail_win = ins[2].shape.dims[1];
      const int half_w = last_tail_win / 2;
      if (void* p = fake_bm::host_ptr(ins[4].device_mem.u.device.device_addr)) {
        const auto* u = static_cast<const uint16_t*>(p);
        int zc = 0;
        while (zc < half_w && u[zc] == 0u) ++zc;
        last_tail_full_pairs = zc;
      }
      if (void* p = fake_bm::host_ptr(ins[7].device_mem.u.device.device_addr)) {
        last_tail_cur_mask = static_cast<const uint16_t*>(p)[0];
      }
    } else if (net.find("qwen36_lm_head_b") == 0) {
      auto* values = static_cast<float*>(fake_bm::host_ptr(outs[4].device_mem.u.device.device_addr));
      auto* indices = static_cast<int32_t*>(fake_bm::host_ptr(outs[5].device_mem.u.device.device_addr));
      for (int i = 0; i < ins[0].shape.dims[1]; ++i) {
        for (int k = 0; k < 4; ++k) {
          values[4*i+k] = i == k ? 4 : 0;
          indices[4*i+k] = i;
        }
      }
    } else if (net == "qwen36_lm_head" && out_num == 6) {
      const float vals[4] = {1.0f, 2.0f, 9.5f, 3.0f};
      const int32_t idxs[4] = {1, 2, expected_winner, 4};
      if (void* p = fake_bm::host_ptr(outs[4].device_mem.u.device.device_addr)) {
        std::memcpy(p, vals, sizeof(vals));
      }
      if (void* p = fake_bm::host_ptr(outs[5].device_mem.u.device.device_addr)) {
        std::memcpy(p, idxs, sizeof(idxs));
      }
    } else if (net.size() > 14 && net.rfind("_mid") == net.size() - 4) {
      // Populate deterministic top-8 expert routing indices [0..15] & uniform weights 0.125f
      const int L = outs[2].shape.dims[1];
      if (void* pi = fake_bm::host_ptr(outs[2].device_mem.u.device.device_addr)) {
        auto* idx = static_cast<int32_t*>(pi);
        for (int t = 0; t < L; ++t) {
          for (int k = 0; k < 8; ++k) idx[t * 8 + k] = (t + k) % 16;
        }
      }
      if (void* pw = fake_bm::host_ptr(outs[3].device_mem.u.device.device_addr)) {
        auto* w = static_cast<float*>(pw);
        for (int i = 0; i < L * 8; ++i) w[i] = 0.125f;
      }
    } else if (net == "qwen36_pf_fa_causal") {
      ++fa_causal_launches;
    } else if (net == "qwen36_pf_fa") {
      ++fa_mask_launches;
    } else if (net == "qwen36_pf_gdn") {
      ++gdn_launches;
    } else if (net.rfind("qwen36_pf_expert_mlp", 0) == 0) {
      ++exp_launches;
    } else if (net == "qwen36_pf_res_add") {
      ++res_add_launches;
    } else if (net == "vit") {
      ++vit_launches;
      if (void* p = fake_bm::host_ptr(ins[2].device_mem.u.device.device_addr)) {
        const auto* u = static_cast<const uint16_t*>(p);
        // Check beyond num_patches is zeroed, not 0x7FC0 poison
        if (u[2000 * 8] == 0x7FC0u) vit_scratch_clean = false;
      }
      if (void* p = fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr)) {
        auto* u = static_cast<uint16_t*>(p);
        const int rows = outs[0].shape.dims[0];
        for (int i = 0; i < rows * kHidden; ++i) u[i] = f32_to_bf16(0.25f);
      }
    }
  };

  setenv("CV_Q36M_EMBED_MEM", embed_mode, 1);
  setenv("CV_Q36M_PACKED_SCALES", packed_mode, 1);
  setenv("CV_Q36M_MOE_SYNC_LAUNCH", "1", 1);  // Deterministic single-thread launches for fake_bm assertions

  if (std::string(embed_mode) == "mmap") {
    check_bf16_open(dir, kVocab, kHidden, [&] { return cv_q36m_open(bmodel_path.c_str(), 0, 127, 1280); }, cv_q36m_close);
  }
  void* h = cv_q36m_open(bmodel_path.c_str(), 0, 127, 1280);
  const std::string open_msg = std::string("cv_q36m_open ") + tag;
  CHECK(h != nullptr, open_msg.c_str());
  if (!h) {
    std::fprintf(stderr, "  err: %s\n", cv_q36m_last_error());
    return;
  }

  CHECK(cv_q36m_net_count(h) == 101, "101 networks discovered");
  CHECK(!cv_q36m_supports_batch(h), "legacy model disables batch");
  CHECK(!cv_q36m_step_batch(h, nullptr, nullptr, 2, nullptr), "reject missing inputs");
  CHECK(cv_q36m_hidden_size(h) == kHidden, "hidden_size == 2048");
  CHECK(cv_q36m_vocab_size(h) == kVocab, "vocab_size from embed_w8.bin");
  CHECK(cv_q36m_has_vision(h) == 1, "has_vision == 1");
  CHECK(cv_q36m_vit_max_patches(h) == 2304, "vit_max_patches == 2304");
  CHECK(cv_q36m_kv_bytes_per_token(h) == 10u * 2u * 2u * 256u * 2u, "kv_bytes_per_token == 20480");
  CHECK(cv_q36m_linear_state_bytes(h) > 30u * 1024u * 1024u, "linear_state_bytes > 30 MiB");

  // 1. Cold batched Prefill L=16 -> zero-mask 4-core pf_fa_causal, 30 pf_gdn, 40 pf_res_add, MoE waves
  std::vector<int32_t> p16(16);
  for (int i = 0; i < 16; ++i) p16[i] = i + 1;
  int next_tok = -1;
  CHECK(cv_q36m_append(h, p16.data(), 16, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr),
        "cold prefill L=16");
  CHECK(!cv_q36m_append(h, p16.data(), INT32_MAX, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr),
        "reject overflowing context length before reading tokens");
  CHECK(!cv_q36m_append(h, p16.data(), 1, nullptr, 1, nullptr, nullptr, nullptr, &next_tok, nullptr),
        "reject null image spans");
  {
    int32_t off = 1, count = INT32_MAX;
    uint16_t row = 0;
    CHECK(!cv_q36m_append(h, p16.data(), 1, nullptr, 1, &off, &count, &row, &next_tok, nullptr),
          "reject overflowing image span");
  }
  const int quarter = kVocab / 4;
  CHECK(next_tok == 2 * quarter + expected_winner, "4-way split argmax exact winner");
  CHECK(cv_q36m_length(h) == 16 && cv_q36m_max_pos(h) == 15, "length=16, max_pos=15 after prefill");
  CHECK(fa_causal_launches == 10 && fa_mask_launches == 0, "cold L=16 uses zero-mask pf_fa_causal");
  CHECK(gdn_launches == 30, "cold L=16 runs 30 pf_gdn layers");
  CHECK(exp_launches > 0 && res_add_launches == 40, "cold L=16 runs MoE waves + 40 res_add");

  // 2. Single-burst 12-launch Even/Odd Split-K Decode:
  //    pos=16 (even): cur_mask=0, full_pairs=8; pos=17 (odd): cur_mask=-10000, full_pairs=9;
  //    pos=18 (even): cur_mask=0, full_pairs=9; exact 12 launches + 1 sync per token!
  const uint16_t bf_neg = f32_to_bf16(-10000.0f);
  int32_t tok = 5;
  int next2 = -1;
  {
    const size_t l0 = fake_bm::launches.size();
    const int s0 = fake_bm::syncs;
    CHECK(cv_q36m_append(h, &tok, 1, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr),
          "decode pos=16 (even)");
    CHECK(fake_bm::launches.size() - l0 == 12, "single-burst decode emits exact 12 launches");
    CHECK(fake_bm::syncs - s0 == 1, "single-burst decode uses exact 1 sync (0 mid-token syncs)");
    CHECK(last_tail_win == 64 && last_tail_full_pairs == 8 && last_tail_cur_mask == 0u,
          "splitk pos=16 even: full_pairs=8, cur_mask=0");
  }
  {
    const size_t l0 = fake_bm::launches.size();
    const int s0 = fake_bm::syncs;
    CHECK(cv_q36m_append(h, &tok, 1, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr),
          "decode pos=17 (odd)");
    CHECK(fake_bm::launches.size() - l0 == 12 && fake_bm::syncs - s0 == 1,
          "decode pos=17 12-launch 1-sync");
    CHECK(last_tail_win == 64 && last_tail_full_pairs == 9 && last_tail_cur_mask == bf_neg,
          "splitk pos=17 odd: full_pairs=9, cur_mask=-10000");
  }
  {
    CHECK(cv_q36m_append(h, &tok, 1, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr),
          "decode pos=18 (even)");
    CHECK(last_tail_win == 64 && last_tail_full_pairs == 9 && last_tail_cur_mask == 0u,
          "splitk pos=18 even: full_pairs=9, cur_mask=0");
  }
  CHECK(rec_seen_clean && conv_seen_clean && kv_tail_seen_clean,
        "0x7FC0 ION NaN poison zeroed on rec/conv/KV");

  // 3. Snapshot save & restore (including stale KV tail zeroing when restoring shorter into longer!)
  CHECK(cv_q36m_length(h) == 19, "length == 19 before snapshot");
  const size_t snap_sz = cv_q36m_snapshot_size(h);
  CHECK(snap_sz > 0, "snapshot_size > 0");
  std::vector<uint8_t> snap(snap_sz);
  size_t written = 0;
  CHECK(cv_q36m_snapshot_save(h, snap.data(), snap.size(), &written) && written == snap_sz,
        "snapshot_save exact size");

  // Warm padded prefill of 12 tokens (padded to 16 -> explicit mask pf_fa + tail conv fixup + D2D KV)
  std::vector<int32_t> warm12(12, 9);
  CHECK(cv_q36m_append(h, warm12.data(), 12, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr),
        "warm padded prefill L=12->16");
  CHECK(cv_q36m_length(h) == 31, "length == 31 after warm prefill");
  CHECK(fa_mask_launches == 10, "warm prefill uses explicit-mask pf_fa");

  // Plant non-zero sentinel at hk0 row 25, then restore len=19 snapshot -> row 25 MUST be zeroed!
  if (hk0_addr_observed != 0) {
    if (auto* p = static_cast<uint16_t*>(fake_bm::host_ptr(hk0_addr_observed))) {
      p[25u * 512u] = 0x7FC0u;
    }
  }
  CHECK(cv_q36m_snapshot_restore(h, snap.data(), snap.size()), "snapshot_restore");
  CHECK(cv_q36m_length(h) == 19 && cv_q36m_max_pos(h) == 18, "length/max_pos restored to 19/18");
  if (hk0_addr_observed != 0) {
    const auto* p = static_cast<const uint16_t*>(fake_bm::host_ptr(hk0_addr_observed));
    CHECK(p != nullptr && p[25u * 512u] == 0u, "shorter snapshot restore zeroes stale KV tail");
  }
  CHECK(!cv_q36m_snapshot_restore(h, snap.data(), 16), "truncated snapshot rejected");

  // 4. O10 multi-slot isolation + lazy KV window growth (64 -> 256)
  int slot1 = cv_q36m_session_create(h);
  CHECK(slot1 > 0 && cv_q36m_session_select(h, slot1), "O10 create & select slot1");
  CHECK(cv_q36m_length(h) == 0, "slot1 starts at length 0");
  std::vector<int32_t> p68(68, 7);  // 64 + 4 crosses 64 -> 256 KV window!
  CHECK(cv_q36m_append(h, p68.data(), 68, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr),
        "slot1 prefill 68 crosses 64->256 KV window");
  CHECK(cv_q36m_length(h) == 68, "slot1 len == 68");
  CHECK(cv_q36m_session_select(h, 0), "switch back to slot0");
  CHECK(cv_q36m_length(h) == 19, "slot0 unaffected (still len 19)");

  // 5. Dynamic 4-core BF16 ViT + multimodal 3D pos3 append + follow-up text decode
  {
    int slot_v = cv_q36m_session_create(h);
    CHECK(slot_v > 0 && cv_q36m_session_select(h, slot_v), "create & select vision slot");
    const int patches = 16;  // -> 4 merged image tokens
    std::vector<float> px(patches * 1536, 0.5f);
    std::vector<int32_t> pid(patches * 2, 0);
    std::vector<int32_t> pidx(patches * 4, 0);
    std::vector<float> pw(patches * 4, 0.25f);
    std::vector<uint16_t> vit_out((patches / 4) * kHidden, 0);
    CHECK(cv_q36m_vit(h, patches, px.data(), pid.data(), pidx.data(), pw.data(), vit_out.data()),
          "cv_q36m_vit dynamic launch");
    CHECK(vit_launches == 1 && vit_out[0] == f32_to_bf16(0.25f) && vit_scratch_clean,
          "vit output received & scratch zeroed");

    int32_t vtoks[7] = {1, 2, 2, 2, 2, 3, 4};
    int32_t pos3[21] = {
        0, 1, 1, 1, 1, 3, 4,  // T
        0, 1, 1, 2, 2, 3, 4,  // H
        0, 1, 2, 1, 2, 3, 4,  // W
    };
    int32_t img_off[1] = {1};
    int32_t img_cnt[1] = {4};
    CHECK(cv_q36m_append(h, vtoks, 7, pos3, 1, img_off, img_cnt, vit_out.data(), &next2, nullptr),
          "multimodal append with pos3 + vit embeds");
    CHECK(cv_q36m_length(h) == 7 && cv_q36m_max_pos(h) == 4, "vision slot len=7, max_pos=4");
    CHECK(cv_q36m_append(h, &tok, 1, nullptr, 0, nullptr, nullptr, nullptr, &next2, nullptr),
          "multimodal follow-up decode step");
    CHECK(cv_q36m_length(h) == 8 && cv_q36m_max_pos(h) == 5, "vision follow-up len=8, max_pos=5");
    CHECK(cv_q36m_session_destroy(h, slot_v), "destroy vision slot");
  }

  CHECK(cv_q36m_session_destroy(h, slot1), "destroy slot1");
  CHECK(cv_q36m_reset(h) && cv_q36m_length(h) == 0 && cv_q36m_max_pos(h) == -1, "reset slot0");

  // 6. bmrt_destroy throw safety + zero ION leak / alignment / unmap errors
  fake_bm::bmrt_destroy_throws = true;
  cv_q36m_close(h);
  CHECK(fake_bm::free_while_mapped_errors == 0, "0 free-while-mapped errors");
  CHECK(fake_bm::unaligned_mmap_errors == 0, "0 unaligned mmap errors");
  CHECK(fake_bm::active_mmaps.empty(), "0 leaked ION mmaps after close");
  CHECK(fake_bm::active_allocs.empty(), "0 leaked ION allocs after close");

  if (std::string(embed_mode) == "mmap") {
    fake_bm::bmrt_destroy_throws = false;
    populate_batch(holder, windows, kVocab);
    h = cv_q36m_open(bmodel_path.c_str(), 0, 127, 1280);
    CHECK(cv_q36m_supports_batch(h), "complete batch inventory");
    int32_t ids[4], tokens[] = {1,2,3,4}, result[4]{}, lengths[4]{};
    for (auto& sid : ids) sid = cv_q36m_session_create(h);
    int32_t invalid[] = {ids[0], ids[0]};
    CHECK(!cv_q36m_step_batch(h, invalid, tokens, 2, result), "reject duplicate slot");
    CHECK(!cv_q36m_step_batch(h, ids, tokens, 5, result), "reject oversized batch");
    for (int count : {1,2,4,3,1}) {
      const auto before = fake_bm::launches.size();
      CHECK(cv_q36m_step_batch(h, ids, tokens, count, result), "advance valid slots");
      CHECK(fake_bm::launches.size() - before == size_t(count == 1 ? 12 : 51 + 10*count),
            "only live slots run FA");
      if (count > 1) {
        const auto scratch = fake_bm::launches[before].out_addrs.back();
        int routed = 0;
        for (auto j = before; j < fake_bm::launches.size(); ++j) {
          const auto& op = fake_bm::launches[j];
          if (op.net.find("qwen36_cb_gdn_") == 0 || op.net.find("qwen36_cb_post_") == 0)
            routed += op.out_addrs.back() == scratch;
        }
        CHECK(routed == 40, "all routed layers reuse the base of the TopK scratch buffer");
      }
      for (int i = 0; i < 4; ++i) {
        lengths[i] += i < count;
        CHECK(cv_q36m_session_select(h, ids[i]) && cv_q36m_length(h) == lengths[i] &&
              cv_q36m_max_pos(h) == lengths[i]-1, "length and position isolated");
        if (i < count && count > 1) CHECK(result[i] == i * 32 + i, "private argmax");
      }
    }
    CHECK(cv_q36m_session_destroy(h, ids[1]) && !cv_q36m_step_batch(h, ids, tokens, 2, result),
          "cancelled slot cannot be resubmitted");
    cv_q36m_close(h);
    CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(), "all batch buffers released");
  }

  std::remove((std::string(dir) + "/embed_w8.bin").c_str());
  std::remove((std::string(dir) + "/model.bmodel").c_str());
  rmdir(dir);
  unsetenv("CV_Q36M_EMBED_MEM");
  unsetenv("CV_Q36M_PACKED_SCALES");
  unsetenv("CV_Q36M_MOE_SYNC_LAUNCH");
}

void test_long_context_pf_fa_safety() {
  const std::vector<int> windows = {
      64, 256, 16640, 24832, 33024, 49408, 65792, 98560, 131072,
  };
  constexpr int kVocab = 128;
  constexpr int kHidden = 2048;

  std::string tmpl = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : ".") + "/q36m_lc_XXXXXX";
  char* dir = mkdtemp(tmpl.data());
  CHECK(dir != nullptr, "mkdtemp long_context");
  if (!dir) return;
  const std::string bmodel_path = write_temp_embed_w8(dir, kVocab, kHidden);

  setenv("CV_Q36M_EMBED_MEM", "mmap", 1);
  setenv("CV_Q36M_PACKED_SCALES", "host", 1);
  setenv("CV_Q36M_MOE_SYNC_LAUNCH", "1", 1);

  int unsafe_fa_launches = 0;
  bool q_pad_clean = true;
  bool mask_pad_clean = true;

  // Helper to build a minimal valid snapshot at any arbitrary token_len so we can
  // exercise 16K / 24K / 32K / 48K / 64K / 96K suffix prefills in milliseconds.
  auto restore_at_len = [&](void* h, int target_len) -> bool {
    struct SnapHdr {
      uint32_t magic, version;
      int32_t length, max_pos, conv_bank, num_linear, num_stages;
      int32_t reserved[9];
    };
    static_assert(sizeof(SnapHdr) == 64, "64-byte SnapshotHeader");
    SnapHdr hdr{};
    hdr.magic = kSnapMagic;
    hdr.version = kSnapVersion;
    hdr.length = target_len;
    hdr.max_pos = target_len - 1;
    hdr.conv_bank = 0;
    hdr.num_linear = 30;
    hdr.num_stages = 10;
    const size_t one_stage_conv = 3u * 8192u * 4u * 2u;
    const size_t one_rec = 32u * 128u * 128u * 2u;
    const size_t kv_b = size_t(target_len) * (2u * 256u * 2u);
    const size_t total = sizeof(hdr) + 10u * one_stage_conv + 30u * one_rec + 10u * 2u * kv_b;
    std::vector<uint8_t> blob(total, 0);
    std::memcpy(blob.data(), &hdr, sizeof(hdr));
    return cv_q36m_snapshot_restore(h, blob.data(), blob.size());
  };

  auto run_tier = [&](int target_len, const int32_t* suffix, int suffix_len,
                      int exp_launches, int exp_mk, int exp_mq, const char* label) {
    fake_bm::reset();
    fake_bm::poison_alloc_u16 = 0x7FC0u;
    FakeNetHolder holder;
    populate_qwen36_moe_fused4_nets(holder, windows, kVocab, /*with_vit=*/false);
    {
      auto it = std::find_if(fake_bm::nets.begin(), fake_bm::nets.end(),
                             [](const fake_bm::FakeNet* n) { return n->name == "qwen36_pf_fa"; });
      if (it != fake_bm::nets.end()) fake_bm::nets.erase(it);
      std::vector<std::vector<std::vector<int>>> fin, fout;
      for (int mk : windows) {
        std::vector<int> mqs = {4, 16, 64, 256};
        if (mk >= 98560) mqs = {4, 16, 64};
        else if (mk >= 49408) mqs = {4, 16, 64, 128};
        for (int mq : mqs) {
          if (mk < mq) continue;
          fin.push_back({{1, mq, 16, 256}, {1, mk, 2, 256}, {1, mk, 2, 256}, {1, 1, mq, mk}});
          fout.push_back({{1, mq, 16, 256}});
        }
      }
      holder.add_multi("qwen36_pf_fa", fin,
                       {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
                       fout, {BM_BFLOAT16});
    }
    int fa_launches = 0;
    int last_fa_mq = 0;
    int last_fa_mk = 0;
    fake_bm::on_launch = [&](const char* name,
                             const bm_tensor_t* ins, int in_num,
                             bm_tensor_t* outs, int out_num) {
      (void)in_num;
      std::string net(name);
      if (net == "qwen36_lm_head" && out_num >= 6) {
        if (auto* v = static_cast<float*>(fake_bm::host_ptr(outs[4].device_mem.u.device.device_addr))) {
          v[0] = 5.0f; v[1] = 1.0f; v[2] = 1.0f; v[3] = 1.0f;
        }
        if (auto* idx = static_cast<int32_t*>(fake_bm::host_ptr(outs[5].device_mem.u.device.device_addr))) {
          idx[0] = 7; idx[1] = 0; idx[2] = 0; idx[3] = 0;
        }
      } else if (net == "qwen36_pf_fa") {
        ++fa_launches;
        const int mq = ins[0].shape.dims[1];
        const int mk = ins[1].shape.dims[1];
        last_fa_mq = mq;
        last_fa_mk = mk;
        if (mq < 64 && int64_t(mk) > int64_t(mq) * 4160LL) {
          ++unsafe_fa_launches;
        }
        if (mq > 4) {
          if (const auto* qp = static_cast<const uint16_t*>(fake_bm::host_ptr(ins[0].device_mem.u.device.device_addr))) {
            for (int r = 4; r < mq; ++r) {
              if (qp[size_t(r) * 4096u] == 0x7FC0u) q_pad_clean = false;
            }
          }
          if (const auto* mp = static_cast<const uint16_t*>(fake_bm::host_ptr(ins[3].device_mem.u.device.device_addr))) {
            const uint16_t bf_neg = f32_to_bf16(-10000.0f);
            for (int r = 4; r < mq; ++r) {
              const uint16_t* row = mp + size_t(r) * mk;
              if (row[0] != 0u || row[1] != bf_neg) mask_pad_clean = false;
            }
          }
        }
      } else if (net.find("_mid") != std::string::npos && out_num >= 4) {
        const int L = outs[2].shape.dims[1];
        if (auto* idx = static_cast<int32_t*>(fake_bm::host_ptr(outs[2].device_mem.u.device.device_addr))) {
          for (int i = 0; i < L * 8; ++i) idx[i] = i % 8;
        }
        if (auto* w = static_cast<float*>(fake_bm::host_ptr(outs[3].device_mem.u.device.device_addr))) {
          for (int i = 0; i < L * 8; ++i) w[i] = 0.125f;
        }
      }
    };

    void* h = cv_q36m_open(bmodel_path.c_str(), 0, 127, 131072);
    CHECK(h != nullptr, label);
    if (h) {
      int next_tok = -1;
      CHECK(restore_at_len(h, target_len), label);
      CHECK(cv_q36m_append(h, suffix, suffix_len, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr),
            label);
      CHECK(cv_q36m_length(h) == target_len + suffix_len &&
                fa_launches == exp_launches && last_fa_mk == exp_mk && last_fa_mq == exp_mq,
            label);
      cv_q36m_close(h);
      CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(),
            "0 leaked ION allocs after tier");
    }
  };

  int32_t suffix9[9] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
  int32_t suffix4[4] = {1, 2, 3, 4};

  run_tier(16300, suffix4, 4, 10, 16640, 4,  "16K suffix uses safe mq=4 mk=16640");
  run_tier(24500, suffix4, 4, 10, 24832, 16, "24K suffix promotes unsafe mq=4 to safe mq=16");
  run_tier(32604, suffix9, 9, 20, 33024, 16, "32K exact MYS-3502 suffix promotes mq=4 to mq=16");
  run_tier(49000, suffix4, 4, 10, 49408, 16, "48K suffix promotes unsafe mq=4 to safe mq=16");
  run_tier(65175, suffix9, 9, 20, 65792, 16, "64K suffix promotes unsafe mq=4 to safe mq=16");
  run_tier(98500, suffix4, 4, 10, 98560, 64, "96K suffix skips mq=4 & mq=16, promotes to mq=64");

  CHECK(unsafe_fa_launches == 0, "zero asymmetric multi-group pf_fa launches across 16K..96K");
  CHECK(q_pad_clean, "pf_q_buf padding rows clean of 0x7FC0 NaN poison");
  CHECK(mask_pad_clean, "pf_fa_mask padding rows attend strictly to kv[0]");

  fake_bm::poison_alloc_u16 = 0;
  std::remove((std::string(dir) + "/embed_w8.bin").c_str());
  std::remove((std::string(dir) + "/model.bmodel").c_str());
  rmdir(dir);
  unsetenv("CV_Q36M_EMBED_MEM");
  unsetenv("CV_Q36M_PACKED_SCALES");
  unsetenv("CV_Q36M_MOE_SYNC_LAUNCH");
}

void test_vit_guard_and_fault_isolation() {
  // 1) Pure helper boundary tests: C906 map_to_kaddr() ceiling [0x1000000000, 0x1800000000)
  CHECK(cv84x6_vit::addr_in_c906_mapped_ddr(0x10000000ULL, 4096ULL), "low synthetic test addr allowed");
  CHECK(cv84x6_vit::addr_in_c906_mapped_ddr(0x1090000000ULL, 0x770000000ULL), "exact 29.75 GiB [0x1090000000..0x1800000000) allowed");
  CHECK(cv84x6_vit::addr_in_c906_mapped_ddr(0x17FFFFF000ULL, 4096ULL), "last mapped page before 0x1800000000 allowed");
  CHECK(!cv84x6_vit::addr_in_c906_mapped_ddr(0x17FFFFF000ULL, 8192ULL), "straddling 0x1800000000 rejected");
  CHECK(!cv84x6_vit::addr_in_c906_mapped_ddr(0x1800000000ULL, 4096ULL), "top-256 MiB blind spot 0x1800000000 rejected");
  CHECK(!cv84x6_vit::addr_in_c906_mapped_ddr(0x180F000000ULL, 4096ULL), "0x180F000000 rejected");

  // 2) C906 crash flag & mbox_info parser tests (replaying exact 10160 crash snapshot)
  CHECK(!cv84x6_vit::is_c906_crash_flag(0xAA550036u), "normal running_flag 0xAA550036 not a crash");
  CHECK(!cv84x6_vit::is_c906_crash_flag(0xAA55040Au), "idle running_flag 0xAA55040A not a crash");
  CHECK(cv84x6_vit::is_c906_crash_flag(0xAA0B0036u), "0xAA0B0036 SIGSEGV detected");
  CHECK(cv84x6_vit::is_c906_crash_flag(0xAA070036u), "0xAA070036 SIGBUS detected");
  {
    const std::string clean_txt =
        "mbox: started=1 degraded=0 deferred=0 fails=0 irqs=0 irq=123 submodule_irq=-1\n"
        "  core0: seq=10 ack=10 core_id=0 buffer_size=2092928 recv=10 proc=10 running=0xaa55040a api=0x90000003 result=0\n"
        "  core1: seq=10 ack=10 core_id=1 buffer_size=2092928 recv=10 proc=10 running=0xaa55040a api=0x90000003 result=0\n";
    auto hc = cv84x6_vit::parse_mbox_info_text(clean_txt);
    CHECK(hc.available && !hc.degraded && hc.fails == 0 && hc.crashed_core_mask == 0, "clean mbox_info parsed");
    const std::string segv_txt =
        "mbox: started=1 degraded=0 deferred=0 fails=1 irqs=0 irq=123 submodule_irq=-1\n"
        "  core0: seq=11 ack=10 core_id=0 running=0xaa550036 api=0x90000003 result=0\n"
        "  core1: seq=11 ack=10 core_id=1 running=0xaa0b0036 api=0x90000003 result=0\n"
        "  core2: seq=11 ack=10 core_id=2 running=0xaa550036 api=0x90000003 result=0\n"
        "  core3: seq=11 ack=10 core_id=3 running=0xaa0b0036 api=0x90000003 result=0\n";
    auto hs = cv84x6_vit::parse_mbox_info_text(segv_txt);
    CHECK(hs.available && !hs.degraded && hs.fails == 1 && hs.crashed_core_mask == ((1u << 1) | (1u << 3)),
          "10160 Core 1 & Core 3 SIGSEGV mbox_info parsed");
  }

  // 3) End-to-end engine fault-isolation tests via fake_bm
  constexpr int kVocab = 128;
  constexpr int kHidden = 2048;
  char tmpl[] = "/tmp/q36m_vitguard_XXXXXX";
  char* dir = mkdtemp(tmpl);
  CHECK(dir != nullptr, "mkdtemp vitguard");
  if (!dir) return;
  const std::string bmodel_path = write_temp_embed_w8(dir, kVocab, kHidden);
  const std::string mbox_path = std::string(dir) + "/mbox_info";

  auto run_vit_fault_case = [&](const char* label, int mode) {
    // mode 0: silent timeout (vit returns true without writing output -> sentinel untouched)
    // mode 1: post-launch mbox SIGSEGV (vit writes output, but mbox_info flips to Core 1/3 0xAA0B0036 & fails=1)
    // mode 2: invalid output shape (vit corrupts out0.shape.num_dims = 0)
    {
      std::ofstream ofs(mbox_path, std::ios::binary | std::ios::trunc);
      ofs << "mbox: started=1 degraded=0 deferred=0 fails=0 irqs=0 irq=123 submodule_irq=-1\n"
          << "  core0: seq=10 ack=10 core_id=0 running=0xaa55040a api=0x90000003 result=0\n"
          << "  core1: seq=10 ack=10 core_id=1 running=0xaa55040a api=0x90000003 result=0\n"
          << "  core2: seq=10 ack=10 core_id=2 running=0xaa55040a api=0x90000003 result=0\n"
          << "  core3: seq=10 ack=10 core_id=3 running=0xaa55040a api=0x90000003 result=0\n";
    }
    setenv("CV_BMTPU_MBOX_INFO_PATH", mbox_path.c_str(), 1);
    setenv("CV_Q36M_EMBED_MEM", "mmap", 1);
    setenv("CV_Q36M_PACKED_SCALES", "host", 1);

    fake_bm::reset();
    FakeNetHolder holder;
    populate_qwen36_moe_fused4_nets(holder, {256, 512}, kVocab, /*with_vit=*/true);

    int total_launches = 0;
    fake_bm::on_launch = [&](const std::string& net, const bm_tensor_t*, int,
                             bm_tensor_t* outs, int out_num) {
      ++total_launches;
      if (net == "vit" && out_num > 0) {
        if (mode == 0) {
          // Simulate Bmruntime::launch_ir() + bmdrv_thread_sync_api() silently swallowing -ETIMEDOUT:
          // undo fake_bm's default 4-byte output stamp so the 0x7FC1 sentinel remains untouched.
          if (void* p = fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr)) {
            std::fill_n(static_cast<uint16_t*>(p), 32, uint16_t(0x7FC1u));
          }
          return;
        }
        if (mode == 1) {
          if (void* p = fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr)) {
            auto* u = static_cast<uint16_t*>(p);
            for (int i = 0; i < 4 * kHidden; ++i) u[i] = f32_to_bf16(0.25f);
          }
          std::ofstream ofs(mbox_path, std::ios::binary | std::ios::trunc);
          ofs << "mbox: started=1 degraded=0 deferred=0 fails=1 irqs=0 irq=123 submodule_irq=-1\n"
              << "  core0: seq=11 ack=10 core_id=0 running=0xaa550036 api=0x90000003 result=0\n"
              << "  core1: seq=11 ack=10 core_id=1 running=0xaa0b0036 api=0x90000003 result=0\n"
              << "  core2: seq=11 ack=10 core_id=2 running=0xaa550036 api=0x90000003 result=0\n"
              << "  core3: seq=11 ack=10 core_id=3 running=0xaa0b0036 api=0x90000003 result=0\n";
          return;
        }
        if (mode == 2) {
          if (void* p = fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr)) {
            auto* u = static_cast<uint16_t*>(p);
            for (int i = 0; i < 4 * kHidden; ++i) u[i] = f32_to_bf16(0.25f);
          }
          outs[0].shape.num_dims = 0;
        }
      }
    };

    void* h = cv_q36m_open(bmodel_path.c_str(), 0, 127, 512);
    CHECK(h != nullptr, (std::string(label) + ": open").c_str());
    if (h) {
      const int np = 16;
      std::vector<float> px(size_t(np) * 1536, 0.1f);
      std::vector<int32_t> pid(size_t(np) * 2, 0);
      std::vector<int32_t> pidx(size_t(np) * 4, 0);
      std::vector<float> pw(size_t(np) * 4, 0.25f);
      std::vector<uint16_t> vout(size_t(np / 4) * kHidden, 0);

      bool ok_vit = cv_q36m_vit(h, np, px.data(), pid.data(), pidx.data(), pw.data(), vout.data());
      CHECK(!ok_vit, (std::string(label) + ": run_vit must fail").c_str());
      const std::string err = cv_q36m_last_error();
      if (mode == 1) {
        CHECK(err.find("core1=0xaa0b0036") != std::string::npos &&
                  err.find("core3=0xaa0b0036") != std::string::npos,
              "mode1 error names crashed Core 1 & Core 3 flags");
      }
      const int launches_after_vit = total_launches;
      int32_t tok = 5;
      int next_tok = -1;
      bool ok_app = cv_q36m_append(h, &tok, 1, nullptr, 0, nullptr, nullptr, nullptr, &next_tok, nullptr);
      CHECK(!ok_app, (std::string(label) + ": follow-on append must fail while fault latched").c_str());
      CHECK(total_launches == launches_after_vit,
            (std::string(label) + ": 0 follow-on TPU launches after vit fault").c_str());
      bool ok_vit2 = cv_q36m_vit(h, np, px.data(), pid.data(), pidx.data(), pw.data(), vout.data());
      CHECK(!ok_vit2 && total_launches == launches_after_vit,
            (std::string(label) + ": follow-on vit blocked with 0 TPU launches").c_str());
      cv_q36m_close(h);
    }
    unsetenv("CV_BMTPU_MBOX_INFO_PATH");
    unsetenv("CV_Q36M_EMBED_MEM");
    unsetenv("CV_Q36M_PACKED_SCALES");
  };

  run_vit_fault_case("vit_silent_timeout_sentinel", 0);
  run_vit_fault_case("vit_mbox_c906_sigsegv", 1);
  run_vit_fault_case("vit_invalid_out_shape", 2);

  std::remove(mbox_path.c_str());
  std::remove((std::string(dir) + "/embed_w8.bin").c_str());
  std::remove((std::string(dir) + "/model.bmodel").c_str());
  rmdir(dir);
}

void test_static_multi_bucket_vit() {
  // 1) Pure helper tests: bucket selection, BF16/F32 packing, zero-padding, mask boundary, output crop
  {
    cv84x6_vit::StaticVitSpec spec{};
    spec.is_static = true;
    spec.max_patches = 2304;
    spec.patch_dim = 8;
    spec.out_hidden = 4;
    spec.px_dtype = BM_BFLOAT16;
    spec.pw_dtype = BM_BFLOAT16;
    spec.mask_dtype = BM_BFLOAT16;
    spec.out_dtype = BM_BFLOAT16;
    spec.buckets = {{256, 5}, {576, 4}, {768, 3}, {1024, 2}, {1536, 1}, {2304, 0}};

    int bk = 0;
    CHECK(spec.select_stage(196, &bk) == 5 && bk == 256, "196 patches -> bucket 256 (stage 5)");
    CHECK(spec.select_stage(576, &bk) == 4 && bk == 576, "576 patches -> bucket 576 (stage 4)");
    CHECK(spec.select_stage(768, &bk) == 3 && bk == 768, "768 patches -> bucket 768 (stage 3)");
    CHECK(spec.select_stage(1296, &bk) == 1 && bk == 1536, "1296 patches -> bucket 1536 (stage 1)");
    CHECK(spec.select_stage(2160, &bk) == 0 && bk == 2304, "2160 patches -> bucket 2304 (stage 0)");
    CHECK(spec.select_stage(2304, &bk) == 0 && bk == 2304, "2304 patches -> bucket 2304 (stage 0)");
    CHECK(spec.select_stage(0, &bk) == -1 && spec.select_stage(2308, &bk) == -1 &&
              spec.select_stage(198, &bk) == -1,
          "invalid patch counts rejected");

    std::vector<float> px(196u * 8u, 1.25f);
    std::vector<int32_t> pid(196u * 2u, 7);
    std::vector<int32_t> pidx(196u * 4u, 11);
    std::vector<float> pw(196u * 4u, 0.25f);
    cv84x6_vit::StaticVitPackedHost packed{};
    CHECK(cv84x6_vit::pack_static_vit_inputs(spec, 256, 196, px.data(), pid.data(), pidx.data(),
                                             pw.data(), &packed),
          "pack_static_vit_inputs BF16 ok");
    const auto* px_u16 = reinterpret_cast<const uint16_t*>(packed.px_bytes.data());
    const auto* pw_u16 = reinterpret_cast<const uint16_t*>(packed.pw_bytes.data());
    const auto* mk_u16 = reinterpret_cast<const uint16_t*>(packed.mask_bytes.data());
    const uint16_t neg_bf16 = cv84x6_vit::f32_to_bf16_rne(-10000.0f);
    CHECK(px_u16[0] == f32_to_bf16(1.25f) && px_u16[195u * 8u + 7u] == f32_to_bf16(1.25f) &&
              px_u16[196u * 8u] == 0u && px_u16[255u * 8u + 7u] == 0u,
          "BF16 pixel valid/pad boundary exact");
    CHECK(packed.pid[195u * 2u] == 7 && packed.pid[196u * 2u] == 0 && packed.pid[255u * 2u + 1u] == 0,
          "pos_ids zero-padded");
    CHECK(packed.pidx[195u * 4u] == 11 && packed.pidx[196u * 4u] == 0 && packed.pidx[255u * 4u + 3u] == 0,
          "pos_idx zero-padded");
    CHECK(pw_u16[195u * 4u] == f32_to_bf16(0.25f) && pw_u16[196u * 4u] == 0u && pw_u16[255u * 4u + 3u] == 0u,
          "pos_weight zero-padded");
    CHECK(mk_u16[0] == 0u && mk_u16[195] == 0u && mk_u16[196] == neg_bf16 && mk_u16[255] == neg_bf16,
          "BF16 attention_mask boundary exact");
  }

  // 2) Full Qwen36MoeEngine with static 6-bucket 5-input BF16 ViT (descending stage order)
  char tmpl[] = "/tmp/q36m_staticvit_XXXXXX";
  char* dir = mkdtemp(tmpl);
  CHECK(dir != nullptr, "mkdtemp staticvit");
  const int kVocab = 256;
  const std::string bmodel_path = write_temp_embed_w8(dir, kVocab, 2048);

  fake_bm::reset();
  fake_bm::poison_alloc_u16 = 0x7FC0u;  // Simulate recycled 0x7FC0 NaN ION pages
  FakeNetHolder holder;
  populate_qwen36_moe_fused4_nets(holder, {256, 512}, kVocab, /*with_vit=*/false);
  // Register 6-bucket static BF16 ViT in descending order (matching compiled BModel)
  {
    const std::vector<int> desc_buckets = {2304, 1536, 1024, 768, 576, 256};
    std::vector<std::vector<std::vector<int>>> vins, vouts;
    for (int N : desc_buckets) {
      vins.push_back({{N, 16}, {N, 2}, {N, 4}, {N, 4, 1}, {1, 1, 1, N}});
      vouts.push_back({{N / 4, 2048}});
    }
    holder.add_multi("vit", vins,
                     {BM_BFLOAT16, BM_INT32, BM_INT32, BM_BFLOAT16, BM_BFLOAT16},
                     vouts, {BM_BFLOAT16});
  }

  int expected_bucket = 0;
  int expected_valid = 0;
  int static_vit_launches = 0;
  bool launch_checks_ok = true;
  const uint16_t neg_bf16 = cv84x6_vit::f32_to_bf16_rne(-10000.0f);

  fake_bm::on_launch = [&](const std::string& net, const bm_tensor_t* ins, int in_num,
                           bm_tensor_t* outs, int out_num) {
    if (net == "vit") {
      ++static_vit_launches;
      if (in_num != 5 || out_num != 1) {
        launch_checks_ok = false;
        return;
      }
      const int N = ins[0].shape.dims[0];
      if (N != expected_bucket || ins[4].shape.num_dims != 4 || ins[4].shape.dims[3] != N ||
          outs[0].shape.dims[0] != N / 4 || outs[0].shape.dims[1] != 2048) {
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
      // Verify padded rows [expected_valid, N) are strictly zeroed and masked with -10000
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
      // Write distinct per-row markers for valid rows and NaN for padded rows
      auto* dst = static_cast<uint16_t*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
      if (dst) {
        const int valid_m = expected_valid / 4;
        for (int r = 0; r < N / 4; ++r) {
          const uint16_t val = (r < valid_m) ? f32_to_bf16(float((r % 32) + 1)) : 0x7FC0u;
          for (int c = 0; c < 2048; ++c) dst[size_t(r) * 2048u + size_t(c)] = val;
        }
      }
    }
  };

  setenv("CV_Q36M_EMBED_MEM", "mmap", 1);
  setenv("CV_Q36M_PACKED_SCALES", "host", 1);
  void* h = cv_q36m_open(bmodel_path.c_str(), 0, 127, 512);
  CHECK(h != nullptr, "static-vit engine loaded");
  if (h) {
    CHECK(cv_q36m_has_vision(h) == 1 && cv_q36m_vit_max_patches(h) == 2304,
          "static vit detected with max_patches=2304");
    // Run large bucket BEFORE small bucket to prove zero stale residue in padded tail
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
      std::vector<uint16_t> out(size_t(tc.first / 4) * 2048u, 0u);
      CHECK(cv_q36m_vit(h, tc.first, px.data(), pid.data(), pidx.data(), pw.data(), out.data()),
            ("static vit launch np=" + std::to_string(tc.first)).c_str());
      const int valid_m = tc.first / 4;
      CHECK(out[0] == f32_to_bf16(1.0f) &&
                out[size_t(valid_m - 1) * 2048u] == f32_to_bf16(float(((valid_m - 1) % 32) + 1)),
            ("static vit output cropped accurately np=" + std::to_string(tc.first)).c_str());
    }
    CHECK(static_vit_launches == 6 && launch_checks_ok,
          "all 6 static multi-bucket launches verified clean with zero pad contamination");
    cv_q36m_close(h);
  }
  unsetenv("CV_Q36M_EMBED_MEM");
  unsetenv("CV_Q36M_PACKED_SCALES");
  std::remove((std::string(dir) + "/embed_w8.bin").c_str());
  std::remove((std::string(dir) + "/model.bmodel").c_str());
  rmdir(dir);
}

}  // namespace

int main() {
  test_cpu_helpers();
  test_engine_full_lifecycle("mmap", "host", "mmap+host_scales");
  test_engine_full_lifecycle("host", "ion", "host+ion_scales");
  test_long_context_pf_fa_safety();
  test_vit_guard_and_fault_isolation();
  test_static_multi_bucket_vit();
  std::printf("test_qwen36_moe_fast_engine: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
