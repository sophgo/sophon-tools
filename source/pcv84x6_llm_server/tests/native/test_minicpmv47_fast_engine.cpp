// Host-side unit tests for MiniCPM-V-4.7-35B-A3B 4-core static fused engine (cv_mc47_*).
// Verifies 101-net discovery, single-burst 12-launch zero-mid-sync decode, batched static
// prefill (GDN + causal FA + 18-IO 4x MoE + row gather + res add), static multi-bucket
// 16x/4x ViT row-by-row padding & masks, lazy KV growth + NaN immunity, multi-slot
// concurrent sessions, Host-RAM snapshot/restore, and zero ION leaks.

#include "bf16_fixture.h"
#include "fake_bm.h"
#include "minicpmv47_fast_engine.h"
#include "qwen4_cpu_ops.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace cv84x6::q4cpu;

namespace {

int g_pass = 0;
int g_fail = 0;

#define CHECK(cond, msg)                                                           \
  do {                                                                             \
    if (cond) {                                                                    \
      ++g_pass;                                                                    \
    } else {                                                                       \
      ++g_fail;                                                                    \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);         \
    }                                                                              \
  } while (0)

struct FakeNetHolder {
  struct MultiStageBuf {
    std::vector<bm_stage_info_t> stages;
    std::vector<std::vector<bm_shape_t>> in_shapes;
    std::vector<std::vector<bm_shape_t>> out_shapes;
  };
  std::vector<std::unique_ptr<fake_bm::FakeNet>> owned;
  std::vector<std::unique_ptr<MultiStageBuf>> ms_owned;
  std::vector<std::string> coeff_paths;

  void add(const std::string& name,
           const std::vector<std::vector<int>>& in_shapes,
           const std::vector<bm_data_type_t>& in_dtypes,
           const std::vector<std::vector<int>>& out_shapes,
           const std::vector<bm_data_type_t>& out_dtypes) {
    add_multi(name, {in_shapes}, in_dtypes, {out_shapes}, out_dtypes);
  }

  void add_multi(const std::string& name,
                 const std::vector<std::vector<std::vector<int>>>& stage_in_shapes,
                 const std::vector<bm_data_type_t>& in_dtypes,
                 const std::vector<std::vector<std::vector<int>>>& stage_out_shapes,
                 const std::vector<bm_data_type_t>& out_dtypes) {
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
    fake_bm::nets.push_back(n.get());
    owned.push_back(std::move(n));
    ms_owned.push_back(std::move(ms));
  }

  ~FakeNetHolder() {
    fake_bm::nets.clear();
    fake_bm::coeff_infos.clear();
  }
};

void write_synthetic_embed_w8(const std::string& path, uint32_t vocab_size) {
  EmbedW8Header hdr{};
  hdr.magic = kEmbedW8Magic;
  hdr.version = kEmbedW8Version;
  hdr.vocab_size = vocab_size;
  hdr.hidden_size = 2048;
  hdr.group_size = 128;
  hdr.row_stride = 2048 + 32;
  hdr.data_offset = kEmbedW8HeaderBytes;
  std::ofstream f(path, std::ios::binary);
  f.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
  std::vector<uint8_t> row(hdr.row_stride, 0);
  // Set fp16 scale=1.0 (0x3C00) for all 16 groups
  const uint16_t one_f16 = 0x3C00u;
  for (int g = 0; g < 16; ++g) std::memcpy(row.data() + 2048 + g * 2, &one_f16, 2);
  for (uint32_t v = 0; v < vocab_size; ++v) {
    row[0] = static_cast<uint8_t>(static_cast<int8_t>((v % 120) + 1));
    f.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
  }
}

void populate_101_minicpmv47_nets(FakeNetHolder& h, std::vector<bm_device_mem_t>& coeff_mems) {
  const std::vector<int> wins = {64, 256, 1024, 4096};
  const std::vector<int> pf_lens = {4, 16, 64};
  const std::vector<int> gdn_lens = {4, 16, 64};
  const std::vector<std::pair<int, int>> fa_cfgs = {{4, 256}, {16, 256}, {64, 256}, {64, 4096}};
  const std::vector<int> exp_lens = {16, 32, 64};
  const std::vector<int> rg_lens = {512, 1024};
  const std::vector<int> vit_buckets = {512, 256};

  // Shift head (7 in, 5 out)
  h.add("minicpmv47_shift_head",
        {{1, 1, 2048}, {3, 4, 8192}, {1, 32, 128, 128}, {1, 32, 128, 128}, {1, 32, 128, 128},
         {1, 1, 1, 64}, {1, 1, 1, 64}},
        std::vector<bm_data_type_t>(7, BM_BFLOAT16),
        {{1, 1, 2048}, {3, 4, 8192}, {1, 1, 8192}, {1, 1, 2, 256}, {1, 1, 2, 256}},
        std::vector<bm_data_type_t>(5, BM_BFLOAT16));

  // Shift stages 0..8 (11 in, 5 out, multi-window)
  for (int s = 0; s < 9; ++s) {
    std::vector<std::vector<std::vector<int>>> sins, souts;
    for (int w : wins) {
      sins.push_back({{1, 1, 2048}, {1, 1, 8192}, {1, w, 2, 256}, {1, w, 2, 256}, {1, 1, 1, w},
                      {3, 4, 8192}, {1, 32, 128, 128}, {1, 32, 128, 128}, {1, 32, 128, 128},
                      {1, 1, 1, 64}, {1, 1, 1, 64}});
      souts.push_back({{1, 1, 2048}, {3, 4, 8192}, {1, 1, 8192}, {1, 1, 2, 256}, {1, 1, 2, 256}});
    }
    h.add_multi("minicpmv47_shift_stage_" + std::to_string(s), sins,
                std::vector<bm_data_type_t>(11, BM_BFLOAT16), souts,
                std::vector<bm_data_type_t>(5, BM_BFLOAT16));
  }

  // Shift tail (5 in, 1 out, multi-window)
  {
    std::vector<std::vector<std::vector<int>>> sins, souts;
    for (int w : wins) {
      sins.push_back({{1, 1, 2048}, {1, 1, 8192}, {1, w, 2, 256}, {1, w, 2, 256}, {1, 1, 1, w}});
      souts.push_back({{1, 1, 2048}});
    }
    h.add_multi("minicpmv47_shift_tail", sins, std::vector<bm_data_type_t>(5, BM_BFLOAT16),
                souts, {BM_BFLOAT16});
  }

  // LM head (4x62080 + am_val f32 + am_idx i32)
  h.add("minicpmv47_lm_head", {{1, 1, 2048}}, {BM_BFLOAT16},
        {{1, 62080}, {1, 62080}, {1, 62080}, {1, 62080}, {1, 4}, {1, 4}},
        {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32, BM_INT32});

  // 80 Prefill per-layer nets (`pf_L{0..39}_{pre,mid}`)
  for (int lid = 0; lid < 40; ++lid) {
    const bool is_fa = ((lid % 4) == 3);
    std::vector<std::vector<std::vector<int>>> pin, pout, min, mout;
    for (int L : pf_lens) {
      if (is_fa) {
        pin.push_back({{1, L, 2048}, {1, L, 1, 64}, {1, L, 1, 64}});
        pout.push_back({{1, L, 16, 256}, {1, L, 2, 256}, {1, L, 2, 256}, {1, L, 4096}});
        min.push_back({{1, L, 2048}, {1, L, 4096}, {1, L, 4096}});
      } else {
        pin.push_back({{1, L, 2048}, {1, 4, 8192}});
        pout.push_back({{1, L, 16, 128}, {1, L, 16, 128}, {1, L, 32, 128}, {1, L, 32},
                        {1, L, 32}, {1, L, 4096}, {1, 4, 8192}});
        min.push_back({{1, L, 2048}, {1, L, 32, 128}, {1, L, 4096}});
      }
      mout.push_back({{1, L, 2048}, {1, L, 2048}, {1, L, 8}, {1, L, 8}});
    }
    h.add_multi("minicpmv47_pf_L" + std::to_string(lid) + "_pre", pin,
                std::vector<bm_data_type_t>(is_fa ? 3 : 2, BM_BFLOAT16), pout,
                std::vector<bm_data_type_t>(is_fa ? 4 : 7, BM_BFLOAT16));
    h.add_multi("minicpmv47_pf_L" + std::to_string(lid) + "_mid", min,
                std::vector<bm_data_type_t>(3, BM_BFLOAT16), mout,
                {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32});
  }

  // Shared weight-free helpers
  {
    std::vector<std::vector<std::vector<int>>> sins, souts;
    for (int L : gdn_lens) {
      const int C = (L <= 16) ? L : 64;
      const int steps = (C == 4) ? 2 : (C == 16 ? 4 : 6);
      sins.push_back({{1, L, 16, 128}, {1, L, 16, 128}, {1, L, 32, 128}, {1, L, 32}, {1, L, 32},
                      {1, 32, 128, 128}, {C, C}, {C, C}, {steps, C, C}, {C, C}});
      souts.push_back({{1, L, 32, 128}, {1, 32, 128, 128}});
    }
    h.add_multi("minicpmv47_pf_gdn", sins, std::vector<bm_data_type_t>(10, BM_BFLOAT16),
                souts, {BM_BFLOAT16, BM_BFLOAT16});
  }
  {
    std::vector<std::vector<std::vector<int>>> sins, souts;
    for (int L : pf_lens) {
      sins.push_back({{1, L, 2048}, {1, L, 2048}});
      souts.push_back({{1, L, 2048}});
    }
    h.add_multi("minicpmv47_pf_res_add", sins, {BM_BFLOAT16, BM_BFLOAT16}, souts, {BM_BFLOAT16});
  }
  {
    std::vector<std::vector<std::vector<int>>> sins, souts;
    for (auto cfg : fa_cfgs) {
      sins.push_back({{1, cfg.first, 16, 256}, {1, cfg.second, 2, 256}, {1, cfg.second, 2, 256},
                      {1, 1, cfg.first, cfg.second}});
      souts.push_back({{1, cfg.first, 4096}});
    }
    h.add_multi("minicpmv47_pf_fa", sins, std::vector<bm_data_type_t>(4, BM_BFLOAT16),
                souts, {BM_BFLOAT16});
  }
  for (int cnt : {1, 2, 4}) {
    std::string suffix = (cnt == 1) ? "" : ("_" + std::to_string(cnt) + "x");
    std::vector<std::vector<std::vector<int>>> sins, souts;
    std::vector<bm_data_type_t> idt = {BM_BFLOAT16};
    for (int k = 0; k < cnt; ++k) {
      idt.push_back(BM_UINT8);
      idt.push_back(BM_UINT8);
      idt.push_back(BM_UINT8);
      idt.push_back(BM_BFLOAT16);
    }
    for (int M : exp_lens) {
      std::vector<std::vector<int>> st_in = {{cnt, M, 2048}};
      for (int k = 0; k < cnt; ++k) {
        st_in.push_back({512, 1024});
        st_in.push_back({512, 1024});
        st_in.push_back({2048, 256});
        st_in.push_back({3, 16384});
      }
      sins.push_back(st_in);
      souts.push_back({{cnt, M, 2048}});
    }
    h.add_multi("minicpmv47_pf_expert_mlp" + suffix, sins, idt, souts, {BM_BFLOAT16});
  }
  {
    std::vector<std::vector<std::vector<int>>> sins, souts;
    for (int R : rg_lens) {
      sins.push_back({{64, 2048}, {R}});
      souts.push_back({{R, 2048}});
    }
    h.add_multi("minicpmv47_pf_row_gather", sins, {BM_BFLOAT16, BM_INT32}, souts, {BM_BFLOAT16});
  }

  // ViT 16x & 4x
  {
    std::vector<std::vector<std::vector<int>>> sins16, souts16, sins4, souts4;
    for (int N : vit_buckets) {
      sins16.push_back({{1, 3, 14, N * 14}, {N}, {N / 4}, {1, 1, 1, N}, {N}, {1, 1, 1, N / 4}});
      souts16.push_back({{N / 16, 2048}});
      sins4.push_back({{1, 3, 14, N * 14}, {N}, {N}, {1, 1, 1, N}});
      souts4.push_back({{N / 4, 2048}});
    }
    h.add_multi("minicpmv47_vit_16x", sins16,
                {BM_BFLOAT16, BM_INT32, BM_INT32, BM_FLOAT32, BM_INT32, BM_FLOAT32},
                souts16, {BM_BFLOAT16});
    h.add_multi("minicpmv47_vit_4x", sins4,
                {BM_BFLOAT16, BM_INT32, BM_INT32, BM_FLOAT32},
                souts4, {BM_BFLOAT16});
  }

  // Register shared dummy expert coeff buffers (256 experts: scales are 4 MiB each)
  bm_handle_t dummy_dev = nullptr;
  bm_dev_request(&dummy_dev, 0);
  bm_device_mem_t dummy_scale{};
  bm_malloc_device_byte(dummy_dev, &dummy_scale, 256u * 8192u * 2u);
  coeff_mems.push_back(dummy_scale);
  bm_dev_free(dummy_dev);

  auto add_coeffs = [&](const std::string& net_name, int n_layers) {
    std::vector<bm_coeff_info_t>& vec = fake_bm::coeff_infos[net_name];
    const uint64_t dummy_w_addr = 0x100000000ULL;
    auto push_c = [&](const char* p, bm_device_mem_t mem) {
      bm_coeff_info_t c{};
      std::strncpy(c.path, p, sizeof(c.path) - 1);
      c.device_mem = mem;
      vec.push_back(c);
    };
    for (int l = 0; l < n_layers; ++l) {
      push_c("tpu.Mlp.1", bm_mem_from_device(dummy_w_addr, 256u * 512u * 1024u));
      push_c("tpu.Mlp.2", dummy_scale);
      push_c("tpu.Mlp.5", bm_mem_from_device(dummy_w_addr, 256u * 512u * 1024u));
      push_c("tpu.Mlp.6", dummy_scale);
      push_c("tpu.Mlp.9", bm_mem_from_device(dummy_w_addr, 256u * 2048u * 256u));
      push_c("tpu.Mlp.10", dummy_scale);
    }
  };
  add_coeffs("minicpmv47_shift_head", 3);
  for (int s = 0; s < 9; ++s) add_coeffs("minicpmv47_shift_stage_" + std::to_string(s), 4);
  add_coeffs("minicpmv47_shift_tail", 1);
}

void add_batch_graphs(FakeNetHolder& h) {
  using Shapes = std::vector<std::vector<int>>;
  using Types = std::vector<bm_data_type_t>;
  auto bf = [](size_t n) { return Types(n, BM_BFLOAT16); };
  std::vector<Shapes> keys, contexts;
  for (int w : {64, 256, 1024, 4096}) {
    keys.push_back({{1,1,16,256},{1,w,2,256},{1,w,2,256},{1,1,1,w}});
    contexts.push_back({{1,1,4096}});
  }
  h.add_multi("minicpmv47_cb_fa", keys, bf(4), contexts, bf(1));
  for (int b : {2,4}) {
    auto suffix = "_b"+std::to_string(b);
    h.add("minicpmv47_cb_lm"+suffix, {{1,b,2048}}, bf(1),
          {{b,62080},{b,62080},{b,62080},{b,62080},{b,4},{b,4}},
          {BM_BFLOAT16,BM_BFLOAT16,BM_BFLOAT16,BM_BFLOAT16,BM_FLOAT32,BM_INT32});
    for (int lid = 0; lid < 40; ++lid) {
      auto name = "minicpmv47_cb_L"+std::to_string(lid);
      Shapes in = {{1,b,2048}}, out = {{1,b,2048},{1,b,8}};
      if (lid%4 == 3) {
        Shapes pre = {{1,b,16,256},{1,b,4096}};
        pre.resize(2+2*b,{1,1,2,256});
        h.add(name+"_pre"+suffix,{{1,b,2048},{1,b,1,64},{1,b,1,64}},bf(3),pre,bf(pre.size()));
        in.insert(in.end(),{{1,b,4096},{1,b,4096}});
      } else {
        for (int i=0;i<b;++i) {
          in.insert(in.end(),{{1,4,8192},{1,32,128,128}});
          out.push_back({1,4,8192});
        }
      }
      auto types=bf(out.size());
      h.add(name+suffix,in,bf(in.size()),out,types);
    }
  }
}

void test_full_engine_lifecycle_decode_prefill_vit_slots_snapshot() {
  char tmpl[] = "/tmp/mc47_ut_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for mc47 test");
  if (!tdir) return;
  const std::string dir(tdir);
  const std::string emb_path = dir + "/embed_w8.bin";
  const std::string bm_path = dir + "/minicpm.bmodel";
  write_synthetic_embed_w8(emb_path, 4096);
  {
    std::ofstream f(bm_path);
    f << "stub";
  }

  ::setenv("CV_MC47_PACKED_SCALES", "host", 1);
  fake_bm::reset();
  FakeNetHolder nets;
  std::vector<bm_device_mem_t> coeff_mems;
  populate_101_minicpmv47_nets(nets, coeff_mems);

  // Hook launches to verify exact decode burst, ViT row-by-row padding, and deterministic ArgMax
  int decode_burst_launches = 0;
  bool vit16_checked = false;
  bool vit4_checked = false;
  bool kv_nan_free_checked = false;
  uint64_t tail_k = 0;
  auto dev_write_any = [](unsigned long long addr, const void* src, size_t len) {
    fake_bm::device_write(addr, static_cast<const unsigned char*>(src), len);
  };
  auto dev_read_any = [](unsigned long long addr, void* dst, size_t len) {
    void* p = fake_bm::host_ptr(addr);
    if (p) std::memcpy(dst, p, len);
  };
  fake_bm::on_launch = [&](const char* name, const bm_tensor_t* ins, int in_n,
                           const bm_tensor_t* outs, int out_n) {
    (void)in_n;
    (void)out_n;
    if (std::strcmp(name, "minicpmv47_lm_head") == 0) {
      // Return deterministic argmax: chunk 0 index 123 (token 123)
      float vals[4] = {9.5f, 1.0f, 2.0f, -1.0f};
      int32_t idxs[4] = {123, 5, 6, 7};
      dev_write_any(outs[4].device_mem.u.device.device_addr, vals, sizeof(vals));
      dev_write_any(outs[5].device_mem.u.device.device_addr, idxs, sizeof(idxs));
      // Also write logit[77] = 15.0 in chunk 0 for full-logits path verification
      // The fake writes address-dependent words before this hook. Define all logits.
      std::vector<uint16_t> zeros(62080, 0);
      for (int c = 0; c < 4; ++c) dev_write_any(outs[c].device_mem.u.device.device_addr, zeros.data(), zeros.size() * 2);
      uint16_t high = f32_to_bf16(15.0f);
      dev_write_any(outs[0].device_mem.u.device.device_addr + 77u * 2u, &high, 2);
    } else if (std::strcmp(name, "minicpmv47_pf_L0_mid") == 0 ||
               std::strncmp(name, "minicpmv47_pf_L", 15) == 0) {
      if (std::strstr(name, "_mid") != nullptr) {
        const int L = outs[2].shape.dims[1];
        std::vector<uint16_t> idxs(static_cast<size_t>(L) * 8u, f32_to_bf16(0.0f));
        std::vector<float> ws(static_cast<size_t>(L) * 8u, 0.125f);
        for (int t = 0; t < L; ++t) {
          for (int k = 0; k < 8; ++k) idxs[static_cast<size_t>(t) * 8u + k] = f32_to_bf16(float(k));
        }
        dev_write_any(outs[2].device_mem.u.device.device_addr, idxs.data(), idxs.size() * 2u);
        dev_write_any(outs[3].device_mem.u.device.device_addr, ws.data(), ws.size() * 4u);
      }
    } else if (std::strcmp(name, "minicpmv47_vit_16x") == 0) {
      // Verify bucket=256 selected for valid_patches=160 and row-by-row pixel padding!
      const int N = ins[1].shape.dims[0];
      CHECK(N == 256, "vit_16x selects bucket N=256 for valid_patches=160");
      std::vector<uint16_t> pix(static_cast<size_t>(3 * 14) * static_cast<size_t>(N * 14));
      dev_read_any(ins[0].device_mem.u.device.device_addr, pix.data(), pix.size() * 2u);
      CHECK(pix[0] == f32_to_bf16(1.0f), "vit_16x ch0 valid pixel preserved");
      CHECK(pix[160 * 14] == 0u, "vit_16x ch0 pad column zeroed");
      CHECK(pix[static_cast<size_t>(14) * static_cast<size_t>(N * 14)] == f32_to_bf16(2.0f),
            "vit_16x ch1 aligned without bleed");
      CHECK(pix[static_cast<size_t>(28) * static_cast<size_t>(N * 14)] == f32_to_bf16(3.0f),
            "vit_16x ch2 aligned without bleed");
      std::vector<float> mpre(static_cast<size_t>(N));
      std::vector<float> mpost(static_cast<size_t>(N / 4));
      dev_read_any(ins[3].device_mem.u.device.device_addr, mpre.data(), mpre.size() * 4u);
      dev_read_any(ins[5].device_mem.u.device.device_addr, mpost.data(), mpost.size() * 4u);
      CHECK(mpre[0] == 0.0f && mpre[159] == 0.0f && mpre[160] == -10000.0f && mpre[255] == -10000.0f,
            "vit_16x mask_pre valid/pad boundary exact");
      CHECK(mpost[0] == 0.0f && mpost[39] == 0.0f && mpost[40] == -10000.0f && mpost[63] == -10000.0f,
            "vit_16x mask_post valid/pad boundary exact");
      std::vector<uint16_t> out_bf(static_cast<size_t>(N / 16) * 2048u, f32_to_bf16(4.5f));
      dev_write_any(outs[0].device_mem.u.device.device_addr, out_bf.data(), out_bf.size() * 2u);
      vit16_checked = true;
    } else if (std::strcmp(name, "minicpmv47_vit_4x") == 0) {
      const int N = ins[1].shape.dims[0];
      CHECK(N == 256, "vit_4x selects bucket N=256 for valid_patches=64");
      std::vector<uint16_t> out_bf(static_cast<size_t>(N / 4) * 2048u, f32_to_bf16(7.25f));
      dev_write_any(outs[0].device_mem.u.device.device_addr, out_bf.data(), out_bf.size() * 2u);
      vit4_checked = true;
    } else if (std::strcmp(name, "minicpmv47_shift_tail") == 0) {
      const int win = ins[2].shape.dims[1];
      if (win >= 64) {
        uint16_t tail_word = 0x7FC0u;
        dev_read_any(ins[2].device_mem.u.device.device_addr + static_cast<size_t>(win - 1) * 1024u,
                     &tail_word, 2);
        CHECK(tail_word == 0u, "shift_tail unpopulated KV tail is strictly zeroed (NaN-proof)");
        tail_k = ins[2].device_mem.u.device.device_addr;
        kv_nan_free_checked = true;
      }
    }
    ++decode_burst_launches;
  };

  check_bf16_open(dir, 4096, 2048, [&] { return cv_mc47_open(bm_path.c_str(), 0, 248044, 4096); }, cv_mc47_close);
  void* h = cv_mc47_open(bm_path.c_str(), 0, 248044, 4096);
  CHECK(h != nullptr, "cv_mc47_open succeeds on 101-net fixture");
  if (!h) return;
  CHECK(cv_mc47_net_count(h) == 101, "101 networks loaded");
  CHECK(!cv_mc47_supports_batch(h), "legacy inventory disables decode batching");
  int duplicate[2] = {0, 0}, next[2]{};
  CHECK(!cv_mc47_step_batch(h, duplicate, duplicate, 2, next), "duplicate slots rejected before launch");
  CHECK(cv_mc47_vit_max_patches(h) == 512, "vit_max_patches discovered = 512");
  CHECK(cv_mc47_length(h) == 0 && cv_mc47_max_pos(h) == -1, "post-warmup state cleanly reset");

  // 1) Single-burst Decode test: exactly 12 launches & 1 sync!
  fake_bm::launches.clear();
  const int syncs_before = fake_bm::syncs;
  decode_burst_launches = 0;
  int32_t tok0 = 10;
  int next_tok = -1;
  CHECK(cv_mc47_append(h, &tok0, 1, nullptr, nullptr, nullptr, 0, &next_tok, nullptr),
        "single-token decode succeeds");
  CHECK(next_tok == 123, "single-token decode returns TPU ArgMax token 123");
  CHECK(decode_burst_launches == 12, "single-token decode executes exact 12-launch burst");
  CHECK(fake_bm::syncs - syncs_before == 1, "single-token decode has ZERO mid-token syncs (1 sync total)");
  CHECK(cv_mc47_length(h) == 1 && cv_mc47_max_pos(h) == 0, "length=1, max_pos=0 after 1st decode");
  CHECK(kv_nan_free_checked, "KV NaN-free tail check executed");

  CHECK(!cv_mc47_append(h, &tok0, INT32_MAX, nullptr, nullptr, nullptr, 0, &next_tok, nullptr),
        "reject overflowing context length");

  // 2) Full logits path returns vocab_size logits and ignores padded tail
  std::vector<float> logits(4096, 0.0f);
  CHECK(cv_mc47_append(h, &tok0, 1, nullptr, nullptr, nullptr, 0, &next_tok, logits.data()),
        "decode with full logits output succeeds");
  CHECK(next_tok == 77 && std::fabs(logits[77] - 15.0f) < 0.1f, "full logits argmax finds token 77");

  // 3) Static multi-bucket ViT 16x & 4x tests
  {
    const int vp16 = 160;
    std::vector<float> pix(size_t(3 * 14) * size_t(vp16 * 14), 0.0f);
    for (int r = 0; r < 14; ++r) {
      std::fill(pix.data() + size_t(0 * 14 + r) * (vp16 * 14), pix.data() + size_t(0 * 14 + r + 1) * (vp16 * 14), 1.0f);
      std::fill(pix.data() + size_t(1 * 14 + r) * (vp16 * 14), pix.data() + size_t(1 * 14 + r + 1) * (vp16 * 14), 2.0f);
      std::fill(pix.data() + size_t(2 * 14 + r) * (vp16 * 14), pix.data() + size_t(2 * 14 + r + 1) * (vp16 * 14), 3.0f);
    }
    std::vector<int32_t> pos(vp16, 0), reo(vp16 / 4, 0), win(vp16, 0);
    for (int i = 0; i < vp16; ++i) win[i] = i;
    for (int i = 0; i < vp16 / 4; ++i) reo[i] = i;
    std::vector<float> out16(size_t(vp16 / 16) * 2048, 0.0f);
    CHECK(cv_mc47_vit_forward(h, 16, vp16, pix.data(), pos.data(), reo.data(), win.data(), out16.data()),
          "cv_mc47_vit_forward 16x succeeds");
    CHECK(vit16_checked && std::fabs(out16[0] - 4.5f) < 1e-3f, "vit_16x output unpacked accurately");

    const int vp4 = 64;
    std::vector<float> pix4(size_t(3 * 14) * size_t(vp4 * 14), 1.0f);
    std::vector<int32_t> pos4(vp4, 0), reo4(vp4, 0);
    for (int i = 0; i < vp4; ++i) reo4[i] = i;
    std::vector<float> out4(size_t(vp4 / 4) * 2048, 0.0f);
    CHECK(cv_mc47_vit_forward(h, 4, vp4, pix4.data(), pos4.data(), reo4.data(), nullptr, out4.data()),
          "cv_mc47_vit_forward 4x succeeds");
    CHECK(vit4_checked && std::fabs(out4[0] - 7.25f) < 1e-3f, "vit_4x output unpacked accurately");
  }

  // 4) Multimodal batched prefill (21 tokens -> 16 batched + 4 batched + 1 decode) with 3D pos3 & image splice
  CHECK(cv_mc47_reset(h), "reset succeeds");
  {
    const int n = 21;
    std::vector<int32_t> ids(n, 42);
    std::vector<int32_t> pos3(3 * n);
    std::vector<int32_t> img_idx(n, -1);
    for (int i = 0; i < n; ++i) {
      pos3[0 * n + i] = i;
      pos3[1 * n + i] = i + (i >= 5 && i < 15 ? 3 : 0);
      pos3[2 * n + i] = i + (i >= 5 && i < 15 ? 4 : 0);
      if (i >= 5 && i < 15) img_idx[i] = i - 5;
    }
    pos3[0 * n + n - 1] = 30;
    pos3[1 * n + n - 1] = 30;
    pos3[2 * n + n - 1] = 30;
    std::vector<float> img_embs(10 * 2048, 0.5f);
    CHECK(cv_mc47_append(h, ids.data(), n, pos3.data(), img_idx.data(), img_embs.data(), 10, &next_tok, nullptr),
          "multimodal 21-token prefill with 3D pos3 + image splice succeeds");
    CHECK(cv_mc47_length(h) == 21 && cv_mc47_max_pos(h) == 30, "length=21, max_pos=30 after multimodal prefill");
    // Next decode token without pos3 must resume at max_pos + 1 = 31!
    CHECK(cv_mc47_append(h, &tok0, 1, nullptr, nullptr, nullptr, 0, &next_tok, nullptr),
          "post-multimodal decode succeeds");
    CHECK(cv_mc47_length(h) == 22 && cv_mc47_max_pos(h) == 31, "post-multimodal decode advances max_pos to 31");
  }

  // 5) Host-RAM prefix-cache snapshot & restore
  {
    const size_t sz = cv_mc47_snapshot_size(h);
    CHECK(sz > 30u * 1024u * 1024u, "snapshot size covers conv + 30 rec + 10 FA KV caches");
    std::vector<uint8_t> snap(sz);
    size_t written = 0;
    CHECK(cv_mc47_snapshot_save(h, snap.data(), snap.size(), &written) && written == sz,
          "snapshot save succeeds");
    CHECK(cv_mc47_reset(h) && cv_mc47_length(h) == 0 && cv_mc47_max_pos(h) == -1, "reset clears length/max_pos");
    CHECK(cv_mc47_snapshot_restore(h, snap.data(), written), "snapshot restore succeeds");
    CHECK(cv_mc47_length(h) == 22 && cv_mc47_max_pos(h) == 31, "snapshot restore recovers exact length & max_pos");
    CHECK(!cv_mc47_snapshot_restore(h, snap.data(), written - 1) && cv_mc47_length(h) == 22,
          "truncated snapshot leaves live state intact");
    CHECK(cv_mc47_append(h, &tok0, 1, nullptr, nullptr, nullptr, 0, &next_tok, nullptr),
          "advance beyond saved prefix");
    // The masked tail must be finite even when restoring into an existing allocation.
    uint16_t poison = 0x7fc0;
    const auto stale = tail_k + 22u * 1024u;
    dev_write_any(stale, &poison, sizeof(poison));
    CHECK(cv_mc47_snapshot_restore(h, snap.data(), written), "shorter prefix replaces live KV");
    dev_read_any(stale, &poison, sizeof(poison));
    CHECK(poison == 0, "shorter restore clears stale KV beyond the saved prefix");
  }

  // 6) Multi-slot concurrent zero-copy ION sessions (4 slots, zero crosstalk)
  {
    int slots[4]{};
    for (int i = 0; i < 4; ++i) {
      slots[i] = cv_mc47_session_create(h);
      CHECK(slots[i] > 0, "cv_mc47_session_create allocates positive slot id");
    }
    for (int i = 0; i < 4; ++i) {
      CHECK(cv_mc47_session_select(h, slots[i]), "select slot");
      std::vector<int32_t> ids(size_t(4 + i), 10 + i);
      CHECK(cv_mc47_append(h, ids.data(), static_cast<int>(ids.size()), nullptr, nullptr, nullptr, 0, &next_tok, nullptr),
            "prefill in concurrent slot");
    }
    for (int i = 0; i < 4; ++i) {
      CHECK(cv_mc47_session_select(h, slots[i]), "re-select slot");
      CHECK(cv_mc47_length(h) == 4 + i && cv_mc47_max_pos(h) == 3 + i,
            "concurrent slot retains independent length & max_pos (zero crosstalk)");
    }
    for (int i = 0; i < 4; ++i) {
      CHECK(cv_mc47_session_destroy(h, slots[i]), "destroy concurrent slot");
    }
    CHECK(cv_mc47_session_select(h, 0), "slot 0 still intact");
    CHECK(cv_mc47_length(h) == 22, "slot 0 preserved across multi-slot ops");
  }

  fake_bm::on_launch = nullptr;
  cv_mc47_close(h);

  add_batch_graphs(nets);
  for (auto* graph : fake_bm::nets) {
    if (graph->name != "minicpmv47_cb_L3_b2") continue;
    graph->in_dt[2] = BM_FLOAT32;
    auto invalid = cv_mc47_open(bm_path.c_str(), 0, 248044, 4096);
    CHECK(!invalid, "reject FP32 gate before submitting asynchronous commands");
    if (invalid) cv_mc47_close(invalid);
    graph->in_dt[2] = BM_BFLOAT16;
  }
  h = cv_mc47_open(bm_path.c_str(), 0, 248044, 4096);
  CHECK(cv_mc47_supports_batch(h), "complete batch volume enables batching");
  CHECK(cv_mc47_max_batch(h) == 4, "legacy 204-net batch volume reports max_batch == 4");
  if (h) {
    int32_t ids[4], input[4]{12,13,14,15}, output[4]{};
    for (int& id : ids) id = cv_mc47_session_create(h);
    int32_t dup[] = {ids[0],ids[0]};
    CHECK(!cv_mc47_step_batch(h,dup,input,2,output), "reject repeated live slot");
    fake_bm::on_launch = [&](const char* name,const bm_tensor_t* ins,int,const bm_tensor_t* outs,int) {
      const int b = ins[0].shape.dims[1];
      if (std::strstr(name,"_cb_lm_")) {
        float vals[16]{};
        int32_t idx[16]{};
        for (int i=0;i<b;++i) { vals[i*4]=1; idx[i*4]=100+i; }
        dev_write_any(outs[4].device_mem.u.device.device_addr,vals,b*16);
        dev_write_any(outs[5].device_mem.u.device.device_addr,idx,b*16);
      }
    };
    int lengths[4]{};
    for (int n : {2,4,3,2}) {
      fake_bm::launches.clear();
      CHECK(cv_mc47_step_batch(h,ids,input,n,output),"decode step succeeds");
      int layers=0, fa=0;
      for (auto& launch : fake_bm::launches) {
        if (launch.net.find("minicpmv47_cb_L")==0 && launch.in_dims[0][1]==(n==2?2:4)) ++layers;
        if (launch.net=="minicpmv47_cb_fa") ++fa;
      }
      CHECK(layers==50,"one shared backbone per batch");
      CHECK(fa==10*n,"no FA launched for padding");
      for (int i=0;i<4;++i) {
        if (i<n) {
          ++lengths[i];
          CHECK(output[i]==100+i,"lane-specific argmax");
        }
        CHECK(cv_mc47_session_select(h,ids[i]) && cv_mc47_length(h)==lengths[i] &&
              cv_mc47_max_pos(h)==lengths[i]-1,"inactive slots unchanged across switches");
      }
    }
    for (int id : ids) CHECK(cv_mc47_session_destroy(h,id),"release batch slot");
    fake_bm::on_launch=nullptr;
    cv_mc47_close(h);
  }

  // Free test-owned dummy coeff mem
  {
    bm_handle_t dummy_dev = nullptr;
    bm_dev_request(&dummy_dev, 0);
    for (auto& m : coeff_mems) bm_free_device(dummy_dev, m);
    bm_dev_free(dummy_dev);
  }
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(),
        "cv_mc47_close releases 100% of ION allocations and mmaps");

  ::unlink(emb_path.c_str());
  ::unlink(bm_path.c_str());
  ::rmdir(dir.c_str());
}

void test_mc47_planners() {
  using namespace cv84x6::mc47;

  // 1) expert_cuts / expert_jobs / ExpertWave::repack across 1x/2x/4x/8x/12x
  ExpertStages stages{};
  stages[1] = {16, 32, 64, 128, 256};
  stages[2] = {16, 32, 64, 128};
  stages[4] = {1, 2, 4, 8, 12, 16, 32, 64};
  stages[8] = {1, 2, 4, 8, 12, 16, 32, 64};
  stages[12] = {1, 2, 4, 8, 12, 16, 32, 64};

  std::vector<ExpSlice> slices;
  for (int i = 0; i < 12; ++i) {
    ExpSlice s{};
    s.exp = i;
    s.valid_rows = (i < 4) ? 2 : 1;
    slices.push_back(s);
  }
  auto jobs = expert_jobs(slices, stages);
  CHECK(jobs.size() == 1 && jobs[0].count == 12 && jobs[0].M == 2,
        "12 small experts coalesce into one 12x M=2 launch");

  // Unsorted wave repacking reduces padded rows while preserving slice order
  ExpertWave wave;
  std::vector<ExpSlice> mixed;
  const int counts[] = {1, 60, 1, 58, 2, 62, 1, 55, 1, 64, 2, 61, 1, 59, 1, 63};
  for (int i = 0; i < 16; ++i) {
    ExpSlice s{};
    s.exp = 10 + i;
    s.valid_rows = counts[i];
    mixed.push_back(s);
  }
  for (const auto& j : expert_jobs(mixed, stages)) wave.append(j);
  const int before_rows = wave.used_rows;
  wave.repack(stages, 8192);
  CHECK(wave.used_rows < before_rows, "ExpertWave::repack reduces padded rows");
  CHECK(wave.slices.size() == 16 && wave.slices[1].exp == 11 && wave.slices[1].valid_rows == 60,
        "ExpertWave::repack preserves original FP32 accumulation order");

  // 2) select_prefill_fa
  std::vector<PrefillFaStage> fa = {
      {4, 256, true}, {64, 256, true}, {256, 2048, false}, {256, 8192, false}, {128, 131072, false}
  };
  CHECK(select_prefill_fa(fa, 64, 2048, 256) == 1, "select_prefill_fa picks 64x256");
  CHECK(select_prefill_fa(fa, 256, 2048, 2048) == 2, "select_prefill_fa picks 256x2048");
  CHECK(select_prefill_fa(fa, 256, 2048, 8192) == 3, "select_prefill_fa picks 256x8192");
  CHECK(select_prefill_fa(fa, 256, 2048, 65536) == 4, "select_prefill_fa falls back to 128x131072");

  // 3) PrefillMask incremental updates match full rebuild
  PrefillMask pm;
  std::vector<uint16_t> buf(4 * 16, 0xFFFFu);
  const uint16_t neg = 0xC61Cu;
  CHECK(pm.update(buf.data(), 4, 16, 0, 4, neg), "PrefillMask initial fill");
  CHECK(!pm.update(buf.data(), 4, 16, 0, 4, neg), "PrefillMask identical update is no-op");
  CHECK(pm.update(buf.data(), 4, 16, 4, 3, neg), "PrefillMask incremental advance");
  for (int r = 0; r < 4; ++r) {
    const int end = r < 3 ? std::min(16, 4 + r + 1) : 1;
    for (int c = 0; c < 16; ++c) {
      const uint16_t exp = c < end ? 0u : neg;
      if (buf[size_t(r) * 16 + size_t(c)] != exp) {
        CHECK(false, "PrefillMask incremental mismatch");
        break;
      }
    }
  }
  CHECK(buf[0] == 0u && buf[3 * 16 + 1] == neg, "PrefillMask boundary entries exact");

  // 4) pack_cb_window_groups
  bool has_packed[9]{};
  for (int b = 2; b <= 8; ++b) has_packed[b] = true;
  {
    const int st[8] = {0, 0, 0, 1, 1, 2, 2, 2};
    const int win[8] = {64, 64, 64, 256, 256, 1024, 1024, 1024};
    auto g = pack_cb_window_groups(st, win, 8, has_packed, 8);
    CHECK(g.size() == 3 && g[0].count == 3 && g[1].count == 2 && g[2].count == 3,
          "pack_cb_window_groups splits heterogeneous windows into 3 packed launches");
  }
  {
    const int st[6] = {1, 1, 1, 1, 1, 1};
    const int win[6] = {256, 256, 256, 256, 256, 256};
    auto g = pack_cb_window_groups(st, win, 6, has_packed, 8);
    CHECK(g.size() == 1 && g[0].count == 6 && g[0].win == 256,
          "pack_cb_window_groups coalesces 6 equal-window lanes into 1 cb_fa_b6 launch");
  }
}

void test_upgraded_volume_b8_segments_causal_direct_coeff() {
  char tmpl[] = "/tmp/mc47_opt_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for upgraded mc47 test");
  if (!tdir) return;
  const std::string dir(tdir);
  const std::string emb_path = dir + "/embed_w8.bin";
  const std::string bm_path = dir + "/minicpm.bmodel";
  write_synthetic_embed_w8(emb_path, 4096);
  { std::ofstream f(bm_path); f << "stub"; }

  fake_bm::reset();
  FakeNetHolder nets;
  std::vector<bm_device_mem_t> coeff_mems;
  populate_101_minicpmv47_nets(nets, coeff_mems);

  // Replace minicpmv47_pf_gdn with upgraded C=32 layout for L>=64 (exercises pf_gdn_c32)
  fake_bm::nets.erase(
      std::remove_if(fake_bm::nets.begin(), fake_bm::nets.end(),
                     [](const fake_bm::FakeNet* n) {
                       return n->name == "minicpmv47_pf_gdn";
                     }),
      fake_bm::nets.end());
  {
    std::vector<std::vector<std::vector<int>>> sins, souts;
    for (int L : {4, 16, 64}) {
      const int C = (L <= 16) ? L : 32;
      const int steps = (C == 4) ? 2 : (C == 16 ? 4 : 4);
      sins.push_back({{1, L, 16, 128}, {1, L, 16, 128}, {1, L, 32, 128}, {1, L, 32}, {1, L, 32},
                      {1, 32, 128, 128}, {C, C}, {1, 1, C, C}, {steps, 1, C, C}, {1, 1, C, C}});
      souts.push_back({{1, L, 32, 128}, {1, 32, 128, 128}});
    }
    nets.add_multi("minicpmv47_pf_gdn", sins, std::vector<bm_data_type_t>(10, BM_BFLOAT16),
                   souts, {BM_BFLOAT16, BM_BFLOAT16});
  }

  // Replace expert_mlp with direct-coeff 2-view layout (1 + 2*cnt inputs) and add 8x/12x!
  fake_bm::nets.erase(
      std::remove_if(fake_bm::nets.begin(), fake_bm::nets.end(),
                     [](const fake_bm::FakeNet* n) {
                       return n->name.find("minicpmv47_pf_expert_mlp") == 0;
                     }),
      fake_bm::nets.end());
  for (int cnt : {1, 2, 4, 8, 12}) {
    std::string suffix = (cnt == 1) ? "" : ("_" + std::to_string(cnt) + "x");
    std::vector<std::vector<std::vector<int>>> sins, souts;
    std::vector<bm_data_type_t> idt = {BM_BFLOAT16};
    for (int k = 0; k < cnt; ++k) {
      idt.push_back(BM_UINT8);
      idt.push_back(BM_BFLOAT16);
    }
    std::vector<int> lens = (cnt >= 4) ? std::vector<int>{1, 2, 4, 8, 12, 16, 32, 64}
                                       : std::vector<int>{16, 32, 64};
    for (int M : lens) {
      std::vector<std::vector<int>> st_in = {{cnt, M, 2048}};
      for (int k = 0; k < cnt; ++k) {
        st_in.push_back({134217728});  // direct weights view
        st_in.push_back({4194304});    // direct scales view
      }
      sins.push_back(st_in);
      souts.push_back({{cnt, M, 2048}});
    }
    nets.add_multi("minicpmv47_pf_expert_mlp" + suffix, sins, idt, souts, {BM_BFLOAT16});
  }

  // Add contiguous direct-coeff addresses matching MiniCPMV4_7Upgrade layout offsets:
  // tpu.Mlp.{10:0, 2:4, 5:8, 9:137, 1:266, 6:395} MiB
  auto fix_direct_coeffs = [&](const std::string& net_name, int n_layers) {
    auto& vec = fake_bm::coeff_infos[net_name];
    vec.clear();
    const uint64_t stride = 400ULL << 20;
    for (int l = 0; l < n_layers; ++l) {
      const uint64_t base = 0x200000000ULL + static_cast<uint64_t>(l) * stride;
      auto push = [&](const char* p, uint64_t off_mb, uint64_t len_mb) {
        bm_coeff_info_t c{};
        std::strncpy(c.path, p, sizeof(c.path) - 1);
        c.device_mem = bm_mem_from_device(base + (off_mb << 20), len_mb << 20);
        vec.push_back(c);
      };
      push("tpu.Mlp.10", 0, 4);
      push("tpu.Mlp.2", 4, 4);
      push("tpu.Mlp.5", 8, 128);
      push("tpu.Mlp.9", 137, 128);
      push("tpu.Mlp.1", 266, 128);
      push("tpu.Mlp.6", 395, 4);
    }
  };
  fix_direct_coeffs("minicpmv47_shift_head", 3);
  for (int s = 0; s < 9; ++s) fix_direct_coeffs("minicpmv47_shift_stage_" + std::to_string(s), 4);
  fix_direct_coeffs("minicpmv47_shift_tail", 1);

  // Add minicpmv47_pf_fa_causal
  {
    std::vector<std::vector<std::vector<int>>> sins, souts;
    for (auto cfg : std::vector<std::pair<int, int>>{{4, 4}, {16, 16}, {64, 64}}) {
      sins.push_back({{1, cfg.first, 16, 256}, {1, cfg.second, 2, 256}, {1, cfg.second, 2, 256}});
      souts.push_back({{1, cfg.first, 4096}});
    }
    nets.add_multi("minicpmv47_pf_fa_causal", sins, std::vector<bm_data_type_t>(3, BM_BFLOAT16),
                   souts, {BM_BFLOAT16});
  }

  // Add upgraded CB graphs: cb_fa + cb_fa_b{2..8} + cb_lm_b{2..8} + cb_segment_{0..9}_b{2..8}
  using Shapes = std::vector<std::vector<int>>;
  using Types = std::vector<bm_data_type_t>;
  auto bf = [](size_t n) { return Types(n, BM_BFLOAT16); };
  {
    std::vector<Shapes> keys, contexts;
    for (int w : {64, 256, 1024, 4096}) {
      keys.push_back({{1, 1, 16, 256}, {1, w, 2, 256}, {1, w, 2, 256}, {1, 1, 1, w}});
      contexts.push_back({{1, 1, 4096}});
    }
    nets.add_multi("minicpmv47_cb_fa", keys, bf(4), contexts, bf(1));
  }
  for (int b = 2; b <= 8; ++b) {
    const std::string sfx = "_b" + std::to_string(b);
    // cb_fa_b{b}: q=[1,b,16,256], mask=[1,b,1,w], k0,v0,...,k_{b-1},v_{b-1}
    {
      std::vector<Shapes> sins, souts;
      for (int w : {64, 256, 1024, 4096}) {
        Shapes si = {{1, b, 16, 256}, {1, b, 1, w}};
        for (int i = 0; i < b; ++i) {
          si.push_back({1, w, 2, 256});
          si.push_back({1, w, 2, 256});
        }
        sins.push_back(si);
        souts.push_back({{1, b, 4096}});
      }
      nets.add_multi("minicpmv47_cb_fa" + sfx, sins, bf(2 + 2 * b), souts, bf(1));
    }
    // cb_lm_b{b}
    nets.add("minicpmv47_cb_lm" + sfx, {{1, b, 2048}}, bf(1),
             {{b, 62080}, {b, 62080}, {b, 62080}, {b, 62080}, {b, 4}, {b, 4}},
             {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32, BM_INT32});
    // cb_segment_{0..9}_b{b} (merged_pre for b<=4, split cb_L{4s+3}_pre_b{b} for b>4)
    const bool merged_pre = (b <= 4);
    for (int seg = 0; seg < 10; ++seg) {
      Shapes si = {seg == 0 ? std::vector<int>{1, b, 2048} : std::vector<int>{1, b, 5 * 2048}};
      Shapes so = {{1, b, 2048}};
      for (int i = 0; i < b; ++i) {
        si.push_back({3, 4, 8192});
        si.push_back({3, 32, 128, 128});
        so.push_back({3, 4, 8192});
      }
      if (merged_pre) {
        si.push_back({1, b, 1, 64});
        si.push_back({1, b, 1, 64});
        so.push_back({1, b, 16, 256});
        so.push_back({1, b, 4096});
        for (int i = 0; i < b; ++i) {
          so.push_back({1, 1, 2, 256});
          so.push_back({1, 1, 2, 256});
        }
      } else {
        Shapes pre_so = {{1, b, 16, 256}, {1, b, 4096}};
        for (int i = 0; i < b; ++i) {
          pre_so.push_back({1, 1, 2, 256});
          pre_so.push_back({1, 1, 2, 256});
        }
        nets.add("minicpmv47_cb_L" + std::to_string(4 * seg + 3) + "_pre" + sfx,
                 {{1, b, 2048}, {1, b, 1, 64}, {1, b, 1, 64}}, bf(3), pre_so, bf(pre_so.size()));
      }
      nets.add("minicpmv47_cb_segment_" + std::to_string(seg) + sfx, si, bf(si.size()), so, bf(so.size()));
    }
    // cb_L39_b{b} tail
    nets.add("minicpmv47_cb_L39" + sfx,
             {{1, b, 2048}, {1, b, 4096}, {1, b, 4096}}, bf(3),
             {{1, b, 2048}, {1, b, 8}}, bf(2));
  }

  ::unsetenv("CV_MC47_PACKED_SCALES");
  auto* h = cv_mc47_open(bm_path.c_str(), 0, 248044, 4096);
  CHECK(h != nullptr, "upgraded B=2..8 volume opens cleanly");
  if (h) {
    CHECK(cv_mc47_supports_batch(h), "upgraded volume supports batching");
    CHECK(cv_mc47_max_batch(h) == 8, "upgraded volume reports max_batch == 8");

    auto dev_write_any = [](unsigned long long addr, const void* src, size_t len) {
      fake_bm::device_write(addr, static_cast<const unsigned char*>(src), len);
    };

    // Prefill 16 tokens from pos=0 must dispatch minicpmv47_pf_fa_causal!
    int32_t next_tok = -1;
    std::vector<int32_t> ptoks(16, 7);
    fake_bm::launches.clear();
    CHECK(cv_mc47_append(h, ptoks.data(), 16, nullptr, nullptr, nullptr, 0, &next_tok, nullptr),
          "causal prefill 16 tokens succeeds");
    int causal_calls = 0, masked_calls = 0;
    for (const auto& l : fake_bm::launches) {
      if (l.net == "minicpmv47_pf_fa_causal") ++causal_calls;
      if (l.net == "minicpmv47_pf_fa") ++masked_calls;
    }
    CHECK(causal_calls == 10 && masked_calls == 0,
          "causal prefill dispatches 10x minicpmv47_pf_fa_causal and 0x minicpmv47_pf_fa");

    // Create 8 slots with heterogeneous lengths (3 slots at len=10 -> win=64, 5 slots at len=70 -> win=256)
    int32_t slots[8]{};
    int32_t inputs[8]{20, 21, 22, 23, 24, 25, 26, 27};
    int32_t outputs[8]{};
    for (int i = 0; i < 8; ++i) {
      slots[i] = cv_mc47_session_create(h);
      CHECK(slots[i] > 0, "create slot for B=8 CB test");
      CHECK(cv_mc47_session_select(h, slots[i]), "select slot for prefill");
      std::vector<int32_t> init_toks(i < 3 ? 4 : 68, 5 + i);
      CHECK(cv_mc47_append(h, init_toks.data(), static_cast<int>(init_toks.size()),
                           nullptr, nullptr, nullptr, 0, &next_tok, nullptr),
            "prefill slot for heterogeneous B=8 CB");
    }

    fake_bm::on_launch = [&](const char* name, const bm_tensor_t* ins, int, const bm_tensor_t* outs, int) {
      if (std::strstr(name, "_cb_lm_")) {
        const int b = ins[0].shape.dims[1];
        std::vector<float> vals(static_cast<size_t>(b) * 4, 0.0f);
        std::vector<int32_t> idx(static_cast<size_t>(b) * 4, 0);
        for (int i = 0; i < b; ++i) {
          vals[static_cast<size_t>(i) * 4] = 1.0f;
          idx[static_cast<size_t>(i) * 4] = 500 + i;
        }
        dev_write_any(outs[4].device_mem.u.device.device_addr, vals.data(), vals.size() * 4);
        dev_write_any(outs[5].device_mem.u.device.device_addr, idx.data(), idx.size() * 4);
      }
    };

    // Test B=8 heterogeneous (3 @ win=64, 5 @ win=256 -> cb_fa_b3 + cb_fa_b5!)
    fake_bm::launches.clear();
    CHECK(cv_mc47_step_batch(h, slots, inputs, 8, outputs), "B=8 heterogeneous step_batch succeeds");
    int seg_calls = 0, fa_b3 = 0, fa_b5 = 0, tail_calls = 0, lm_calls = 0;
    for (const auto& l : fake_bm::launches) {
      if (l.net.find("minicpmv47_cb_segment_") == 0 && l.net.find("_b8") != std::string::npos) ++seg_calls;
      if (l.net == "minicpmv47_cb_fa_b3") ++fa_b3;
      if (l.net == "minicpmv47_cb_fa_b5") ++fa_b5;
      if (l.net == "minicpmv47_cb_L39_b8") ++tail_calls;
      if (l.net == "minicpmv47_cb_lm_b8") ++lm_calls;
    }
    CHECK(seg_calls == 10 && tail_calls == 1 && lm_calls == 1,
          "B=8 launches 10 cb_segment + 1 cb_L39 + 1 cb_lm");
    CHECK(fa_b3 == 10 && fa_b5 == 10,
          "B=8 heterogeneous launches 10x cb_fa_b3 + 10x cb_fa_b5 (window-sorted)");
    for (int i = 0; i < 8; ++i) {
      CHECK(outputs[i] == 500 + i, "B=8 lane-specific argmax preserved");
    }

    // Also test B=5 and B=7
    for (int b : {5, 7}) {
      fake_bm::launches.clear();
      CHECK(cv_mc47_step_batch(h, slots, inputs, b, outputs), "B=5/7 step_batch succeeds");
      int sc = 0;
      const std::string tag = "_b" + std::to_string(b);
      for (const auto& l : fake_bm::launches) {
        if (l.net.find("minicpmv47_cb_segment_") == 0 && l.net.find(tag) != std::string::npos) ++sc;
      }
      CHECK(sc == 10, "B=5/7 uses native cb_segment_b{5,7}");
    }

    for (int id : slots) CHECK(cv_mc47_session_destroy(h, id), "destroy B=8 slot");
    fake_bm::on_launch = nullptr;
    cv_mc47_close(h);
  }

  {
    bm_handle_t dummy_dev = nullptr;
    bm_dev_request(&dummy_dev, 0);
    for (auto& m : coeff_mems) bm_free_device(dummy_dev, m);
    bm_dev_free(dummy_dev);
  }
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(),
        "upgraded cv_mc47_close releases 100% of ION allocations and mmaps");

  ::unlink(emb_path.c_str());
  ::unlink(bm_path.c_str());
  ::rmdir(dir.c_str());
}

}  // namespace

int main() {
  test_full_engine_lifecycle_decode_prefill_vit_slots_snapshot();
  test_mc47_planners();
  test_upgraded_volume_b8_segments_causal_direct_coeff();
  std::printf("test_minicpmv47_fast_engine: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
