// Host-side unit tests for Qwen4 Tier 1+2+3 (CPU PLE W4, W8 Embedding, 1D/3D M-RoPE, ION mmap alignment & cleanup).
#include "fake_bm.h"
#include "qwen4_cpu_ops.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

extern "C" {
void* cv_q4f_open(const char* path, int dev_id, int eos_id, int capacity);
void cv_q4f_close(void* handle);
int cv_q4f_net_count(void* handle);
const char* cv_q4f_net_name(void* handle, int index);
bool cv_q4f_reset(void* handle);
int cv_q4f_length(void* handle);
bool cv_q4f_image(void* handle, const float* pixels_256x1536, float* out_64x2048);
bool cv_q4f_append(void* handle, const int32_t* token_ids, int count,
                   const int32_t* patches, const float* image_embeds, int num_image_embeds,
                   int* out_next_token, float* out_logits_opt);
size_t cv_q4f_snapshot_size(void* handle);
bool cv_q4f_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes);
bool cv_q4f_snapshot_restore(void* handle, const uint8_t* src, size_t bytes);
}

using namespace cv84x6::q4cpu;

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

void test_fp16_and_bf16() {
  CHECK(fp16_to_f32(0x0000u) == 0.0f, "fp16 +0");
  CHECK(fp16_to_f32(0x3C00u) == 1.0f, "fp16 +1");
  CHECK(fp16_to_f32(0xBC00u) == -1.0f, "fp16 -1");
  CHECK(std::fabs(fp16_to_f32(0x0400u) - std::ldexp(1.0f, -14)) < 1e-12f, "fp16 min normal 2^-14");
  CHECK(std::fabs(fp16_to_f32(0x0200u) - std::ldexp(1.0f, -15)) < 1e-12f, "fp16 max subnormal 2^-15");
  CHECK(std::fabs(fp16_to_f32(0x0001u) - std::ldexp(1.0f, -24)) < 1e-12f, "fp16 min subnormal 2^-24");
  CHECK(bf16_to_f32(f32_to_bf16(-8192.0f)) == -8192.0f, "bf16 exact -8192");
  CHECK(bf16_to_f32(f32_to_bf16(-10000.0f)) == -9984.0f, "bf16 -10000 -> -9984");
  {
    uint32_t pos_tie = 0x3b568000u, neg_tie = 0xbb568000u;
    float pf, nf;
    std::memcpy(&pf, &pos_tie, 4);
    std::memcpy(&nf, &neg_tie, 4);
    CHECK(f32_to_bf16(pf) == 0x3b57u, "bf16 TPU RNA +half tie -> away from zero");
    CHECK(f32_to_bf16(nf) == 0xbb57u, "bf16 TPU RNA -half tie -> away from zero");
  }
}

void test_ple_hash_and_w4_unpack() {
  PleW4Header hdr{};
  hdr.magic = kPleW4Magic;
  hdr.version = kPleW4Version;
  hdr.eos_id = 248044;
  hdr.vocab_size = 248320;
  hdr.num_heads = 16;
  hdr.head_dim = 128;
  hdr.row_stride = kPleW4RowStride;
  hdr.data_offset = kPleW4HeaderBytes;
  hdr.multipliers[0] = 23703573157769ULL;
  hdr.multipliers[1] = 20109073645365ULL;
  hdr.multipliers[2] = 8052911324071ULL;
  const uint32_t widths[16] = {
      10000019, 10000079, 10000103, 10000121, 10000139, 10000141, 10000169, 10000189,
      10000223, 10000229, 10000247, 10000253, 10000261, 10000271, 10000303, 10000339};
  for (int h = 0; h < 16; ++h) hdr.head_vocab_sizes[h] = widths[h];

  // EOS reset semantics: when prev == eos, older must be forced to eos!
  uint32_t rows_a[16], rows_b[16];
  ple_hash_window(hdr, 100, 248044, 12345, rows_a);
  ple_hash_window(hdr, 100, 248044, 248044, rows_b);
  bool eos_eq = true;
  for (int h = 0; h < 16; ++h) {
    if (rows_a[h] != rows_b[h]) eos_eq = false;
  }
  CHECK(eos_eq, "ple_hash_window enforces EOS reset when prev==eos");

  // Direct uint64 reference check on normal trigram
  uint32_t rows_c[16];
  ple_hash_window(hdr, 248319, 65536, 42, rows_c);
  uint64_t a = 248319ULL * hdr.multipliers[0];
  uint64_t b = 65536ULL * hdr.multipliers[1];
  uint64_t c = 42ULL * hdr.multipliers[2];
  for (int h = 0; h < 8; ++h) {
    CHECK(rows_c[h] == static_cast<uint32_t>((a ^ b) % widths[h]), "bigram head hash exact");
  }
  for (int h = 8; h < 16; ++h) {
    CHECK(rows_c[h] == static_cast<uint32_t>((a ^ b ^ c) % widths[h]), "trigram head hash exact");
  }

  // W4 row unpack check across all 16 signed 4-bit codes [-8..+7] and negative scale
  uint8_t raw[kPleW4RowStride]{};
  int8_t expected_codes[128];
  for (int i = 0; i < 128; ++i) expected_codes[i] = static_cast<int8_t>((i % 16) - 8);
  for (int j = 0; j < 64; ++j) {
    uint8_t lo = static_cast<uint8_t>(expected_codes[j * 2 + 0]) & 0x0Fu;
    uint8_t hi = static_cast<uint8_t>(expected_codes[j * 2 + 1]) & 0x0Fu;
    raw[j] = static_cast<uint8_t>(lo | (hi << 4));
  }
  uint16_t neg_scale_f16 = f32_to_fp16_ref(-0.125f);
  std::memcpy(raw + 64, &neg_scale_f16, 2);
  uint16_t out_bf16[128];
  ple_unpack_row_bf16(raw, out_bf16);
  bool unpack_ok = true;
  for (int i = 0; i < 128; ++i) {
    uint16_t ref = f32_to_bf16(static_cast<float>(expected_codes[i]) * (-0.125f));
    if (out_bf16[i] != ref) unpack_ok = false;
  }
  CHECK(unpack_ok, "ple_unpack_row_bf16 matches all 16 signed nibbles and negative scale bit-exact");
}

void test_embed_w8_unpack() {
  uint8_t row[2048 + 32]{};
  for (int g = 0; g < 16; ++g) {
    float sc = (g % 2 == 0) ? 0.0625f : 0.25f;
    uint16_t sc_f16 = f32_to_fp16_ref(sc);
    std::memcpy(row + 2048 + g * 2, &sc_f16, 2);
    for (int i = 0; i < 128; ++i) {
      int8_t code = static_cast<int8_t>(((g * 13 + i * 3) % 255) - 127);
      row[g * 128 + i] = static_cast<uint8_t>(code);
    }
  }
  uint16_t out_bf16[2048];
  embed_unpack_row_bf16(row, 2048, out_bf16);
  bool ok = true;
  for (int g = 0; g < 16; ++g) {
    float sc = (g % 2 == 0) ? 0.0625f : 0.25f;
    for (int i = 0; i < 128; ++i) {
      int8_t code = static_cast<int8_t>(row[g * 128 + i]);
      if (out_bf16[g * 128 + i] != f32_to_bf16(static_cast<float>(code) * sc)) ok = false;
    }
  }
  CHECK(ok, "embed_unpack_row_bf16 matches all 16x128 groups bit-exact");
}

void test_mrope_1d_and_3d() {
  MRopeCpu mr;
  mr.init();
  float c[64], s[64];
  uint16_t cb[64], sb[64];
  // Text cursor=0 -> next=1, cos=1, sin=0
  int32_t nxt = mr.step(0, -1, c, s, cb, sb);
  CHECK(nxt == 1, "1D M-RoPE cursor advances by 1");
  CHECK(std::fabs(c[0] - 1.0f) < 1e-6f && std::fabs(s[0]) < 1e-6f, "pos=0 cos=1 sin=0");
  // Multimodal 64 image patches at cursor=1: patches 0..62 keep cursor=1, patch 63 advances cursor to 9!
  int32_t cur = 1;
  for (int p = 0; p < 64; ++p) {
    cur = mr.step(cur, p, c, s, cb, sb);
    if (p < 63) {
      if (cur != 1) {
        CHECK(false, "3D M-RoPE non-final patch must keep cursor");
        break;
      }
    } else {
      CHECK(cur == 9, "3D M-RoPE patch 63 advances cursor by max(8,8)=8");
    }
  }
  // Verify axis interleaving on patch=19 (r=2, col=3) at cursor=10 => pos3={10, 12, 13}
  mr.step(10, 19, c, s, cb, sb);
  CHECK(std::fabs(c[0] - std::cos(10.0f * mr.inv_freq[0])) < 1e-6f, "axis 0 uses cursor");
  CHECK(std::fabs(c[1] - std::cos(12.0f * mr.inv_freq[1])) < 1e-6f, "axis 1 uses cursor+r");
  CHECK(std::fabs(c[2] - std::cos(13.0f * mr.inv_freq[2])) < 1e-6f, "axis 2 uses cursor+col");
  CHECK(c[0] == c[32] && c[1] == c[33] && s[2] == s[34], "contiguous_halves repeats [0..31] to [32..63]");
}

struct FakeNetHolder {
  std::vector<std::unique_ptr<fake_bm::FakeNet>> owned;

  void add(const std::string& name,
           const std::vector<std::vector<int>>& in_shapes,
           const std::vector<bm_data_type_t>& in_dtypes,
           const std::vector<std::vector<int>>& out_shapes,
           const std::vector<bm_data_type_t>& out_dtypes) {
    auto n = std::make_unique<fake_bm::FakeNet>();
    n->name = name;
    n->in_dt = in_dtypes;
    n->out_dt = out_dtypes;
    n->in_shape.resize(in_shapes.size());
    for (size_t i = 0; i < in_shapes.size(); ++i) {
      n->in_shape[i].num_dims = static_cast<int>(in_shapes[i].size());
      for (size_t d = 0; d < in_shapes[i].size(); ++d) n->in_shape[i].dims[d] = in_shapes[i][d];
    }
    n->out_shape.resize(out_shapes.size());
    for (size_t i = 0; i < out_shapes.size(); ++i) {
      n->out_shape[i].num_dims = static_cast<int>(out_shapes[i].size());
      for (size_t d = 0; d < out_shapes[i].size(); ++d) n->out_shape[i].dims[d] = out_shapes[i][d];
    }
    n->stage.input_shapes = n->in_shape.data();
    n->stage.output_shapes = n->out_shape.data();
    n->info.name = n->name.c_str();
    n->info.input_num = static_cast<int>(in_shapes.size());
    n->info.output_num = static_cast<int>(out_shapes.size());
    n->info.stage_num = 1;
    n->info.input_dtypes = n->in_dt.data();
    n->info.output_dtypes = n->out_dt.data();
    n->info.stages = &n->stage;
    fake_bm::nets.push_back(n.get());
    owned.push_back(std::move(n));
  }

  ~FakeNetHolder() {
    fake_bm::nets.clear();
  }
};

void populate_51_slim_nets(FakeNetHolder& h, int max_win, int qsa_groups) {
  for (int s = 0; s < 10; ++s) {
    std::vector<std::vector<int>> ins = {
        {1, 1, 8192}, {1, 8192, 4}, {1, 32, 128, 128}, {1, 8192, 4}, {1, 32, 128, 128},
        {1, 8192, 4}, {1, 32, 128, 128}, {1, 1, 1, 64}, {1, 1, 1, 64}, {1, 1, 1, max_win + 1},
        {1, max_win, 2, 256}, {1, max_win, 2, 256}};
    std::vector<bm_data_type_t> idt(12, BM_BFLOAT16);
    std::vector<std::vector<int>> outs = {
        {1, 1, 8192}, {1, 8192, 4}, {1, 8192, 4}, {1, 8192, 4},
        {1, 1, 2, 256}, {1, 1, 2, 256}, {1, 1, 2048}};
    std::vector<bm_data_type_t> odt(7, BM_BFLOAT16);
    if (s == 0) {
      ins.push_back({1, 1, 2048});
      ins.push_back({1, 9, 8192});
      idt.push_back(BM_BFLOAT16);
      idt.push_back(BM_BFLOAT16);
      outs.push_back({1, 9, 8192});
      odt.push_back(BM_BFLOAT16);
    }
    h.add("qwen4_stage_" + std::to_string(s), ins, idt, outs, odt);
  }
  h.add("qwen4_lm_head", {{1, 1, 8192}}, {BM_BFLOAT16},
        {{1, 62080}, {1, 62080}, {1, 62080}, {1, 62080}, {1, 4}, {1, 4}},
        {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32, BM_INT32});
  for (int s = 0; s < 10; ++s) {
    h.add("qsa_group_" + std::to_string(s * 4 + 3),
          {{4, 2048}, {4, 64}, {4, 64}}, {BM_FLOAT32, BM_FLOAT32, BM_FLOAT32},
          {{4, 4, 128}, {1, 128}}, {BM_FLOAT32, BM_FLOAT32});
  }
  h.add("qsa_select",
        {{4, 128}, {qsa_groups, 128}, {1}}, {BM_FLOAT32, BM_FLOAT32, BM_FLOAT32},
        {{2051}}, {BM_INT32});
  h.add("qwen4_vision_stem", {{256, 1536}}, {BM_FLOAT32}, {{256, 1152}}, {BM_FLOAT32});
  for (int i = 0; i < 27; ++i) {
    h.add("qwen4_vision_" + std::to_string(i),
          {{256, 1152}, {256, 72}, {256, 72}}, {BM_FLOAT32, BM_FLOAT32, BM_FLOAT32},
          {{256, 1152}}, {BM_FLOAT32});
  }
  h.add("qwen4_vision_merger", {{256, 1152}}, {BM_FLOAT32}, {{64, 2048}}, {BM_FLOAT32});
}

void write_synthetic_ext_weights(const std::string& dir) {
  // Small synthetic ple_w4.bin (16 heads x 16 rows = 256 rows)
  PleW4Header ph{};
  ph.magic = kPleW4Magic;
  ph.version = kPleW4Version;
  ph.eos_id = 248044;
  ph.vocab_size = 248320;
  ph.num_heads = 16;
  ph.head_dim = 128;
  ph.row_stride = kPleW4RowStride;
  ph.data_offset = kPleW4HeaderBytes;
  ph.multipliers[0] = 3;
  ph.multipliers[1] = 5;
  ph.multipliers[2] = 7;
  for (int h = 0; h < 16; ++h) {
    ph.head_vocab_sizes[h] = 16;
    ph.head_offsets[h] = static_cast<uint64_t>(h * 16);
  }
  ph.total_rows = 256;
  std::ofstream pf(dir + "/ple_w4.bin", std::ios::binary);
  pf.write(reinterpret_cast<const char*>(&ph), sizeof(ph));
  std::vector<uint8_t> ple_data(256 * kPleW4RowStride, 0x11);
  pf.write(reinterpret_cast<const char*>(ple_data.data()), static_cast<std::streamsize>(ple_data.size()));
  pf.close();

  // Sparse embed_w8.bin (exact header + exact file size = 64 + 248320 * 2080, sparse zero blocks on disk!)
  EmbedW8Header eh{};
  eh.magic = kEmbedW8Magic;
  eh.version = kEmbedW8Version;
  eh.vocab_size = 248320;
  eh.hidden_size = 2048;
  eh.group_size = 128;
  eh.row_stride = 2080;
  eh.data_offset = kEmbedW8HeaderBytes;
  const std::string ep = dir + "/embed_w8.bin";
  std::ofstream ef(ep, std::ios::binary);
  ef.write(reinterpret_cast<const char*>(&eh), sizeof(eh));
  ef.close();
  int rc = ::truncate(ep.c_str(), static_cast<off_t>(64ull + 248320ull * 2080ull));
  (void)rc;
}

void test_engine_51_net_host_ion_alignment_and_cleanup() {
  char tmpl[] = "/tmp/q4f_test_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/slim51.bmodel";

  // 1) Host mode (default): verify 11-launch single-burst decode, 0 S2D/D2S ioctls in decode, 4KB alignment, clean unmap-before-free
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_51_slim_nets(nets, 2304, 576);
    ::setenv("CV_Q4F_PLE_MEM", "host", 1);

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304);
    CHECK(h != nullptr, "cv_q4f_open succeeds for 51-net CPU-PLE in host mode");
    CHECK(cv_q4f_net_count(h) == 51, "net count is 51");
    CHECK(fake_bm::missing_net_info_queries == 0, "optional net probing skips missing nets via bmrt_get_network_names");
    CHECK(fake_bm::unaligned_mmap_errors == 0, "all ION mmaps are 4KB page aligned");
    CHECK(fake_bm::mmap_nocache_calls > 0 && fake_bm::mmap_cached_calls > 0, "uses both WC and Cached ION mmaps");

    // Measure single-token decode burst and ioctl counts
    fake_bm::launches.clear();
    fake_bm::syncs = 0;
    fake_bm::s2d_partial_calls = 0;
    fake_bm::d2s_partial_calls = 0;
    int32_t tok = 42;
    int next_tok = -1;
    CHECK(cv_q4f_append(h, &tok, 1, nullptr, nullptr, 0, &next_tok, nullptr), "1-token decode succeeds");
    CHECK(fake_bm::launches.size() == 11, "single decode emits EXACTLY 11 TPU launches (stage_0..9 + lm_head)");
    CHECK(fake_bm::syncs == 1, "single decode does EXACTLY 1 bm_thread_sync (single burst!)");
    CHECK(fake_bm::s2d_partial_calls == 0, "single decode uses ZERO bm_memcpy_s2d_partial ioctls!");
    CHECK(fake_bm::d2s_partial_calls == 0, "single decode uses ZERO bm_memcpy_d2s_partial ioctls!");
    CHECK(fake_bm::invalidate_partial_calls >= 2, "single decode invalidates Cached mmap argmax buffers");

    // Verify CPU vision prep path (no vision_normalize / vision_positions TPU nets needed)
    std::vector<float> pix(256 * 1536, 127.5f), vout(64 * 2048, 0.0f);
    CHECK(cv_q4f_image(h, pix.data(), vout.data()), "run_image works with CPU vision_normalize + vision_positions");

    // Snapshot + restore + corrupt snapshot rejection
    size_t ssz = cv_q4f_snapshot_size(h);
    std::vector<uint8_t> snap(ssz);
    size_t written = 0;
    CHECK(cv_q4f_snapshot_save(h, snap.data(), snap.size(), &written) && written == ssz, "snapshot save succeeds");
    CHECK(cv_q4f_snapshot_restore(h, snap.data(), snap.size()), "snapshot restore succeeds");
    snap[0] ^= 0xFF;
    CHECK(!cv_q4f_snapshot_restore(h, snap.data(), snap.size()), "corrupt snapshot magic rejected");

    cv_q4f_close(h);
    CHECK(fake_bm::active_mmaps.empty(), "cv_q4f_close unmaps every ION mmap");
    CHECK(fake_bm::active_allocs.empty(), "cv_q4f_close frees every ION alloc");
    CHECK(fake_bm::free_while_mapped_errors == 0, "every ION buffer unmapped BEFORE free");
  }

  // 2) ION mode: verify 16 per-head ION Cached mmaps + embed ION Cached mmap + clean unmap-before-free
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_51_slim_nets(nets, 2304, 576);
    ::setenv("CV_Q4F_PLE_MEM", "ion", 1);

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304);
    CHECK(h != nullptr, "cv_q4f_open succeeds for 51-net CPU-PLE in ion mode");
    CHECK(fake_bm::unaligned_mmap_errors == 0, "ion mode: all 16 PLE heads + embed 4KB aligned");
    int32_t toks[4] = {10, 20, 30, 40};
    int next_tok = -1;
    CHECK(cv_q4f_append(h, toks, 4, nullptr, nullptr, 0, &next_tok, nullptr), "ion mode prefill succeeds");
    cv_q4f_close(h);
    CHECK(fake_bm::active_mmaps.empty(), "ion mode close unmaps every ION mmap (incl. 16 PLE heads + embed)");
    CHECK(fake_bm::active_allocs.empty(), "ion mode close frees every ION alloc");
    CHECK(fake_bm::free_while_mapped_errors == 0, "ion mode: every buffer unmapped BEFORE free");
  }

  // 3) Failure rollback path: inject mmap failure mid-open and verify ZERO leaked mmaps or allocs!
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_51_slim_nets(nets, 2304, 576);
    ::setenv("CV_Q4F_PLE_MEM", "host", 1);
    fake_bm::fail_next_mmap = true;
    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304);
    CHECK(h == nullptr, "open fails cleanly when ION mmap fails");
    CHECK(fake_bm::active_mmaps.empty(), "rollback unmaps all earlier ION mmaps");
    CHECK(fake_bm::active_allocs.empty(), "rollback frees all earlier ION allocs");
    CHECK(fake_bm::free_while_mapped_errors == 0, "rollback unmaps BEFORE free");
  }

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

}  // namespace

int main() {
  test_fp16_and_bf16();
  test_ple_hash_and_w4_unpack();
  test_embed_w8_unpack();
  test_mrope_1d_and_3d();
  test_engine_51_net_host_ion_alignment_and_cleanup();
  std::printf("test_qwen4_fast_engine: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
