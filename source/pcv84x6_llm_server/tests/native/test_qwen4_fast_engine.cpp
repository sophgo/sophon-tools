// Host-side unit tests for Qwen4 Tier 1+2+3 (CPU PLE W4, W8 Embedding, 1D/3D M-RoPE, ION mmap alignment & cleanup).
#include "bf16_fixture.h"
#include "fake_bm.h"
#include "qwen4_cpu_ops.hpp"
#include "qwen4_expert.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <numeric>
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
struct CvQ4fPleStats {
  uint64_t lookups;
  uint64_t hits;
  uint64_t misses;
  uint64_t pread_calls;
  uint64_t pread_bytes;
  uint64_t decode_steps;
  uint64_t prefill_tokens;
  double last_decode_ple_us;
  double last_prefill_ple_us;
  uint64_t cache_capacity_rows;
  uint64_t cache_used_rows;
  uint64_t cache_bytes;
  uint64_t bigram_lookups;
  uint64_t bigram_hits;
  uint64_t trigram_lookups;
  uint64_t trigram_hits;
  uint64_t io_uring_active;
  uint64_t direct_align_bytes;
  uint64_t warmup_loaded_rows;
  uint64_t warmup_done;
  uint64_t spec_steps;
  uint64_t spec_cand_hits;
  uint64_t spec_prefetch_rows;
  uint64_t spec_rescued_rows;
  uint64_t spec_budget_cutoffs;
};
void cv_q4f_ple_stats(void* handle, CvQ4fPleStats* out_stats);
void cv_q4f_ple_stats_reset(void* handle);
bool cv_q4f_ple_save_hot_cache(void* handle, const char* path_opt);
bool cv_q4f_ple_wait_warmup(void* handle, int timeout_ms);
bool cv_q4f_supports_batch(void* handle);
int cv_q4f_batch_limit(void* handle);
bool cv_q4f_step_batch(void*, int, const int*, const int32_t*, int*);
int cv_q4f_session_create(void* handle);
bool cv_q4f_session_destroy(void* handle, int slot_id);
bool cv_q4f_session_select(void* handle, int slot_id);
size_t cv_q4f_session_state_bytes(void* handle);
size_t cv_q4f_kv_bytes_per_token(void* handle);
size_t cv_q4f_linear_state_bytes(void* handle);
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

  // 1) Explicit host mode: verify 11-launch single-burst decode, 0 S2D/D2S ioctls in decode, 4KB alignment, clean unmap-before-free
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_51_slim_nets(nets, 2304, 576);
    ::setenv("CV_Q4F_PLE_MEM", "host", 1);

    check_bf16_open(dir, 248320, 2048, [&] { return cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304); }, cv_q4f_close);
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
    CHECK(!cv_q4f_append(h, &tok, INT32_MAX, nullptr, nullptr, 0, &next_tok, nullptr),
          "reject overflowing context length");
    CHECK(!cv_q4f_append(h, &tok, 1, nullptr, nullptr, 0, nullptr, nullptr), "reject missing output");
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

  // PLEB uses the existing hash descriptor and raw 128-element BF16 rows.
  const auto path = dir + "/ple_bf16.bin";
  PleW4Header ph{};
  std::ifstream(dir + "/ple_w4.bin", std::ios::binary).read(reinterpret_cast<char*>(&ph), sizeof ph);
  ph.magic = 0x42454c50;
  ph.row_stride = 256;
  std::vector<uint16_t> rows(ph.total_rows * 128, 0x3f81);
  rows.back() = 0x8000;
  auto write_ple = [&] {
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(&ph), sizeof ph);
    f.write(reinterpret_cast<const char*>(rows.data()), rows.size() * 2);
  };
  write_ple();
  const uint8_t* heads[16];
  for (int i = 0; i < 16; ++i) heads[i] = reinterpret_cast<uint8_t*>(rows.data() + i * 16 * 128);
  uint16_t dst[2048]{};
  ple_lookup_token_bf16(ph, heads, 5, 0, 0, dst);
  CHECK(dst[0] == 0x3f81 && dst[2047] == 0x8000, "PLEB preserves every bit through the last head");
  {
    PleRowCache cache;
    cache.init(8192, 256);
    auto* last = reinterpret_cast<uint8_t*>(rows.data() + 255 * 128);
    cache.insert(255, last, true);
    const auto snap = dir + "/bf16.hot";
    CHECK(cache.save_hot_snapshot(snap, ph, 65792, 8192), "save BF16 hot row");
    cache.clear();
    cache.init(8192, 256);
    uint8_t result[256]{};
    CHECK(cache.load_hot_snapshot_chunked(snap, ph, 65792, nullptr, nullptr) &&
          cache.lookup(255, result) && !std::memcmp(result, last, 256), "restore full BF16 hot row");
    unlink(snap.c_str());
  }
  for (const char* mode : {"emmc_mmap", "emmc_direct"}) {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_51_slim_nets(nets, 2304, 576);
    setenv("CV_Q4F_PLE_MEM", mode, 1);
    setenv("CV_Q4F_PLE_IO_BACKEND", "pread", 1);
    setenv("CV_Q4F_PLE_CACHE_MB", "0", 1);
    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304);
    int32_t tokens[] = {5, 10, 5, 10};
    int next = -1;
    CHECK(h && cv_q4f_append(h, tokens, 4, nullptr, nullptr, 0, &next, nullptr), "BF16 PLE prefill");
    CHECK(h && cv_q4f_append(h, tokens, 1, nullptr, nullptr, 0, &next, nullptr), "BF16 PLE decode");
    if (h && std::string(mode) == "emmc_direct") {
      cv_q4f_ple_stats_reset(h);
      for (int i = 0; i < 16; ++i)
        CHECK(cv_q4f_append(h, tokens, 1, nullptr, nullptr, 0, &next, nullptr), "repeat uncached read");
      CvQ4fPleStats stats{};
      cv_q4f_ple_stats(h, &stats);
      CHECK(stats.pread_calls == 256 && stats.misses == 256, "all pread workers accounted before reuse");
    }
    unsetenv("CV_Q4F_PLE_IO_BACKEND");
    cv_q4f_close(h);
    CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(), "PLEB teardown");
    unsetenv("CV_Q4F_PLE_CACHE_MB");
  }
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_51_slim_nets(nets, 2304, 576);
    truncate(path.c_str(), 256);
    CHECK(!cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304), "reject truncated PLEB");
    ph.eos_id = ph.vocab_size;
    write_ple();
    CHECK(!cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304), "reject out of vocabulary PLEB eos");
    ph.eos_id = 248044;
    ph.head_offsets[15] = UINT64_MAX;
    write_ple();
    CHECK(!cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304), "reject malformed PLEB");
    CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(), "PLEB rollback");
  }
  unlink(path.c_str());
  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void write_synthetic_trans_table(const std::string& path, uint32_t vocab_size) {
  constexpr uint32_t kUniK = 6;
  PleTransHeader hdr{};
  hdr.magic = kPleTransMagic;
  hdr.version = kPleTransVersion;
  hdr.vocab_size = vocab_size;
  hdr.unigram_k = kUniK;
  hdr.bigram_k = kPleTransBigramK;
  hdr.unigram_offset = sizeof(PleTransHeader);

  std::vector<uint32_t> uni(size_t(vocab_size) * kUniK, kPleTransInvalidTok);
  // Token 10 -> predicts [20, 30, 40], Token 20 -> predicts [30, 40]
  uni[10 * kUniK + 0] = 20;
  uni[10 * kUniK + 1] = 30;
  uni[10 * kUniK + 2] = 40;
  uni[20 * kUniK + 0] = 30;
  uni[20 * kUniK + 1] = 40;

  std::vector<PleTransBigramEntry> bi;
  PleTransBigramEntry e0{};
  e0.key = (uint64_t(10u) << 32) | 20u;
  e0.cands[0] = 30;
  e0.cands[1] = 50;
  e0.cands[2] = kPleTransInvalidTok;
  e0.cands[3] = kPleTransInvalidTok;
  bi.push_back(e0);

  PleTransBigramEntry e1{};
  e1.key = (uint64_t(20u) << 32) | 30u;
  e1.cands[0] = 40;
  e1.cands[1] = 60;
  e1.cands[2] = kPleTransInvalidTok;
  e1.cands[3] = kPleTransInvalidTok;
  bi.push_back(e1);

  hdr.num_bigram_entries = static_cast<uint32_t>(bi.size());
  hdr.bigram_offset = hdr.unigram_offset + uni.size() * sizeof(uint32_t);
  hdr.file_bytes = hdr.bigram_offset + bi.size() * sizeof(PleTransBigramEntry);

  std::ofstream out(path, std::ios::binary);
  out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
  out.write(reinterpret_cast<const char*>(uni.data()), static_cast<std::streamsize>(uni.size() * sizeof(uint32_t)));
  out.write(reinterpret_cast<const char*>(bi.data()), static_cast<std::streamsize>(bi.size() * sizeof(PleTransBigramEntry)));
}

void test_ple_header_rejects_int3() {
  PleW4Header ph{};
  ph.magic = 0x504C4533u;  // "PLE3" MUST be rejected!
  ph.version = kPleW4Version;
  ph.num_heads = 16;
  ph.head_dim = 128;
  ph.row_stride = 50;
  ph.data_offset = kPleW4HeaderBytes;
  ph.total_rows = 256;
  for (int h = 0; h < 16; ++h) {
    ph.head_vocab_sizes[h] = 16;
    ph.head_offsets[h] = static_cast<uint64_t>(h * 16);
  }
  CHECK(!validate_ple_header(ph, kPleW4HeaderBytes + 256ull * 50ull), "PLE3 header strictly rejected (zero INT3)");
  ph.magic = kPleW4Magic;
  CHECK(!validate_ple_header(ph, kPleW4HeaderBytes + 256ull * 50ull), "non-66B row_stride strictly rejected");
}

void test_bigram_priority_row_cache_and_snapshot() {
  // 1) Dual-partition isolation: flooding Trigram keys must NEVER evict Bigram keys!
  PleRowCache cache;
  constexpr uint32_t kBoundary = 100000u;
  // 2 sets = 1128 B total -> 1 set Bigram (8 ways) + 1 set Trigram (8 ways)
  cache.init(1128ull, kPleW4RowStride, kBoundary, 50);
  CHECK(cache.enabled() && cache.is_dual_partition(), "dual-partition Bigram/Trigram cache enabled");
  CHECK(cache.bigram_capacity_rows() == 8 && cache.trigram_capacity_rows() == 8, "exact 8+8 split");

  uint8_t row[kPleW4RowStride], out[kPleW4RowStride];
  for (uint32_t k = 0; k < 8; ++k) {
    std::memset(row, static_cast<int>(k + 10), kPleW4RowStride);
    cache.insert(k, row, /*mark_ref=*/true);
  }
  // Flood Trigram partition with 200 cold keys (>= kBoundary)
  for (uint32_t k = kBoundary; k < kBoundary + 200; ++k) {
    std::memset(row, static_cast<int>((k & 0x7Fu) + 1), kPleW4RowStride);
    cache.insert(k, row, /*mark_ref=*/true);
  }
  bool all_bigrams_survived = true;
  for (uint32_t k = 0; k < 8; ++k) {
    if (!cache.lookup(k, out) || out[0] != static_cast<uint8_t>(k + 10)) all_bigrams_survived = false;
  }
  CHECK(all_bigrams_survived, "Trigram burst never evicts protected Bigram partition");

  // A VPP mapping is CPU-only. Tags must be reset on reuse and the two
  // partitions must not overlap even when the row budget rounds down.
  {
    const auto payload = PleRowCache::payload_bound(1129, kPleW4RowStride);
    CHECK(payload == 16 * kPleW4RowStride, "VPP payload excludes host metadata");
    std::vector<uint8_t> backing(payload + 2, 0xa5);
    PleRowCache mapped;
    CHECK(!mapped.init(1129, kPleW4RowStride, kBoundary, 50, backing.data()+1, payload-1),
          "undersized external cache rejected");
    CHECK(!mapped.enabled(), "failed mapping did not publish capacities");
    CHECK(mapped.init(1129, kPleW4RowStride, kBoundary, 50, backing.data()+1, payload),
          "external cache accepts exact storage");
    CHECK(mapped.memory_bytes() == 1128 && mapped.capacity_rows() == 16,
          "mapped row capacity matches host cache");
    for (unsigned j = 0; j < 16; ++j) {
      std::memset(row, int(j + 1), sizeof(row));
      mapped.insert((j < 8 ? 0 : kBoundary) + j, row, true);
    }
    for (unsigned j = 0; j < 16; ++j) {
      CHECK(mapped.lookup((j < 8 ? 0 : kBoundary) + j, out) &&
                out[0] == j + 1 && out[sizeof(out)-1] == j + 1, "mapped partitions do not alias");
    }
    CHECK(backing.front() == 0xa5 && backing.back() == 0xa5, "mapping bounds");
    mapped.clear();
    CHECK(mapped.init(1129, kPleW4RowStride, 0, 0, backing.data()+1, payload) &&
              !mapped.contains(0), "no stale cache hits after remap");
  }

  // 2) Speculative insert (mark_ref=false) evicted BEFORE hot rows (mark_ref=true)
  PleRowCache tiny;
  tiny.init(564ull, kPleW4RowStride, 0, 0);  // single set, 8 ways
  for (uint32_t k = 0; k < 6; ++k) {
    std::memset(row, static_cast<int>(k + 1), kPleW4RowStride);
    tiny.insert(k, row, /*mark_ref=*/true);
  }
  for (uint32_t k = 6; k < 8; ++k) {
    std::memset(row, static_cast<int>(k + 1), kPleW4RowStride);
    tiny.insert(k, row, /*mark_ref=*/false);  // speculative unhit rows
  }
  // Insert 2 new real rows -> should evict keys 6 & 7, keeping all 0..5 hot!
  for (uint32_t k = 100; k < 102; ++k) {
    std::memset(row, static_cast<int>(k), kPleW4RowStride);
    tiny.insert(k, row, /*mark_ref=*/true);
  }
  bool hot_kept = true;
  for (uint32_t k = 0; k < 6; ++k) {
    if (!tiny.contains(k)) hot_kept = false;
  }
  CHECK(hot_kept && !tiny.contains(6) && !tiny.contains(7),
        "speculative (mark_ref=false) rows evict before referenced hot rows");

  // 3) Snapshot save, reload, and corruption detection
  char tmpl[] = "/tmp/q4f_snap_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for hot snapshot");
  if (tdir) {
    std::string dir(tdir);
    PleW4Header hdr{};
    hdr.magic = kPleW4Magic;
    hdr.version = kPleW4Version;
    hdr.eos_id = 248044;
    hdr.vocab_size = 248320;
    hdr.num_heads = 16;
    hdr.head_dim = 128;
    hdr.row_stride = kPleW4RowStride;
    hdr.data_offset = kPleW4HeaderBytes;
    hdr.multipliers[0] = 3;
    hdr.multipliers[1] = 5;
    hdr.multipliers[2] = 7;
    for (int h = 0; h < 16; ++h) {
      hdr.head_vocab_sizes[h] = 20000;
      hdr.head_offsets[h] = static_cast<uint64_t>(h * 20000);
    }
    hdr.total_rows = 320000;
    const uint64_t fbytes = kPleW4HeaderBytes + hdr.total_rows * kPleW4RowStride;
    const std::string snap_path = dir + "/hot.bin";
    CHECK(cache.save_hot_snapshot(snap_path, hdr, fbytes, 1024ull * 1024ull), "atomic hot snapshot save succeeds");

    PleRowCache reloaded;
    reloaded.init(1128ull, kPleW4RowStride, kBoundary, 50);
    uint64_t loaded = 0;
    CHECK(reloaded.load_hot_snapshot_chunked(snap_path, hdr, fbytes, nullptr, nullptr, &loaded),
          "hot snapshot chunked load succeeds");
    CHECK(loaded == 16 && reloaded.lookup(3, out) && out[0] == 13, "reloaded snapshot restores exact 66B rows");

    // Tamper 1 payload byte -> checksum must reject!
    {
      std::fstream f(snap_path, std::ios::in | std::ios::out | std::ios::binary);
      f.seekg(static_cast<std::streamoff>(sizeof(PleHotCacheHeader) + 10));
      char b = 0;
      f.read(&b, 1);
      b ^= 0x5A;
      f.seekp(static_cast<std::streamoff>(sizeof(PleHotCacheHeader) + 10));
      f.write(&b, 1);
    }
    PleRowCache bad_reload;
    bad_reload.init(1128ull, kPleW4RowStride, kBoundary, 50);
    CHECK(!bad_reload.load_hot_snapshot_chunked(snap_path, hdr, fbytes, nullptr, nullptr, &loaded),
          "corrupted hot snapshot payload checksum rejected");
    CHECK(!bad_reload.used_rows() && !loaded, "corrupt rows never become visible to inference");

    ::unlink(snap_path.c_str());
    ::rmdir(dir.c_str());
  }
}

void test_trans_table_and_session_tracker() {
  char tmpl[] = "/tmp/q4f_trans_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for trans table");
  if (!tdir) return;
  std::string path = std::string(tdir) + "/ple_trans_v1.bin";
  write_synthetic_trans_table(path, 248320);

  PleTransTable tbl;
  CHECK(tbl.open(path) && tbl.is_open(), "PleTransTable opens synthetic PLTR binary");
  int32_t out[6]{};
  size_t nb = tbl.lookup_bigram(10, 20, out, 4);
  CHECK(nb == 2 && out[0] == 30 && out[1] == 50, "PleTransTable bigram binary search exact");
  size_t nu = tbl.lookup_unigram(10, out, 6);
  CHECK(nu == 3 && out[0] == 20 && out[1] == 30 && out[2] == 40, "PleTransTable O(1) unigram lookup exact");
  CHECK(tbl.lookup_bigram(99, 99, out, 4) == 0, "PleTransTable absent bigram returns 0");
  tbl.close();
  for (const uint64_t off : {UINT64_MAX - 3, uint64_t(65)}) {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(offsetof(PleTransHeader, unigram_offset));
    f.write(reinterpret_cast<const char*>(&off), sizeof off);
    f.close();
    CHECK(!tbl.open(path), "reject wrapped or unaligned transition table offsets");
  }

  SessionTransitionTracker st;
  st.record(1, 2, 3);
  st.record(1, 2, 4);
  st.record(1, 2, 3);  // promotes 3 back to MRU[0]
  size_t sb = st.lookup_bigram(1, 2, out, 4);
  CHECK(sb == 2 && out[0] == 3 && out[1] == 4, "SessionTransitionTracker MRU bigram order exact");
  size_t su = st.lookup_unigram(2, out, 4);
  CHECK(su == 2 && out[0] == 3 && out[1] == 4, "SessionTransitionTracker MRU unigram order exact");

  ::unlink(path.c_str());
  ::rmdir(tdir);
}

void test_engine_emmc_async_io_uring_warmup_and_spec() {
  char tmpl[] = "/tmp/q4f_opt_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for emmc async opt");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  write_synthetic_trans_table(dir + "/ple_trans_v1.bin", 248320);
  std::string bmodel_path = dir + "/slim51.bmodel";
  std::string hot_path = dir + "/.ple_hot_cache_v1.bin";
  ::setenv("CV_Q4F_ALLOW_NONDIRECT", "1", 1);

  // A stock W4 volume must read PLE on demand within the 256 MiB row budget.
  for (const char* cache_mb : {"", "invalid"}) {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_51_slim_nets(nets, 2304, 576);
    ::unsetenv("CV_Q4F_PLE_MEM");
    if (*cache_mb) ::setenv("CV_Q4F_PLE_CACHE_MB", cache_mb, 1);
    else ::unsetenv("CV_Q4F_PLE_CACHE_MB");
    ::unsetenv("CV_Q4F_PLE_CACHE_VPP");
    ::setenv("CV_Q4F_PLE_HOT_CACHE", "off", 1);
    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304);
    CHECK(h != nullptr, "open W4 volume with default PLE settings");
    if (h) {
      int32_t tok = 42;
      int next_tok = -1;
      CHECK(cv_q4f_append(h, &tok, 1, nullptr, nullptr, 0, &next_tok, nullptr), "default W4 decode");
      CvQ4fPleStats st{};
      cv_q4f_ple_stats(h, &st);
      CHECK(st.direct_align_bytes && st.pread_bytes && st.cache_used_rows, "default W4 reads and caches PLE rows");
      CHECK(st.cache_bytes > (255ull << 20) && st.cache_bytes <= (256ull << 20), "default 256 MiB PLE cache");
      cv_q4f_close(h);
      CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(), "default W4 releases ION");
    }
  }

  // 1) io_uring / pread fallback + 512B vs 4096B + multi-chunk double-buffered Prefill + QSA async lookahead
  for (const char* backend : {"auto", "pread"}) {
    for (const char* align_s : {"512", "4096"}) {
      fake_bm::reset();
      FakeNetHolder nets;
      populate_51_slim_nets(nets, 2304, 576);
      ::setenv("CV_Q4F_PLE_MEM", "emmc_direct", 1);
      ::setenv("CV_Q4F_PLE_CACHE_MB", "1", 1);
      ::setenv("CV_Q4F_PLE_IO_THREADS", "2", 1);
      ::setenv("CV_Q4F_PLE_IO_BACKEND", backend, 1);
      ::setenv("CV_Q4F_PLE_DIRECT_ALIGN", align_s, 1);
      ::setenv("CV_Q4F_PLE_PREFILL_ASYNC", "1", 1);
      ::setenv("CV_Q4F_PLE_HOT_CACHE", "off", 1);
      ::setenv("CV_Q4F_PLE_SPEC_PREFETCH", "0", 1);

      void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304);
      CHECK(h != nullptr, "open succeeds in emmc_direct io_uring/pread + align mode");
      CvQ4fPleStats st{};
      cv_q4f_ple_stats(h, &st);
      CHECK(st.cache_bytes > 0 && st.cache_bytes <= (1ull << 20), "explicit 1 MiB PLE cache");
      if (std::strcmp(backend, "pread") == 0) {
        CHECK(st.io_uring_active == 0, "pread backend forces io_uring_active=0");
      }
      CHECK(st.direct_align_bytes == 512 || st.direct_align_bytes == 4096, "direct_align_bytes valid");

      // Multi-chunk causal prefill (160 tokens => 3 chunks: 64 + 64 + 32, exercises double-buffered overlap!)
      std::vector<int32_t> toks(160);
      for (int i = 0; i < 160; ++i) toks[i] = 10 + (i % 50);
      int next_tok = -1;
      CHECK(cv_q4f_append(h, toks.data(), static_cast<int>(toks.size()), nullptr, nullptr, 0, &next_tok, nullptr),
            "160-token double-buffered causal prefill succeeds");
      CHECK(cv_q4f_length(h) == 160, "length == 160 after double-buffered causal prefill");
      cv_q4f_ple_stats(h, &st);
      CHECK(st.prefill_tokens == 160 && st.bigram_lookups == st.trigram_lookups && st.lookups == 160u * 16u,
            "prefill telemetry tracks bigram/trigram split accurately");
      cv_q4f_close(h);
      CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(), "close cleans ION");
    }
  }

  // 2) QSA async lookahead prefill (crossing pos >= 2051 -> 2060 tokens!)
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_51_slim_nets(nets, 2304, 576);
    ::setenv("CV_Q4F_PLE_MEM", "emmc_direct", 1);
    ::setenv("CV_Q4F_PLE_CACHE_MB", "1", 1);
    ::setenv("CV_Q4F_PLE_IO_BACKEND", "auto", 1);
    ::setenv("CV_Q4F_PLE_PREFILL_ASYNC", "1", 1);
    ::setenv("CV_Q4F_PLE_HOT_CACHE", "off", 1);
    ::setenv("CV_Q4F_PLE_SPEC_PREFETCH", "0", 1);

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304);
    CHECK(h != nullptr, "open succeeds for QSA async lookahead test");
    std::vector<int32_t> toks(2060);
    for (int i = 0; i < 2060; ++i) toks[i] = 10 + (i % 100);
    int next_tok = -1;
    CHECK(cv_q4f_append(h, toks.data(), static_cast<int>(toks.size()), nullptr, nullptr, 0, &next_tok, nullptr),
          "2060-token prefill crossing QSA threshold with async lookahead succeeds");
    CHECK(cv_q4f_length(h) == 2060, "length == 2060 after QSA async prefill");
    cv_q4f_close(h);
    CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(), "QSA async close cleans ION");
  }

  // 3) Hot-cache snapshot save & background warmup reload (0 preads on warm tokens!)
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_51_slim_nets(nets, 2304, 576);
    ::setenv("CV_Q4F_PLE_MEM", "emmc_direct", 1);
    ::setenv("CV_Q4F_PLE_CACHE_MB", "1", 1);
    ::setenv("CV_Q4F_PLE_HOT_CACHE", hot_path.c_str(), 1);
    ::setenv("CV_Q4F_PLE_SPEC_PREFETCH", "0", 1);

    void* h1 = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304);
    CHECK(h1 != nullptr, "open h1 for snapshot save");
    int32_t seq[3] = {10, 20, 30};
    int next_tok = -1;
    CHECK(cv_q4f_append(h1, seq, 3, nullptr, nullptr, 0, &next_tok, nullptr), "populate cache in h1");
    CHECK(cv_q4f_ple_save_hot_cache(h1, hot_path.c_str()), "cv_q4f_ple_save_hot_cache succeeds");
    cv_q4f_close(h1);

    // Reopen fresh engine h2 -> background warmup streams hot_path sequentially!
    fake_bm::reset();
    FakeNetHolder nets2;
    populate_51_slim_nets(nets2, 2304, 576);
    void* h2 = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304);
    CHECK(h2 != nullptr, "open h2 with background warmup");
    CHECK(cv_q4f_ple_wait_warmup(h2, 5000), "background warmup completes promptly");
    cv_q4f_ple_stats_reset(h2);
    CHECK(cv_q4f_append(h2, &seq[0], 1, nullptr, nullptr, 0, &next_tok, nullptr), "warmed decode step succeeds");
    CvQ4fPleStats st{};
    cv_q4f_ple_stats(h2, &st);
    CHECK(st.warmup_done == 1 && st.warmup_loaded_rows > 0, "warmup telemetry reports loaded rows");
    CHECK(st.hits == 16 && st.misses == 0 && st.pread_calls == 0,
          "warmed token hits 16/16 rows with 0 preads after background warmup");
    cv_q4f_close(h2);
  }

  // 4) Decode speculative prefetch + strict deadline cutoff protection (budget=0 ms vs budget=16 ms)
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_51_slim_nets(nets, 2304, 576);
    ::setenv("CV_Q4F_PLE_MEM", "emmc_direct", 1);
    ::setenv("CV_Q4F_PLE_CACHE_MB", "1", 1);
    ::setenv("CV_Q4F_PLE_HOT_CACHE", "off", 1);
    ::setenv("CV_Q4F_PLE_SPEC_PREFETCH", "1", 1);
    ::setenv("CV_Q4F_PLE_SPEC_BUDGET_MS", "0", 1);  // hard cutoff: must NOT issue speculative reads!

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304);
    CHECK(h != nullptr, "open succeeds with spec budget=0");
    int32_t t10 = 10, t20 = 20;
    int next_tok = -1;
    CHECK(cv_q4f_append(h, &t10, 1, nullptr, nullptr, 0, &next_tok, nullptr), "step 1 with budget=0");
    CHECK(cv_q4f_append(h, &t20, 1, nullptr, nullptr, 0, &next_tok, nullptr), "step 2 with budget=0");
    CvQ4fPleStats st{};
    cv_q4f_ple_stats(h, &st);
    CHECK(st.spec_prefetch_rows == 0 && st.spec_budget_cutoffs >= 1,
          "spec_budget_ms=0 enforces strict deadline cutoff with 0 speculative reads");
    cv_q4f_close(h);
  }
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_51_slim_nets(nets, 2304, 576);
    ::setenv("CV_Q4F_PLE_MEM", "emmc_direct", 1);
    ::setenv("CV_Q4F_PLE_CACHE_MB", "1", 1);
    ::setenv("CV_Q4F_PLE_HOT_CACHE", "off", 1);
    ::setenv("CV_Q4F_PLE_SPEC_PREFETCH", "1", 1);
    ::setenv("CV_Q4F_PLE_SPEC_BUDGET_MS", "16", 1);
    ::setenv("CV_Q4F_PLE_SPEC_TOPK", "6", 1);

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 2304);
    CHECK(h != nullptr, "open succeeds with spec budget=16");
    int32_t seq[4] = {10, 20, 30, 40};
    int next_tok = -1;
    for (int i = 0; i < 4; ++i) {
      CHECK(cv_q4f_append(h, &seq[i], 1, nullptr, nullptr, 0, &next_tok, nullptr), "spec decode step succeeds");
    }
    CvQ4fPleStats st{};
    cv_q4f_ple_stats(h, &st);
    CHECK(st.spec_steps >= 2 && st.spec_cand_hits >= 2,
          "static transition table predicts next tokens (10->20->30->40) during decode");
    // A busy reader can suppress I/O, but every 10 -> 20 prediction still counts.
    for (int i = 0; i < 8; ++i) {
      CHECK(cv_q4f_append(h, seq, 1, nullptr, nullptr, 0, &next_tok, nullptr), "predict 20");
      cv_q4f_ple_stats_reset(h);
      CHECK(cv_q4f_append(h, seq + 1, 1, nullptr, nullptr, 0, &next_tok, nullptr), "consume 20");
      cv_q4f_ple_stats(h, &st);
      CHECK(st.spec_steps == 1 && st.spec_cand_hits == 1, "fresh prediction on every step");
    }
    cv_q4f_close(h);
    CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(), "spec close cleans ION");
  }

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_PLE_CACHE_MB");
  ::unsetenv("CV_Q4F_PLE_IO_THREADS");
  ::unsetenv("CV_Q4F_PLE_IO_BACKEND");
  ::unsetenv("CV_Q4F_PLE_DIRECT_ALIGN");
  ::unsetenv("CV_Q4F_PLE_PREFILL_ASYNC");
  ::unsetenv("CV_Q4F_PLE_HOT_CACHE");
  ::unsetenv("CV_Q4F_PLE_SPEC_PREFETCH");
  ::unsetenv("CV_Q4F_PLE_SPEC_BUDGET_MS");
  ::unsetenv("CV_Q4F_PLE_SPEC_TOPK");
  ::unsetenv("CV_Q4F_ALLOW_NONDIRECT");
  ::unlink(hot_path.c_str());
  ::unlink((dir + "/ple_trans_v1.bin").c_str());
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void populate_113_batched_prefill_nets(FakeNetHolder& h, int max_win, int qsa_groups) {
  const std::vector<int> pf_lens = {64, 256, 512, 2048};
  for (int s = 0; s < 10; ++s) {
    // conv_packed=true, ple_hist_first=true on stage_0 (IO_TAG layout!)
    std::vector<std::vector<int>> ins = {
        {1, 1, 8192}, {3, 4, 8192}, {1, 32, 128, 128}, {1, 32, 128, 128}, {1, 32, 128, 128},
        {1, 1, 1, 64}, {1, 1, 1, 64}, {1, 1, 1, max_win + 1},
        {1, max_win, 2, 256}, {1, max_win, 2, 256}};
    std::vector<bm_data_type_t> idt(10, BM_BFLOAT16);
    std::vector<std::vector<int>> outs = {
        {1, 1, 8192}, {3, 4, 8192}, {1, 1, 2, 256}, {1, 1, 2, 256}};
    std::vector<bm_data_type_t> odt(4, BM_BFLOAT16);
    if (s == 0) {
      ins.push_back({1, 1, 2048});
      ins.push_back({1, 9, 8192});
      idt.push_back(BM_BFLOAT16);
      idt.push_back(BM_BFLOAT16);
      outs.push_back({1, 9, 8192});  // ple_hist_out BEFORE attn_mixed
      outs.push_back({1, 1, 2048});
      odt.push_back(BM_BFLOAT16);
      odt.push_back(BM_BFLOAT16);
    } else {
      outs.push_back({1, 1, 2048});
      odt.push_back(BM_BFLOAT16);
    }
    h.add("qwen4_stage_" + std::to_string(s), ins, idt, outs, odt);

    for (int j = 0; j < 3; ++j) {
      const int lid = s * 4 + j;
      const bool has_ple = (lid == 1);
      std::vector<std::vector<std::vector<int>>> s_in, s_out;
      for (int L : pf_lens) {
        std::vector<std::vector<int>> li = {
            {1, L, 8192}, {1, 4, 8192}, {1, 32, 128, 128},
            {1, 1, 64, 64}, {1, 1, 64, 64}, {6, 1, 64, 64}, {1, 1, 64, 64}};
        std::vector<std::vector<int>> lo = {{1, L, 8192}, {1, 4, 8192}, {1, 32, 128, 128}};
        if (has_ple) {
          li.push_back({1, L, 2048});
          li.push_back({1, 9, 8192});
          lo.push_back({1, 9, 8192});
        }
        s_in.push_back(li);
        s_out.push_back(lo);
      }
      h.add_multi("qwen4_pf_L" + std::to_string(lid),
                  s_in, std::vector<bm_data_type_t>(has_ple ? 9 : 7, BM_BFLOAT16),
                  s_out, std::vector<bm_data_type_t>(has_ple ? 4 : 3, BM_BFLOAT16));
    }
    const int alid = s * 4 + 3;
    std::vector<std::vector<std::vector<int>>> a_in, a_out, pre_in, pre_out, post_in, post_out;
    for (int L : pf_lens) {
      a_in.push_back({{1, L, 8192}, {1, L, 1, 64}, {1, L, 1, 64}, {128, 128}});
      a_out.push_back({{1, L, 8192}, {1, L, 2, 256}, {1, L, 2, 256}, {1, L, 2048}});
      pre_in.push_back({{1, L, 8192}, {1, L, 1, 64}, {1, L, 1, 64}});
      pre_out.push_back({{1, L, 16, 256}, {1, L, 2, 256}, {1, L, 2, 256}, {1, L, 4096}, {1, L, 4}, {1, L, 2048}});
      post_in.push_back({{1, L, 8192}, {1, L, 4096}, {1, L, 4096}, {1, L, 4}});
      post_out.push_back({{1, L, 8192}});
    }
    h.add_multi("qwen4_pf_L" + std::to_string(alid), a_in,
                {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32}, a_out,
                {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16});
    h.add_multi("qwen4_pf_L" + std::to_string(alid) + "_pre", pre_in,
                {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16}, pre_out,
                {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16});
    h.add_multi("qwen4_pf_L" + std::to_string(alid) + "_post", post_in,
                {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16}, post_out, {BM_BFLOAT16});
  }
  h.add("qwen4_lm_head", {{1, 1, 8192}}, {BM_BFLOAT16},
        {{1, 62080}, {1, 62080}, {1, 62080}, {1, 62080}, {1, 4}, {1, 4}},
        {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32, BM_INT32});
  h.add_multi("qwen4_pf_fa",
              {{{1, 64, 16, 256}, {1, 2112, 2, 256}, {1, 2112, 2, 256}, {1, 1, 64, 2112}},
               {{1, 256, 16, 256}, {1, 2304, 2, 256}, {1, 2304, 2, 256}, {1, 1, 256, 2304}},
               {{1, 512, 16, 256}, {1, 2560, 2, 256}, {1, 2560, 2, 256}, {1, 1, 512, 2560}}},
              {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
              {{{1, 64, 4096}}, {{1, 256, 4096}}, {{1, 512, 4096}}}, {BM_BFLOAT16});
  h.add_multi("qwen4_qsa_score",
              {{{64, 4, 128}, {1024, 128}}, {{64, 4, 128}, {4096, 128}},
               {{256, 4, 128}, {1024, 128}}, {{256, 4, 128}, {4096, 128}}},
              {BM_FLOAT32, BM_FLOAT32},
              {{{1024}}, {{4096}}, {{1024}}, {{4096}}}, {BM_FLOAT32});
  for (int s = 0; s < 10; ++s) {
    h.add_multi("qsa_group_" + std::to_string(s * 4 + 3),
                {{{4, 2048}, {4, 64}, {4, 64}}, {{256, 2048}, {256, 64}, {256, 64}}},
                {BM_FLOAT32, BM_FLOAT32, BM_FLOAT32},
                {{{4, 4, 128}, {1, 128}}, {{256, 4, 128}, {64, 128}}},
                {BM_FLOAT32, BM_FLOAT32});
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

void test_engine_batched_prefill_gate1_and_gate2() {
  char tmpl[] = "/tmp/q4f_bpf_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for batched prefill");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/batched113.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  populate_113_batched_prefill_nets(nets, 2304, 4096);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
  CHECK(h != nullptr, "cv_q4f_open succeeds for 113-net batched prefill + QSA");
  CHECK(cv_q4f_net_count(h) == 113, "net count is 113");
  CHECK(fake_bm::unaligned_mmap_errors == 0, "all batched prefill + QSA ION mmaps are 4KB aligned");

  // Gate 1: Cold 2048-token batched causal prefill + 1-token IO_TAG Decode
  fake_bm::launches.clear();
  std::vector<int32_t> toks2k(2048);
  for (int i = 0; i < 2048; ++i) toks2k[i] = 10 + (i % 60);
  int next_tok = -1;
  CHECK(cv_q4f_append(h, toks2k.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr),
        "Gate 1: 2048-token cold batched prefill succeeds");
  CHECK(cv_q4f_length(h) == 2048, "Gate 1: length == 2048");
  int pf_lin_cnt = 0, pf_attn_cnt = 0, stg_cnt = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net.rfind("qwen4_pf_L", 0) == 0) {
      if (l.net.find("_pre") == std::string::npos && l.net.find("_post") == std::string::npos) {
        int lid = std::atoi(l.net.c_str() + 10);
        if (lid % 4 == 3) ++pf_attn_cnt;
        else ++pf_lin_cnt;
      }
    } else if (l.net.rfind("qwen4_stage_", 0) == 0) {
      ++stg_cnt;
    }
  }
  CHECK(pf_lin_cnt == 30 && pf_attn_cnt == 10 && stg_cnt == 0,
        "Gate 1: cold 2048 runs exactly 30 pf_lin + 10 pf_attn + 0 seq stage launches");

  // Single decode step right after cold 2K (verifies conv_packed + ple_hist_first single-burst decode)
  fake_bm::launches.clear();
  fake_bm::syncs = 0;
  int32_t dec_tok = 77;
  CHECK(cv_q4f_append(h, &dec_tok, 1, nullptr, nullptr, 0, &next_tok, nullptr),
        "Gate 1: 1-token IO_TAG decode after batched prefill succeeds");
  CHECK(fake_bm::launches.size() == 11 && fake_bm::syncs == 1,
        "Gate 1: single-burst 11-launch decode preserved");

  // Gate 2: Reset and run 4120-token prefill across causal(2051) + align(1) + batched QSA(2048) + exact tail(20)
  CHECK(cv_q4f_reset(h), "reset before Gate 2 4120 test");
  fake_bm::launches.clear();
  std::vector<int32_t> toks4k(4120);
  for (int i = 0; i < 4120; ++i) toks4k[i] = 10 + (i % 80);
  CHECK(cv_q4f_append(h, toks4k.data(), 4120, nullptr, nullptr, 0, &next_tok, nullptr),
        "Gate 2: 4120-token batched QSA prefill succeeds");
  CHECK(cv_q4f_length(h) == 4120, "Gate 2: length == 4120");
  int pre_cnt = 0, post_cnt = 0, score_cnt = 0, fa_cnt = 0, grp256_cnt = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net.find("_pre") != std::string::npos) ++pre_cnt;
    else if (l.net.find("_post") != std::string::npos) ++post_cnt;
    else if (l.net == "qwen4_qsa_score") ++score_cnt;
    else if (l.net == "qwen4_pf_fa") ++fa_cnt;
    else if (l.net.rfind("qsa_group_", 0) == 0 && !l.in_dims.empty() && !l.in_dims[0].empty() && l.in_dims[0][0] == 256)
      ++grp256_cnt;
  }
  CHECK(pre_cnt == 10 && post_cnt == 10, "Gate 2: 2048 QSA chunk launches 10 _pre + 10 _post");
  CHECK(score_cnt == 80 && fa_cnt == 80, "Gate 2: 2048 QSA chunk launches 80 qsa_score + 80 pf_fa (8x256 x 10 layers)");
  CHECK(grp256_cnt >= 160, "Gate 2: batched qsa_group(N=256) accelerates both initial 2K indexing and QSA chunk");

  // 1-token QSA decode at pos=4120 after batched QSA prefill
  CHECK(cv_q4f_append(h, &dec_tok, 1, nullptr, nullptr, 0, &next_tok, nullptr),
        "Gate 2: 1-token QSA decode at pos=4120 succeeds");
  CHECK(cv_q4f_length(h) == 4121, "Gate 2: length == 4121");

  cv_q4f_close(h);
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
        "Gate 1+2 close unmaps and frees every ION buffer cleanly");

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void populate_175_decoupled_prefill_nets(FakeNetHolder& h, int max_win, int qsa_groups) {
  for (int s = 0; s < 10; ++s) {
    bool has_ple = (s == 0);
    std::vector<std::vector<int>> ins = {
        {1, 1, 8192}, {3, 4, 8192}, {1, 32, 128, 128}, {1, 32, 128, 128}, {1, 32, 128, 128},
        {1, 1, 1, 64}, {1, 1, 1, 64}, {1, 1, 1, max_win + 1},
        {1, max_win, 2, 256}, {1, max_win, 2, 256}};
    std::vector<std::vector<int>> outs = {{1, 1, 8192}, {3, 4, 8192}, {1, 1, 2, 256}, {1, 1, 2, 256}};
    if (has_ple) {
      ins.push_back({1, 1, 2048});
      ins.push_back({1, 9, 8192});
      outs.push_back({1, 9, 8192});
    }
    outs.push_back({1, 1, 2048});
    h.add("qwen4_stage_" + std::to_string(s),
          ins, std::vector<bm_data_type_t>(ins.size(), BM_BFLOAT16),
          outs, std::vector<bm_data_type_t>(outs.size(), BM_BFLOAT16));
  }
  const std::vector<int> pf_lens = {64, 256, 512, 2048};
  const std::vector<int> moe_lens = {16, 64, 256};
  for (int lid = 0; lid < 40; ++lid) {
    const bool is_attn = (lid % 4 == 3);
    const bool has_ple = (lid == 1);
    std::vector<std::vector<std::vector<int>>> pre_in, pre_out, mid_in, mid_out, moe_in, moe_out;
    for (int L : pf_lens) {
      if (is_attn) {
        pre_in.push_back({{1, L, 8192}, {1, L, 1, 64}, {1, L, 1, 64}});
        pre_out.push_back({{1, L, 16, 256}, {1, L, 2, 256}, {1, L, 2, 256}, {1, L, 4096}, {1, L, 4}, {1, L, 2048}});
        mid_in.push_back({{1, L, 8192}, {1, L, 4096}, {1, L, 4096}, {1, L, 4}});
      } else {
        std::vector<std::vector<int>> pi = {{1, L, 8192}, {1, 4, 8192}};
        std::vector<std::vector<int>> po = {{1, L, 16, 128}, {1, L, 16, 128}, {1, L, 32, 128}, {1, L, 32},
                                            {1, L, 32}, {1, L, 4096}, {1, L, 4}, {1, 4, 8192}};
        if (has_ple) {
          pi.push_back({1, L, 2048});
          pi.push_back({1, 9, 8192});
          po.push_back({1, 9, 8192});
          po.push_back({1, L, 8192});
        }
        pre_in.push_back(pi);
        pre_out.push_back(po);
        mid_in.push_back({{1, L, 8192}, {1, L, 32, 128}, {1, L, 4096}, {1, L, 4}});
      }
      mid_out.push_back({{1, L, 8192}, {1, L, 2048}, {1, L, 4}, {1, L, 8}, {1, L, 8}});
    }
    for (int B : moe_lens) {
      moe_in.push_back({{1, B, 2048}, {1, B, 8}, {1, B, 8}});
      moe_out.push_back({{1, B, 2048}});
    }
    h.add_multi("qwen4_pf_L" + std::to_string(lid) + "_pre",
                pre_in, std::vector<bm_data_type_t>(pre_in[0].size(), BM_BFLOAT16),
                pre_out, std::vector<bm_data_type_t>(pre_out[0].size(), BM_BFLOAT16));
    h.add_multi("qwen4_pf_L" + std::to_string(lid) + "_mid",
                mid_in, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
                mid_out, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16});
    h.add_multi("qwen4_pf_L" + std::to_string(lid) + "_moe",
                moe_in, {BM_BFLOAT16, BM_INT32, BM_BFLOAT16},
                moe_out, {BM_BFLOAT16});
  }
  h.add_multi("qwen4_pf_gdn",
              {{{1, 64, 16, 128}, {1, 64, 16, 128}, {1, 64, 32, 128}, {1, 64, 32}, {1, 64, 32},
                {1, 32, 128, 128}, {64, 64}, {1, 1, 64, 64}, {6, 1, 64, 64}, {1, 1, 64, 64}},
               {{1, 256, 16, 128}, {1, 256, 16, 128}, {1, 256, 32, 128}, {1, 256, 32}, {1, 256, 32},
                {1, 32, 128, 128}, {64, 64}, {1, 1, 64, 64}, {6, 1, 64, 64}, {1, 1, 64, 64}}},
              std::vector<bm_data_type_t>(10, BM_BFLOAT16),
              {{{1, 64, 32, 128}, {1, 32, 128, 128}}, {{1, 256, 32, 128}, {1, 32, 128, 128}}},
              {BM_BFLOAT16, BM_BFLOAT16});
  {
    std::vector<std::vector<std::vector<int>>> hi, ho;
    for (int L : pf_lens) {
      hi.push_back({{1, L, 8192}, {1, L, 2048}, {1, L, 4}});
      ho.push_back({{1, L, 8192}});
    }
    h.add_multi("qwen4_pf_hc_add", hi, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16}, ho, {BM_BFLOAT16});
  }
  h.add("qwen4_lm_head", {{1, 1, 8192}}, {BM_BFLOAT16},
        {{1, 62080}, {1, 62080}, {1, 62080}, {1, 62080}, {1, 4}, {1, 4}},
        {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32, BM_INT32});
  h.add_multi("qwen4_pf_fa",
              {{{1, 64, 16, 256}, {1, 2112, 2, 256}, {1, 2112, 2, 256}, {1, 1, 64, 2112}},
               {{1, 256, 16, 256}, {1, 2304, 2, 256}, {1, 2304, 2, 256}, {1, 1, 256, 2304}},
               {{1, 512, 16, 256}, {1, 2560, 2, 256}, {1, 2560, 2, 256}, {1, 1, 512, 2560}}},
              {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
              {{{1, 64, 4096}}, {{1, 256, 4096}}, {{1, 512, 4096}}}, {BM_BFLOAT16});
  h.add_multi("qwen4_qsa_score",
              {{{64, 4, 128}, {1024, 128}}, {{64, 4, 128}, {4096, 128}},
               {{256, 4, 128}, {1024, 128}}, {{256, 4, 128}, {4096, 128}}},
              {BM_FLOAT32, BM_FLOAT32},
              {{{1024}}, {{4096}}, {{1024}}, {{4096}}}, {BM_FLOAT32});
  for (int s = 0; s < 10; ++s) {
    h.add_multi("qsa_group_" + std::to_string(s * 4 + 3),
                {{{4, 2048}, {4, 64}, {4, 64}}, {{256, 2048}, {256, 64}, {256, 64}}},
                {BM_FLOAT32, BM_FLOAT32, BM_FLOAT32},
                {{{4, 4, 128}, {1, 128}}, {{256, 4, 128}, {64, 128}}},
                {BM_FLOAT32, BM_FLOAT32});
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

void test_engine_decoupled_prefill_and_cap16_moe() {
  char tmpl[] = "/tmp/q4f_dec_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for decoupled prefill");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/decoupled175.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  populate_175_decoupled_prefill_nets(nets, 2304, 4096);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
  CHECK(h != nullptr, "cv_q4f_open succeeds for 175-net decoupled static GDN + Cap-16 MoE");
  CHECK(cv_q4f_net_count(h) == 175, "decoupled net count is 175");
  CHECK(fake_bm::unaligned_mmap_errors == 0, "all decoupled prefill ION mmaps are 4KB aligned");

  // Fake mid outputs all-zero idx -> worst-case adversarial routing: all 64 tokens hit expert 0 (8x64=512 hits!)
  // Cap-16 packer MUST split into >= 32 bins (512 / 16 = 32) without crashing or overflowing!
  fake_bm::launches.clear();
  std::vector<int32_t> toks64(64);
  for (int i = 0; i < 64; ++i) toks64[i] = 10 + i;
  int next_tok = -1;
  CHECK(cv_q4f_append(h, toks64.data(), 64, nullptr, nullptr, 0, &next_tok, nullptr),
        "Decoupled Gate 1: 64-token adversarial all-expert-0 prefill succeeds");
  CHECK(cv_q4f_length(h) == 64, "Decoupled Gate 1: length == 64");
  int pre_cnt = 0, gdn_cnt = 0, mid_cnt = 0, moe_cnt = 0, add_cnt = 0, fa_cnt = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net.find("_pre") != std::string::npos) ++pre_cnt;
    else if (l.net == "qwen4_pf_gdn") ++gdn_cnt;
    else if (l.net.find("_mid") != std::string::npos) ++mid_cnt;
    else if (l.net.find("_moe") != std::string::npos) ++moe_cnt;
    else if (l.net == "qwen4_pf_hc_add") ++add_cnt;
    else if (l.net == "qwen4_pf_fa") ++fa_cnt;
  }
  CHECK(pre_cnt == 40 && mid_cnt == 40 && add_cnt == 40, "Decoupled L=64 runs 40 _pre + 40 _mid + 40 hc_add");
  CHECK(gdn_cnt == 30 && fa_cnt == 10, "Decoupled L=64 runs 30 pf_gdn + 10 pf_fa");
  CHECK(moe_cnt >= 40 * 32, "Adversarial all-expert-0 L=64 (512 hits/layer) splits into >= 32 cap-16 bins/layer");

  // Single-burst 1-token IO_TAG decode right after decoupled prefill
  fake_bm::launches.clear();
  fake_bm::syncs = 0;
  int32_t dec_tok = 77;
  CHECK(cv_q4f_append(h, &dec_tok, 1, nullptr, nullptr, 0, &next_tok, nullptr),
        "Decoupled Gate 1: 1-token IO_TAG decode succeeds");
  CHECK(fake_bm::launches.size() == 11 && fake_bm::syncs == 1,
        "Decoupled Gate 1: single-burst 11-launch decode preserved");

  cv_q4f_close(h);
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
        "Decoupled close unmaps and frees every ION buffer cleanly");

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void populate_137_expert_mlp_prefill_nets(FakeNetHolder& h, int kv_win, int qsa_groups,
                                          bool include_1024 = false) {
  fake_bm::coeff_infos.clear();
  for (int s = 0; s < 10; ++s) {
    const std::string sname = "qwen4_stage_" + std::to_string(s);
    const bool has_ple = (s == 0);
    std::vector<std::vector<int>> ins = {
        {1, 1, 8192}, {3, 4, 8192}, {1, 32, 128, 128}, {1, 32, 128, 128}, {1, 32, 128, 128},
        {1, 1, 1, 64}, {1, 1, 1, 64}, {1, 1, 1, kv_win + 1}, {1, kv_win, 2, 256}, {1, kv_win, 2, 256},
    };
    if (has_ple) {
      ins.push_back({1, 1, 2048});
      ins.push_back({1, 9, 8192});
    }
    std::vector<std::vector<int>> outs = {
        {1, 1, 8192}, {3, 4, 8192}, {1, 1, 2, 256}, {1, 1, 2, 256},
    };
    if (has_ple) outs.push_back({1, 9, 8192});
    outs.push_back({1, 1, 2048});
    h.add(sname, ins, std::vector<bm_data_type_t>(ins.size(), BM_BFLOAT16),
          outs, std::vector<bm_data_type_t>(outs.size(), BM_BFLOAT16));

    // Populate synthetic unsplit mi=512 coeff_info entries for all 4 layers in stage `s`
    auto& cis = fake_bm::coeff_infos[sname];
    for (int j = 0; j < 4; ++j) {
      const uint64_t base = 0x200000000ULL + uint64_t(s * 4 + j) * 0x20000000ULL;
      auto push = [&](const char* path, uint64_t off, unsigned int sz) {
        bm_coeff_info_t ci{};
        std::snprintf(ci.path, sizeof(ci.path), "%s", path);
        ci.device_mem = bm_mem_from_device(base + off, sz);
        cis.push_back(ci);
      };
      push("tpu.Mlp.1", 0x00000000ULL, 256u * 512u * 1024u);
      push("tpu.Mlp.2", 0x08000000ULL, 256u * 16u * 512u * 2u);
      push("tpu.Mlp.5", 0x09000000ULL, 256u * 512u * 1024u);
      push("tpu.Mlp.6", 0x11000000ULL, 256u * 16u * 512u * 2u);
      push("tpu.Mlp.9", 0x12000000ULL, 256u * 2048u * 256u);
      push("tpu.Mlp.10", 0x1A000000ULL, 256u * 4u * 2048u * 2u);
    }
  }
  std::vector<int> pf_lens = {4, 16, 64, 256, 512, 2048};
  if (include_1024) pf_lens = {4, 16, 64, 256, 512, 1024, 2048};
  for (int lid = 0; lid < 40; ++lid) {
    const bool is_attn = (lid % 4 == 3);
    const bool has_ple = (lid == 1);
    std::vector<std::vector<std::vector<int>>> pre_in, pre_out, mid_in, mid_out;
    for (int L : pf_lens) {
      if (is_attn) {
        pre_in.push_back({{1, L, 8192}, {1, L, 1, 64}, {1, L, 1, 64}});
        pre_out.push_back({{1, L, 16, 256}, {1, L, 2, 256}, {1, L, 2, 256}, {1, L, 4096}, {1, L, 4}, {1, L, 2048}});
        mid_in.push_back({{1, L, 8192}, {1, L, 4096}, {1, L, 4096}, {1, L, 4}});
      } else {
        std::vector<std::vector<int>> pi = {{1, L, 8192}, {1, 4, 8192}};
        std::vector<std::vector<int>> po = {{1, L, 16, 128}, {1, L, 16, 128}, {1, L, 32, 128}, {1, L, 32},
                                            {1, L, 32}, {1, L, 4096}, {1, L, 4}, {1, 4, 8192}};
        if (has_ple) {
          pi.push_back({1, L, 2048});
          pi.push_back({1, 9, 8192});
          po.push_back({1, 9, 8192});
          po.push_back({1, L, 8192});
        }
        pre_in.push_back(pi);
        pre_out.push_back(po);
        mid_in.push_back({{1, L, 8192}, {1, L, 32, 128}, {1, L, 4096}, {1, L, 4}});
      }
      mid_out.push_back({{1, L, 8192}, {1, L, 2048}, {1, L, 4}, {1, L, 8}, {1, L, 8}});
    }
    h.add_multi("qwen4_pf_L" + std::to_string(lid) + "_pre",
                pre_in, std::vector<bm_data_type_t>(pre_in[0].size(), BM_BFLOAT16),
                pre_out, std::vector<bm_data_type_t>(pre_out[0].size(), BM_BFLOAT16));
    h.add_multi("qwen4_pf_L" + std::to_string(lid) + "_mid",
                mid_in, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
                mid_out, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16});
  }
  // Weight-free 4-core static IO_TAG expert MLP (1x & 2x)
  {
    std::vector<std::vector<std::vector<int>>> ei, eo;
    for (int M : {16, 32, 64, 128, 256, 512, 1024}) {
      ei.push_back({{1, M, 2048}, {512, 1024}, {16, 32, 16}, {512, 1024}, {16, 32, 16}, {2048, 256}, {4, 2048}});
      eo.push_back({{1, M, 2048}});
    }
    h.add_multi("qwen4_pf_expert_mlp", ei,
                {BM_BFLOAT16, BM_UINT8, BM_BFLOAT16, BM_UINT8, BM_BFLOAT16, BM_UINT8, BM_BFLOAT16},
                eo, {BM_BFLOAT16});
    std::vector<std::vector<std::vector<int>>> ei2, eo2;
    for (int M : {16, 32, 64, 128, 256}) {
      ei2.push_back({{1, M, 2048}, {512, 1024}, {16, 32, 16}, {512, 1024}, {16, 32, 16}, {2048, 256}, {4, 2048},
                     {1, M, 2048}, {512, 1024}, {16, 32, 16}, {512, 1024}, {16, 32, 16}, {2048, 256}, {4, 2048}});
      eo2.push_back({{1, M, 2048}, {1, M, 2048}});
    }
    h.add_multi("qwen4_pf_expert_mlp_2x", ei2,
                {BM_BFLOAT16, BM_UINT8, BM_BFLOAT16, BM_UINT8, BM_BFLOAT16, BM_UINT8, BM_BFLOAT16,
                 BM_BFLOAT16, BM_UINT8, BM_BFLOAT16, BM_UINT8, BM_BFLOAT16, BM_UINT8, BM_BFLOAT16},
                eo2, {BM_BFLOAT16, BM_BFLOAT16});
  }
  h.add_multi("qwen4_pf_gdn",
              {{{1, 4, 16, 128}, {1, 4, 16, 128}, {1, 4, 32, 128}, {1, 4, 32}, {1, 4, 32},
                {1, 32, 128, 128}, {4, 4}, {1, 1, 4, 4}, {2, 1, 4, 4}, {1, 1, 4, 4}},
               {{1, 16, 16, 128}, {1, 16, 16, 128}, {1, 16, 32, 128}, {1, 16, 32}, {1, 16, 32},
                {1, 32, 128, 128}, {16, 16}, {1, 1, 16, 16}, {4, 1, 16, 16}, {1, 1, 16, 16}},
               {{1, 64, 16, 128}, {1, 64, 16, 128}, {1, 64, 32, 128}, {1, 64, 32}, {1, 64, 32},
                {1, 32, 128, 128}, {64, 64}, {1, 1, 64, 64}, {6, 1, 64, 64}, {1, 1, 64, 64}},
               {{1, 256, 16, 128}, {1, 256, 16, 128}, {1, 256, 32, 128}, {1, 256, 32}, {1, 256, 32},
                {1, 32, 128, 128}, {64, 64}, {1, 1, 64, 64}, {6, 1, 64, 64}, {1, 1, 64, 64}}},
              std::vector<bm_data_type_t>(10, BM_BFLOAT16),
              {{{1, 4, 32, 128}, {1, 32, 128, 128}}, {{1, 16, 32, 128}, {1, 32, 128, 128}},
               {{1, 64, 32, 128}, {1, 32, 128, 128}}, {{1, 256, 32, 128}, {1, 32, 128, 128}}},
              {BM_BFLOAT16, BM_BFLOAT16});
  {
    std::vector<std::vector<std::vector<int>>> hi, ho;
    for (int L : pf_lens) {
      hi.push_back({{1, L, 8192}, {1, L, 2048}, {1, L, 4}});
      ho.push_back({{1, L, 8192}});
    }
    h.add_multi("qwen4_pf_hc_add", hi, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16}, ho, {BM_BFLOAT16});
  }
  h.add("qwen4_lm_head", {{1, 1, 8192}}, {BM_BFLOAT16},
        {{1, 62080}, {1, 62080}, {1, 62080}, {1, 62080}, {1, 4}, {1, 4}},
        {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32, BM_INT32});
  h.add_multi("qwen4_pf_fa",
              {{{1, 4, 16, 256}, {1, 2112, 2, 256}, {1, 2112, 2, 256}, {1, 1, 4, 2112}},
               {{1, 16, 16, 256}, {1, 2112, 2, 256}, {1, 2112, 2, 256}, {1, 1, 16, 2112}},
               {{1, 64, 16, 256}, {1, 2112, 2, 256}, {1, 2112, 2, 256}, {1, 1, 64, 2112}},
               {{1, 256, 16, 256}, {1, 2304, 2, 256}, {1, 2304, 2, 256}, {1, 1, 256, 2304}},
               {{1, 512, 16, 256}, {1, 2560, 2, 256}, {1, 2560, 2, 256}, {1, 1, 512, 2560}}},
              {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
              {{{1, 4, 4096}}, {{1, 16, 4096}}, {{1, 64, 4096}}, {{1, 256, 4096}}, {{1, 512, 4096}}},
              {BM_BFLOAT16});
  h.add_multi("qwen4_qsa_score",
              {{{4, 4, 128}, {1024, 128}}, {{4, 4, 128}, {4096, 128}}, {{4, 4, 128}, {32768, 128}},
               {{16, 4, 128}, {1024, 128}}, {{16, 4, 128}, {4096, 128}}, {{16, 4, 128}, {32768, 128}},
               {{64, 4, 128}, {1024, 128}}, {{64, 4, 128}, {4096, 128}}, {{64, 4, 128}, {32768, 128}},
               {{256, 4, 128}, {1024, 128}}, {{256, 4, 128}, {2048, 128}},
               {{256, 4, 128}, {4096, 128}}, {{256, 4, 128}, {8192, 128}},
               {{256, 4, 128}, {16384, 128}}, {{256, 4, 128}, {32768, 128}}},
              {BM_FLOAT32, BM_FLOAT32},
              {{{1024}}, {{4096}}, {{32768}},
               {{1024}}, {{4096}}, {{32768}},
               {{1024}}, {{4096}}, {{32768}},
               {{1024}}, {{2048}}, {{4096}}, {{8192}}, {{16384}}, {{32768}}},
              {BM_FLOAT32});
  for (int s = 0; s < 10; ++s) {
    h.add_multi("qsa_group_" + std::to_string(s * 4 + 3),
                {{{4, 2048}, {4, 64}, {4, 64}}, {{256, 2048}, {256, 64}, {256, 64}}},
                {BM_FLOAT32, BM_FLOAT32, BM_FLOAT32},
                {{{4, 4, 128}, {1, 128}}, {{256, 4, 128}, {64, 128}}},
                {BM_FLOAT32, BM_FLOAT32});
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

void test_engine_expert_mlp_prefill_and_zero_tail_qsa() {
  char tmpl[] = "/tmp/q4f_exp_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for expert_mlp prefill");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/expert137.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  populate_137_expert_mlp_prefill_nets(nets, 2304, 4096);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
  CHECK(h != nullptr, "cv_q4f_open succeeds for 137-net A16MatMul expert MLP prefill");
  CHECK(cv_q4f_net_count(h) == 137, "expert MLP prefill net count is 137");
  CHECK(fake_bm::unaligned_mmap_errors == 0, "all expert MLP ION mmaps are 4KB aligned");

  // Test 2068-token prefill: 1x2048 causal + 1x16 QSA + 1x4 QSA -> ZERO step_one_qsa (qwen4_stage_0) calls!
  fake_bm::launches.clear();
  std::vector<int32_t> toks(2068);
  for (int i = 0; i < 2068; ++i) toks[i] = 10 + (i % 64);
  int next_tok = -1;
  CHECK(cv_q4f_append(h, toks.data(), 2068, nullptr, nullptr, 0, &next_tok, nullptr),
        "Expert MLP 2068-token (2048 causal + 16 + 4 QSA) prefill succeeds");
  CHECK(cv_q4f_length(h) == 2068, "Expert MLP 2068-token length == 2068");
  int stage0_cnt = 0, exp1x_cnt = 0, pre_cnt = 0, gdn_c4 = 0, gdn_c16 = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_stage_0") ++stage0_cnt;
    else if (l.net == "qwen4_pf_expert_mlp") ++exp1x_cnt;
    else if (l.net == "qwen4_pf_L0_pre") ++pre_cnt;
    else if (l.net == "qwen4_pf_gdn" && !l.in_dims.empty() && l.in_dims[0].size() >= 2) {
      if (l.in_dims[0][1] == 4) ++gdn_c4;
      else if (l.in_dims[0][1] == 16) ++gdn_c16;
    }
  }
  CHECK(stage0_cnt == 0, "2068-token prefill uses ZERO step_one_qsa fallback (stage_0 == 0)");
  CHECK(pre_cnt == 3, "2068-token prefill executes 3 chunks (2048 + 16 + 4)");
  CHECK(gdn_c16 == 30 && gdn_c4 == 30, "Small-L GDN C=16 and C=4 executed for 16+4 QSA tail");
  CHECK(exp1x_cnt >= 40 * 3, "qwen4_pf_expert_mlp launched across all 40 layers x 3 chunks");

  cv_q4f_close(h);
  fake_bm::coeff_infos.clear();
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
        "Expert MLP close unmaps and frees every ION buffer cleanly");

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

// Helper: install poison router expert IDs (248..255) on padding rows [valid_L .. pad_L)
// and clean expert IDs (0..7) on valid rows [0 .. valid_L) for every qwen4_pf_L*_mid launch.
void install_poison_pad_router_hook(int expected_valid_L) {
  fake_bm::on_launch = [expected_valid_L](const char* net_name,
                                          const bm_tensor_t*, int,
                                          bm_tensor_t* outs, int out_num) {
    std::string s(net_name ? net_name : "");
    if (s.rfind("qwen4_pf_L", 0) != 0 || s.find("_mid") == std::string::npos || out_num < 5) return;
    const int L = outs[3].shape.dims[1];
    auto* idx_p = static_cast<uint16_t*>(fake_bm::host_ptr(outs[3].device_mem.u.device.device_addr));
    auto* w_p = static_cast<uint16_t*>(fake_bm::host_ptr(outs[4].device_mem.u.device.device_addr));
    if (!idx_p || !w_p) return;
    auto to_bf16 = [](float f) -> uint16_t {
      uint32_t u;
      std::memcpy(&u, &f, 4);
      return static_cast<uint16_t>((u + 0x7FFFu + ((u >> 16) & 1u)) >> 16);
    };
    const uint16_t w_good = to_bf16(0.125f);
    const uint16_t w_bad = to_bf16(1.0f);
    for (int t = 0; t < L; ++t) {
      const bool is_pad = (t >= expected_valid_L);
      for (int k = 0; k < 8; ++k) {
        idx_p[size_t(t) * 8 + k] = to_bf16(float(is_pad ? (248 + k) : k));
        w_p[size_t(t) * 8 + k] = is_pad ? w_bad : w_good;
      }
    }
  };
}

// Helper: verify no qwen4_pf_expert_mlp(_2x) launch touched any poison expert (e >= 248).
int count_poison_expert_launches() {
  constexpr uint64_t kLayerStride = 0x20000000ULL;
  constexpr uint64_t kGwStride = 512u * 1024u;
  int poison = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net != "qwen4_pf_expert_mlp" && l.net != "qwen4_pf_expert_mlp_2x") continue;
    const int slots = (l.net == "qwen4_pf_expert_mlp_2x") ? 2 : 1;
    for (int k = 0; k < slots; ++k) {
      const size_t gw_idx = size_t(k * 7 + 1);
      if (gw_idx >= l.in_addrs.size()) continue;
      const uint64_t addr = l.in_addrs[gw_idx];
      if (addr < 0x200000000ULL) continue;
      const uint64_t off_in_layer = (addr - 0x200000000ULL) % kLayerStride;
      const int exp_id = static_cast<int>(off_in_layer / kGwStride);
      if (exp_id >= 248) ++poison;
    }
  }
  return poison;
}

void test_engine_pad_single_causal_guardrails_and_1024() {
  char tmpl[] = "/tmp/q4f_pad1_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for pad single causal");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/expert137_1024.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  populate_137_expert_mlp_prefill_nets(nets, 2304, 16384, /*include_1024=*/true);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);
  ::unsetenv("CV_Q4F_PF_PAD_SINGLE");
  ::unsetenv("CV_Q4F_PF_SKIP_1024");

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 40960);
  CHECK(h != nullptr, "cv_q4f_open succeeds for 137-net with L=1024 stage");
  CHECK(cv_q4f_net_count(h) == 137, "137-net count preserved with L=1024 stage");
  CHECK(fake_bm::unaligned_mmap_errors == 0, "all ION mmaps 4KB aligned");

  // Case 1A: Cold valid_L=900 with default Pad Single-Chunk ON -> 1 single L=1024 chunk!
  fake_bm::launches.clear();
  fake_bm::d2d_ops.clear();
  cv_q4f_ple_stats_reset(h);
  install_poison_pad_router_hook(900);
  std::vector<int32_t> toks900(900);
  for (int i = 0; i < 900; ++i) toks900[i] = 10 + (i % 64);
  int next_tok = -1;
  CHECK(cv_q4f_append(h, toks900.data(), 900, nullptr, nullptr, 0, &next_tok, nullptr),
        "Pad single causal 900 succeeds");
  CHECK(cv_q4f_length(h) == 900, "length == 900 after padded single-chunk prefill");
  CvQ4fPleStats st{};
  cv_q4f_ple_stats(h, &st);
  CHECK(st.prefill_tokens == 900, "PLE prefill_tokens counts only valid_L=900 (not pad_L=1024)");

  int l0_pre_1024 = 0, l0_pre_tail4 = 0, l1_pre_1024 = 0, l1_pre_tail16 = 0;
  int total_gdn_toks = 0;
  int fa_launches = 0;
  int fa_mask_leaks = 0;
  unsigned long long l0_res_base = 0, l0_tail_res = 0, l1_res_base = 0, l1_tail_res = 0;
  unsigned long long last_hc_out = 0, lm_in_addr = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_pf_L0_pre") {
      int L = l.in_dims[0][1];
      if (L == 1024) {
        ++l0_pre_1024;
        l0_res_base = l.in_addrs[0];
      } else if (L == 4) {
        ++l0_pre_tail4;
        l0_tail_res = l.in_addrs[0];
      }
    } else if (l.net == "qwen4_pf_L1_pre") {
      int L = l.in_dims[0][1];
      if (L == 1024) {
        ++l1_pre_1024;
        l1_res_base = l.in_addrs[0];
      } else if (L == 16) {
        ++l1_pre_tail16;
        l1_tail_res = l.in_addrs[0];
      }
    } else if (l.net == "qwen4_pf_gdn") {
      total_gdn_toks += l.in_dims[0][1];
    } else if (l.net == "qwen4_pf_fa") {
      ++fa_launches;
      CHECK(l.has_mask, "fake_bm captured qwen4_pf_fa mask");
      for (size_t r = 0; r < l.mask_visible.size(); ++r) {
        for (size_t c = 900; c < l.mask_visible[r].size(); ++c) {
          if (l.mask_visible[r][c] != 0) ++fa_mask_leaks;
        }
      }
    } else if (l.net == "qwen4_pf_hc_add") {
      last_hc_out = l.out_addrs[0];
    } else if (l.net == "qwen4_lm_head") {
      lm_in_addr = l.in_addrs[0];
    }
  }
  CHECK(l0_pre_1024 == 1 && l0_pre_tail4 == 1,
        "Cold 900 runs 1x L=1024 + 1x L=4 tail-state fixup on L0");
  CHECK(l1_pre_1024 == 1 && l1_pre_tail16 == 1,
        "Cold 900 runs 1x L=1024 + 1x L=16 PLE+conv tail-state fixup on L1");
  CHECK(l0_tail_res == l0_res_base + size_t(900 - 4) * 8192u * 2u,
        "L0 tail-state fixup reads exact [valid_L-4 .. valid_L) rows");
  CHECK(l1_tail_res == l1_res_base + size_t(900 - 16) * 8192u * 2u,
        "L1 tail-state fixup reads exact [valid_L-16 .. valid_L) rows");
  CHECK(total_gdn_toks == 30 * 900,
        "Guardrail A: GDN processes strictly valid_L=900 tokens per linear layer (30x900), 0 padding");
  CHECK(fa_launches == 10 * 2 && fa_mask_leaks == 0,
        "Guardrail B: FA runs 2x512 slices/layer and strictly masks all cols >= valid_L=900");
  int kv_d2d_exact = 0, mx_d2d_exact = 0;
  for (const auto& op : fake_bm::d2d_ops) {
    if (op.size == size_t(900) * 1024u) ++kv_d2d_exact;
    else if (op.size == size_t(900) * 4096u) ++mx_d2d_exact;
  }
  CHECK(kv_d2d_exact == 20 && mx_d2d_exact == 10,
        "Guardrail B: causal D2D writes strictly valid_L=900 rows to hk/hv/dev_mixed_hist (0 past 900)");
  CHECK(count_poison_expert_launches() == 0,
        "Guardrail C: MoE skips all padding rows [900..1024) (0 poison expert 248..255 launches)");
  CHECK(lm_in_addr == last_hc_out + size_t(899) * 8192u * 2u,
        "lm_head reads exact token valid_L-1 (899), not pad_L-1 (1023)");

  // Case 1B: CV_Q4F_PF_PAD_SINGLE=0 + CV_Q4F_PF_SKIP_1024=1 -> legacy greedy 512+256+64+64+4 (5 chunks)
  fake_bm::on_launch = nullptr;
  CHECK(cv_q4f_reset(h), "reset before PAD_SINGLE=0");
  ::setenv("CV_Q4F_PF_PAD_SINGLE", "0", 1);
  ::setenv("CV_Q4F_PF_SKIP_1024", "1", 1);
  fake_bm::launches.clear();
  CHECK(cv_q4f_append(h, toks900.data(), 900, nullptr, nullptr, 0, &next_tok, nullptr),
        "Greedy PAD_SINGLE=0 + SKIP_1024=1 on 900 succeeds");
  std::vector<int> greedy_l0_lens;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_pf_L0_pre") greedy_l0_lens.push_back(l.in_dims[0][1]);
  }
  CHECK(greedy_l0_lens == std::vector<int>({512, 256, 64, 64, 4}),
        "PAD_SINGLE=0 + SKIP_1024=1 falls back to exact greedy 5-chunk split");

  // Case 1C: Guardrail D cost model — 1028 splits (1024+4), 1500 pads single-chunk (1500->2048)
  ::unsetenv("CV_Q4F_PF_PAD_SINGLE");
  ::unsetenv("CV_Q4F_PF_SKIP_1024");
  CHECK(cv_q4f_reset(h), "reset before 1028 threshold test");
  fake_bm::launches.clear();
  std::vector<int32_t> toks1028(1028, 42);
  CHECK(cv_q4f_append(h, toks1028.data(), 1028, nullptr, nullptr, 0, &next_tok, nullptr),
        "1028-token prefill succeeds");
  std::vector<int> l0_1028;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_pf_L0_pre") l0_1028.push_back(l.in_dims[0][1]);
  }
  CHECK(l0_1028 == std::vector<int>({1024, 4}),
        "Guardrail D: 1028 splits cleanly into 1024+4 instead of wastefully padding to 2048");

  CHECK(cv_q4f_reset(h), "reset before 1500 pad test");
  fake_bm::launches.clear();
  install_poison_pad_router_hook(1500);
  std::vector<int32_t> toks1500(1500, 42);
  CHECK(cv_q4f_append(h, toks1500.data(), 1500, nullptr, nullptr, 0, &next_tok, nullptr),
        "1500-token padded single-chunk prefill succeeds");
  int l0_1500_2048 = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_pf_L0_pre" && l.in_dims[0][1] == 2048) ++l0_1500_2048;
  }
  CHECK(l0_1500_2048 == 1 && count_poison_expert_launches() == 0,
        "Guardrail D+C: 1500 runs as 1 single L=2048 padded chunk with 0 poison experts");

  fake_bm::on_launch = nullptr;
  cv_q4f_close(h);
  fake_bm::coeff_infos.clear();
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
        "Pad single causal close cleans all ION buffers");
  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_pad_single_cross_2k_and_qsa_continuation() {
  char tmpl[] = "/tmp/q4f_pad2_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for pad single QSA");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/expert137_1024_qsa.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  populate_137_expert_mlp_prefill_nets(nets, 2304, 16384, /*include_1024=*/true);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);
  ::unsetenv("CV_Q4F_PF_PAD_SINGLE");
  ::unsetenv("CV_Q4F_PF_SKIP_1024");

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 40960);
  CHECK(h != nullptr, "cv_q4f_open succeeds for QSA pad continuation test");

  // Case 2A: Short prefix pos=100 then extend Delta=1948 (reaches pos=2048 in 1 single padded 2048 chunk!)
  std::vector<int32_t> pfx100(100, 15);
  int next_tok = -1;
  CHECK(cv_q4f_append(h, pfx100.data(), 100, nullptr, nullptr, 0, &next_tok, nullptr),
        "Prefix pos=100 succeeds");
  CHECK(cv_q4f_length(h) == 100, "length == 100");

  fake_bm::launches.clear();
  fake_bm::d2d_ops.clear();
  install_poison_pad_router_hook(1948);
  std::vector<int32_t> ext1948(1948, 25);
  CHECK(cv_q4f_append(h, ext1948.data(), 1948, nullptr, nullptr, 0, &next_tok, nullptr),
        "Cross-2K extend pos=100 + Delta=1948 succeeds");
  CHECK(cv_q4f_length(h) == 2048, "length == 2048 after pos=100 + 1948");
  int l0_2048 = 0, gdn_sum = 0, fa_leaks = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_pf_L0_pre" && l.in_dims[0][1] == 2048) ++l0_2048;
    else if (l.net == "qwen4_pf_gdn") gdn_sum += l.in_dims[0][1];
    else if (l.net == "qwen4_pf_fa") {
      for (size_t r = 0; r < l.mask_visible.size(); ++r) {
        for (size_t c = 2048; c < l.mask_visible[r].size(); ++c) {
          if (l.mask_visible[r][c] != 0) ++fa_leaks;
        }
      }
    }
  }
  CHECK(l0_2048 == 1, "Guardrail D: pos=100 + Delta=1948 executes in 1 single padded L=2048 chunk");
  CHECK(gdn_sum == 30 * 1948, "Guardrail A: cross-2K GDN runs strictly 1948 tokens/layer");
  CHECK(fa_leaks == 0 && count_poison_expert_launches() == 0,
        "Guardrail B+C: cross-2K FA blocks cols >= 2048 and MoE skips [1948..2048)");

  // Case 2B: Extend to pos=6144 (2x2048), then QSA extend Delta=48 (single padded 64) & Delta=900 (single padded 1024)
  fake_bm::on_launch = nullptr;
  std::vector<int32_t> ext4096(4096, 30);
  CHECK(cv_q4f_append(h, ext4096.data(), 4096, nullptr, nullptr, 0, &next_tok, nullptr),
        "Extend to pos=6144 succeeds");
  CHECK(cv_q4f_length(h) == 6144, "length == 6144");

  // QSA Delta=48 -> 1 single padded L=64 chunk
  fake_bm::launches.clear();
  install_poison_pad_router_hook(48);
  std::vector<int32_t> ext48(48, 35);
  CHECK(cv_q4f_append(h, ext48.data(), 48, nullptr, nullptr, 0, &next_tok, nullptr),
        "QSA pos=6144 + Delta=48 succeeds");
  CHECK(cv_q4f_length(h) == 6192, "length == 6192");
  int q48_l0_64 = 0, q48_gdn = 0, q48_grp_toks = 0, q48_fa_leaks = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_pf_L0_pre" && l.in_dims[0][1] == 64) ++q48_l0_64;
    else if (l.net == "qwen4_pf_gdn") q48_gdn += l.in_dims[0][1];
    else if (l.net.rfind("qsa_group_", 0) == 0) q48_grp_toks += l.in_dims[0][0];
    else if (l.net == "qwen4_pf_fa") {
      for (size_t r = 0; r < l.mask_visible.size(); ++r) {
        for (size_t c = 2048 + 48; c < l.mask_visible[r].size(); ++c) {
          if (l.mask_visible[r][c] != 0) ++q48_fa_leaks;
        }
      }
    }
  }
  CHECK(q48_l0_64 == 1 && q48_gdn == 30 * 48,
        "QSA Delta=48 runs 1 single padded L=64 chunk with GDN strictly 48 tokens/layer");
  CHECK(q48_grp_toks == 10 * 48 && q48_fa_leaks == 0 && count_poison_expert_launches() == 0,
        "Guardrail B+C: QSA Delta=48 archives strictly 48 tokens, masks >= 2048+48, skips MoE pad rows");

  // QSA Delta=900 -> 1 single padded L=1024 chunk (3x256 + 132 tail in mq=256)
  fake_bm::launches.clear();
  install_poison_pad_router_hook(900);
  std::vector<int32_t> ext900(900, 40);
  CHECK(cv_q4f_append(h, ext900.data(), 900, nullptr, nullptr, 0, &next_tok, nullptr),
        "QSA pos=6192 + Delta=900 succeeds");
  CHECK(cv_q4f_length(h) == 7092, "length == 7092");
  int q900_l0_1024 = 0, q900_gdn = 0, q900_grp_toks = 0, q900_fa_cnt = 0, q900_tail_leaks = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_pf_L0_pre" && l.in_dims[0][1] == 1024) ++q900_l0_1024;
    else if (l.net == "qwen4_pf_gdn") q900_gdn += l.in_dims[0][1];
    else if (l.net.rfind("qsa_group_", 0) == 0) q900_grp_toks += l.in_dims[0][0];
    else if (l.net == "qwen4_pf_fa") {
      ++q900_fa_cnt;
      if ((q900_fa_cnt % 4) == 0) {
        for (size_t r = 0; r < l.mask_visible.size(); ++r) {
          for (size_t c = 2048 + 132; c < l.mask_visible[r].size(); ++c) {
            if (l.mask_visible[r][c] != 0) ++q900_tail_leaks;
          }
        }
      }
    }
  }
  CHECK(q900_l0_1024 == 1 && q900_gdn == 30 * 900,
        "QSA Delta=900 runs 1 single padded L=1024 chunk with GDN strictly 900 tokens/layer");
  CHECK(q900_grp_toks == 10 * 900 && q900_fa_cnt == 10 * 4 && q900_tail_leaks == 0 &&
            count_poison_expert_launches() == 0,
        "Guardrail B+C: QSA Delta=900 archives strictly 900 tokens, masks tail cols >= 2048+132, 0 poison experts");

  // Case 2C: Subsequent 1-token QSA decode works cleanly
  fake_bm::on_launch = nullptr;
  int32_t dec_tok = 55;
  CHECK(cv_q4f_append(h, &dec_tok, 1, nullptr, nullptr, 0, &next_tok, nullptr),
        "1-token QSA decode after padded QSA continuation succeeds");
  CHECK(cv_q4f_length(h) == 7093, "length == 7093");

  // Case 2D: Reset -> pos=100 + Delta=12000 cross-2K full flow (1 causal 1948->2048 + 5 QSA chunks)
  CHECK(cv_q4f_reset(h), "reset before pos=100 + Delta=12000");
  CHECK(cv_q4f_append(h, pfx100.data(), 100, nullptr, nullptr, 0, &next_tok, nullptr),
        "Prefix pos=100 for 12K test succeeds");
  fake_bm::launches.clear();
  std::vector<int32_t> ext12k(12000, 45);
  CHECK(cv_q4f_append(h, ext12k.data(), 12000, nullptr, nullptr, 0, &next_tok, nullptr),
        "pos=100 + Delta=12000 succeeds");
  CHECK(cv_q4f_length(h) == 12100, "length == 12100");
  int l0_2048_12k = 0, stage0_12k = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_pf_L0_pre" && l.in_dims[0][1] == 2048) ++l0_2048_12k;
    else if (l.net == "qwen4_stage_0") ++stage0_12k;
  }
  CHECK(l0_2048_12k == 6 && stage0_12k == 0,
        "pos=100 + Delta=12000 executes in 6 L=2048 chunks (1 causal 1948->2048 + 4x2048 + 1860->2048) with 0 seq fallback");

  cv_q4f_close(h);
  fake_bm::coeff_infos.clear();
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
        "Pad single QSA close cleans all ION buffers");
  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_pad_single_legacy_bmodel_without_1024() {
  char tmpl[] = "/tmp/q4f_pad3_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for legacy non-1024 compat");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/expert137_no1024.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  populate_137_expert_mlp_prefill_nets(nets, 2304, 4096, /*include_1024=*/false);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);
  ::unsetenv("CV_Q4F_PF_PAD_SINGLE");
  ::unsetenv("CV_Q4F_PF_SKIP_1024");

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
  CHECK(h != nullptr, "Backwards compat: cv_q4f_open succeeds for legacy 137-net without L=1024");
  fake_bm::launches.clear();
  install_poison_pad_router_hook(900);
  std::vector<int32_t> toks900(900, 50);
  int next_tok = -1;
  CHECK(cv_q4f_append(h, toks900.data(), 900, nullptr, nullptr, 0, &next_tok, nullptr),
        "Legacy non-1024 BModel pads 900 -> 2048 cleanly");
  CHECK(cv_q4f_length(h) == 900, "Legacy non-1024 length == 900");
  int l0_2048 = 0, gdn_sum = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_pf_L0_pre" && l.in_dims[0][1] == 2048) ++l0_2048;
    else if (l.net == "qwen4_pf_gdn") gdn_sum += l.in_dims[0][1];
  }
  CHECK(l0_2048 == 1 && gdn_sum == 30 * 900 && count_poison_expert_launches() == 0,
        "Legacy non-1024 BModel uses 1 single L=2048 chunk, GDN=900, 0 poison experts");

  fake_bm::on_launch = nullptr;
  cv_q4f_close(h);
  fake_bm::coeff_infos.clear();
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
        "Legacy non-1024 close cleans all ION buffers");
  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_o1_moe_token_major_l1_and_async_worker() {
  char tmpl[] = "/tmp/q4f_o1moe_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for O1 MoE test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/expert137_o1.bmodel";

  auto f32_to_bf16 = [](float f) -> uint16_t {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return static_cast<uint16_t>((u + 0x7FFFu + ((u >> 16) & 1u)) >> 16);
  };
  auto bf16_to_f32 = [](uint16_t b) -> float {
    uint32_t u = static_cast<uint32_t>(b) << 16;
    float f;
    std::memcpy(&f, &u, 4);
    return f;
  };

  constexpr int kL = 1024;
  constexpr int kHidden = 2048;
  constexpr uint64_t kLayerStride = 0x20000000ULL;
  constexpr uint64_t kGwStride = 512u * 1024u;

  // Deterministic multi-wave routing table:
  //   tok 0: all invalid (-1) -> exercises 0-valid-hit zeroing path
  //   tok 1..1023: mix of hot experts (0..3), medium experts (4..31), and sparse experts (32..255)
  //   With CV_Q4F_EXP_BANK_ROWS=2048 and 1023*8 = 8184 hits, forces >= 5 waves so tokens span
  //   1..6 waves and exercise first-wave, mid-wave, and last-wave fused BF16 conversion.
  std::vector<uint16_t> mid_norm_in(size_t(kL) * kHidden, 0);
  std::vector<int> exp_ids(size_t(kL) * 8, -1);
  std::vector<uint16_t> top_w_bf16(size_t(kL) * 8, 0);
  for (int t = 0; t < kL; ++t) {
    for (int c = 0; c < kHidden; ++c) {
      float v = float(((t * 13 + c * 7) % 31) - 15) * 0.125f;
      mid_norm_in[size_t(t) * kHidden + c] = f32_to_bf16(v);
    }
    if (t == 0) {
      for (int k = 0; k < 8; ++k) {
        exp_ids[size_t(t) * 8 + k] = -1;
        top_w_bf16[size_t(t) * 8 + k] = f32_to_bf16(0.125f);
      }
    } else {
      exp_ids[size_t(t) * 8 + 0] = t % 4;                    // hot (M ~ 256)
      exp_ids[size_t(t) * 8 + 1] = 4 + ((t * 3) % 12);       // medium-hot (M ~ 85)
      exp_ids[size_t(t) * 8 + 2] = 16 + ((t * 5) % 24);      // medium (M ~ 42)
      exp_ids[size_t(t) * 8 + 3] = 40 + ((t * 7) % 48);      // small (M ~ 21)
      exp_ids[size_t(t) * 8 + 4] = 88 + ((t * 11) % 64);     // sparse (M ~ 16)
      exp_ids[size_t(t) * 8 + 5] = 152 + ((t * 13) % 52);    // sparse
      exp_ids[size_t(t) * 8 + 6] = 204 + ((t * 17) % 36);    // sparse
      exp_ids[size_t(t) * 8 + 7] = (t % 19 == 0) ? -1 : (240 + ((t * 19) % 16));
      for (int k = 0; k < 8; ++k) {
        top_w_bf16[size_t(t) * 8 + k] = f32_to_bf16(0.05f + 0.025f * float((t + k) % 7));
      }
    }
  }

  // Exact scalar reference for Layer 0 pf_moe_acc
  std::vector<float> ref_f32(size_t(kL) * kHidden, 0.0f);
  for (int t = 0; t < kL; ++t) {
    for (int k = 0; k < 8; ++k) {
      const int e = exp_ids[size_t(t) * 8 + k];
      if (e < 0 || e >= 256) continue;
      const float w = bf16_to_f32(top_w_bf16[size_t(t) * 8 + k]);
      const float scale = 1.0f + 0.01f * float(e % 17);
      const float bias = 0.0625f * float((e % 11) - 5);
      for (int c = 0; c < kHidden; ++c) {
        const float x = bf16_to_f32(mid_norm_in[size_t(t) * kHidden + c]);
        const uint16_t y_bf = f32_to_bf16(x * scale + bias);
        ref_f32[size_t(t) * kHidden + c] += w * bf16_to_f32(y_bf);
      }
    }
  }

  auto run_mode = [&](const char* sync_launch, const char* exp_wc, const char* acc_wc,
                      const char* moe_threads, const char* bank_rows,
                      std::vector<uint16_t>* out_acc, int* flush_delta, int* inv_delta) -> bool {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_137_expert_mlp_prefill_nets(nets, 2304, 4096, /*include_1024=*/true);
    ::setenv("CV_Q4F_PLE_MEM", "host", 1);
    ::setenv("CV_Q4F_EXP_BANK_ROWS", bank_rows, 1);
    if (sync_launch) ::setenv("CV_Q4F_MOE_SYNC_LAUNCH", sync_launch, 1);
    else ::unsetenv("CV_Q4F_MOE_SYNC_LAUNCH");
    if (exp_wc) ::setenv("CV_Q4F_EXP_X_WC", exp_wc, 1);
    else ::unsetenv("CV_Q4F_EXP_X_WC");
    if (acc_wc) ::setenv("CV_Q4F_MOE_ACC_WC", acc_wc, 1);
    else ::unsetenv("CV_Q4F_MOE_ACC_WC");
    if (moe_threads) ::setenv("CV_Q4F_MOE_THREADS", moe_threads, 1);
    else ::unsetenv("CV_Q4F_MOE_THREADS");

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 4096);
    if (!h) return false;
    bool captured = false;
    bool saw_layer0 = false;
    fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                             bm_tensor_t* outs, int out_num) {
      std::string s(net_name ? net_name : "");
      if (s == "qwen4_pf_L0_mid" && out_num >= 5 && outs[1].shape.dims[1] == kL) {
        saw_layer0 = true;
        auto* mn = static_cast<uint16_t*>(fake_bm::host_ptr(outs[1].device_mem.u.device.device_addr));
        auto* idx_p = static_cast<uint16_t*>(fake_bm::host_ptr(outs[3].device_mem.u.device.device_addr));
        auto* w_p = static_cast<uint16_t*>(fake_bm::host_ptr(outs[4].device_mem.u.device.device_addr));
        if (mn && idx_p && w_p) {
          std::memcpy(mn, mid_norm_in.data(), mid_norm_in.size() * 2);
          for (int i = 0; i < kL * 8; ++i) {
            idx_p[i] = f32_to_bf16(float(exp_ids[i]));
            w_p[i] = top_w_bf16[i];
          }
        }
      } else if (saw_layer0 && !captured &&
                 (s == "qwen4_pf_expert_mlp" || s == "qwen4_pf_expert_mlp_2x")) {
        const int slots = (s == "qwen4_pf_expert_mlp_2x") ? 2 : 1;
        for (int sl = 0; sl < slots; ++sl) {
          if (sl * 7 + 1 >= in_num || sl >= out_num) continue;
          const int M = ins[sl * 7 + 0].shape.dims[1];
          const uint64_t gw_addr = ins[sl * 7 + 1].device_mem.u.device.device_addr;
          if (gw_addr < 0x200000000ULL) continue;
          const int e = static_cast<int>(((gw_addr - 0x200000000ULL) % kLayerStride) / kGwStride);
          const auto* x_p = static_cast<const uint16_t*>(
              fake_bm::host_ptr(ins[sl * 7 + 0].device_mem.u.device.device_addr));
          auto* y_p = static_cast<uint16_t*>(
              fake_bm::host_ptr(outs[sl].device_mem.u.device.device_addr));
          if (!x_p || !y_p) continue;
          const float scale = 1.0f + 0.01f * float(e % 17);
          const float bias = 0.0625f * float((e % 11) - 5);
          for (int r = 0; r < M; ++r) {
            const uint16_t* xr = x_p + size_t(r) * kHidden;
            uint16_t* yr = y_p + size_t(r) * kHidden;
            for (int c = 0; c < kHidden; ++c) {
              yr[c] = f32_to_bf16(bf16_to_f32(xr[c]) * scale + bias);
            }
          }
        }
      } else if (saw_layer0 && s == "qwen4_pf_hc_add" && !captured && in_num >= 2 &&
                 ins[1].shape.dims[1] == kL) {
        const auto* acc_p = static_cast<const uint16_t*>(
            fake_bm::host_ptr(ins[1].device_mem.u.device.device_addr));
        if (acc_p) {
          out_acc->assign(acc_p, acc_p + size_t(kL) * kHidden);
          captured = true;
        }
      }
    };

    const int fl0 = fake_bm::flush_partial_calls;
    const int inv0 = fake_bm::invalidate_partial_calls;
    std::vector<int32_t> toks(kL, 17);
    int next_tok = -1;
    bool ok = cv_q4f_append(h, toks.data(), kL, nullptr, nullptr, 0, &next_tok, nullptr);
    *flush_delta = fake_bm::flush_partial_calls - fl0;
    *inv_delta = fake_bm::invalidate_partial_calls - inv0;
    fake_bm::on_launch = nullptr;
    cv_q4f_close(h);
    fake_bm::coeff_infos.clear();
    const bool clean = fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() &&
                       fake_bm::free_while_mapped_errors == 0 && fake_bm::unaligned_mmap_errors == 0;
    return ok && captured && clean;
  };

  // Mode A: Default O1 (async launch worker, WC X & WC acc, 2048-row bank forcing >=5 waves)
  std::vector<uint16_t> acc_async_wc;
  int fl_wc = 0, inv_wc = 0;
  const bool ok_a = run_mode(nullptr, nullptr, nullptr, "4", "2048", &acc_async_wc, &fl_wc, &inv_wc);
  CHECK(ok_a, "O1 default async+WC multi-wave MoE prefill succeeds and cleans ION");
  CHECK(inv_wc > 0, "O1 pf_exp_y issues partial invalidate calls");
  if (!ok_a || acc_async_wc.size() != size_t(kL) * kHidden) return;

  // Verify token 0 (0 valid hits) is strictly all-zero BF16
  int tok0_nonzero = 0;
  for (int c = 0; c < kHidden; ++c) {
    if (acc_async_wc[c] != 0) ++tok0_nonzero;
  }
  CHECK(tok0_nonzero == 0, "O1 token with 0 valid expert hits outputs exact zero BF16");

  // Verify exact numerical match against scalar FP32 reference (<= 1 BF16 ULP for reordering)
  float max_abs_err = 0.0f;
  int ulp_gt1 = 0;
  for (size_t i = 0; i < acc_async_wc.size(); ++i) {
    const uint16_t got = acc_async_wc[i];
    const uint16_t ref_bf = f32_to_bf16(ref_f32[i]);
    const float err = std::fabs(bf16_to_f32(got) - ref_f32[i]);
    if (err > max_abs_err) max_abs_err = err;
    const int diff_ulp = std::abs(int(got) - int(ref_bf));
    if (diff_ulp > 1) ++ulp_gt1;
  }
  CHECK(ulp_gt1 == 0 && max_abs_err < 0.05f,
        "O1 multi-wave register-tiled reduction matches scalar reference within <=1 BF16 ULP");

  // Mode B: Synchronous launch + Cached X & Cached acc + 1 thread (same 2048-row bank -> bit-identical!)
  std::vector<uint16_t> acc_sync_cached;
  int fl_cached = 0, inv_cached = 0;
  const bool ok_b = run_mode("0", "0", "1", "1", "2048", &acc_sync_cached, &fl_cached, &inv_cached);
  CHECK(ok_b, "O1 sync+Cached+1T MoE prefill succeeds and cleans ION");
  CHECK(acc_async_wc == acc_sync_cached,
        "O1 async+WC+4T output is bit-for-bit identical to sync+Cached+1T");
  CHECK(fl_wc < fl_cached,
        "O1 WC default skips pf_exp_x and pf_moe_acc flush_cached calls compared to Cached override");

  // Mode C: Default 6144-row bank (2 waves for L=1024) matches scalar reference within <= 1 BF16 ULP
  std::vector<uint16_t> acc_bank6144;
  int fl_6144 = 0, inv_6144 = 0;
  const bool ok_c = run_mode(nullptr, nullptr, nullptr, nullptr, "6144", &acc_bank6144, &fl_6144, &inv_6144);
  CHECK(ok_c, "O1 default 6144-row bank MoE prefill succeeds and cleans ION");
  int ulp_gt1_6144 = 0;
  if (ok_c && acc_bank6144.size() == size_t(kL) * kHidden) {
    for (size_t i = 0; i < acc_bank6144.size(); ++i) {
      const int diff_ulp = std::abs(int(acc_bank6144[i]) - int(f32_to_bf16(ref_f32[i])));
      if (diff_ulp > 1) ++ulp_gt1_6144;
    }
  } else {
    ulp_gt1_6144 = 1;
  }
  CHECK(ulp_gt1_6144 == 0, "O1 6144-row bank matches scalar reference within <=1 BF16 ULP");

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_EXP_BANK_ROWS");
  ::unsetenv("CV_Q4F_MOE_SYNC_LAUNCH");
  ::unsetenv("CV_Q4F_EXP_X_WC");
  ::unsetenv("CV_Q4F_MOE_ACC_WC");
  ::unsetenv("CV_Q4F_MOE_THREADS");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_o2_qsa_decode_chunked_cpu_select_and_incr_gather() {
  char tmpl[] = "/tmp/q4f_o2qsa_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for O2 QSA decode test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/expert137_o2.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  populate_137_expert_mlp_prefill_nets(nets, 2304, 16384, /*include_1024=*/true);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);
  ::unsetenv("CV_Q4F_TPU_QSA_SELECT");
  ::unsetenv("CV_Q4F_NO_INCR_QSA_GATHER");

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
  CHECK(h != nullptr, "O2 cv_q4f_open succeeds");
  if (!h) return;

  // Hook to tag every KV row produced by pf_L3_pre (stage 0) and qwen4_stage_0 pass2 with its exact
  // global row index (stored in elements [0..1] of K and V), and populate deterministic compressed
  // keys + queries for qsa_group_3 so we can verify exact top-512 group selection, slot stability,
  // pos%4 == 0,1,2,3 handling, and invalidation after snapshot restore / QSA prefill!
  int stage0_prefill_pos = 0;
  int stage0_grp_batch_idx = 0;
  int decode_step_idx = 0;
  std::vector<std::array<float, 128>> true_keys;  // stage 0 compressed keys
  std::array<float, 4 * 128> last_query{};
  std::vector<int> last_pass2_slots;  // row_id observed in each visible slot of hk_buf[0]
  std::vector<int> last_pass2_masked_slots;
  int last_pass2_n_visible = 0;
  int stage0_pass_in_step = 0;
  int decode_row_counter = 0;

  auto fill_key = [](int g, float* dst) {
    for (int d = 0; d < 128; ++d) dst[d] = 0.0f;
    // Encode group index across basis dims so query can precisely choose desired groups!
    dst[0] = float(g % 64) * 0.05f;
    dst[1] = float((g / 64) % 64) * 0.05f;
    dst[2] = (g == 1024) ? 100.0f : 0.0f;  // force group 1024 (at pos=4099, grp_row=3) into top-512!
    dst[3] = float(g) * 0.001f;
  };

  fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                           bm_tensor_t* outs, int out_num) {
    std::string s(net_name ? net_name : "");
    if (s == "qwen4_pf_L3_pre" && out_num >= 3) {
      // Tag K (outs[1]) and V (outs[2]) rows [0..L) with global row IDs
      const int L = outs[1].shape.dims[1];
      auto* kp = static_cast<uint16_t*>(fake_bm::host_ptr(outs[1].device_mem.u.device.device_addr));
      auto* vp = static_cast<uint16_t*>(fake_bm::host_ptr(outs[2].device_mem.u.device.device_addr));
      if (kp && vp) {
        for (int r = 0; r < L; ++r) {
          const int gid = stage0_prefill_pos + r;
          kp[size_t(r) * 512 + 0] = static_cast<uint16_t>(gid & 0xFFFF);
          kp[size_t(r) * 512 + 1] = static_cast<uint16_t>(0xA500u | ((gid >> 16) & 0xFF));
          vp[size_t(r) * 512 + 0] = static_cast<uint16_t>(gid & 0xFFFF);
          vp[size_t(r) * 512 + 1] = static_cast<uint16_t>(0x5A00u | ((gid >> 16) & 0xFF));
        }
      }
      stage0_prefill_pos += L;
    } else if (s == "qsa_group_3" && out_num >= 2) {
      const int n_tok = ins[0].shape.dims[0];
      if (n_tok == 256) {
        auto* kout = static_cast<float*>(fake_bm::host_ptr(outs[1].device_mem.u.device.device_addr));
        if (kout) {
          for (int lg = 0; lg < 64; ++lg) {
            const int g = stage0_grp_batch_idx * 64 + lg;
            fill_key(g, kout + size_t(lg) * 128);
            if (static_cast<int>(true_keys.size()) <= g) true_keys.resize(size_t(g + 1));
            std::memcpy(true_keys[size_t(g)].data(), kout + size_t(lg) * 128, 128 * 4);
          }
        }
        ++stage0_grp_batch_idx;
      } else if (n_tok == 4) {
        // Decode step query + comp_key for stage 0
        auto* qout = static_cast<float*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
        auto* kout = static_cast<float*>(fake_bm::host_ptr(outs[1].device_mem.u.device.device_addr));
        if (qout && kout) {
          // Vary query slightly between steps so ~90% of top-512 groups overlap and ~10% change!
          std::memset(qout, 0, 4 * 4 * 128 * 4);
          const int grp_row = decode_row_counter % 4;
          float* qrow = qout + size_t(grp_row) * 4 * 128;
          // Head 0 selects high-g groups; Head 1 shifts preference slightly by decode_step_idx
          qrow[0 * 128 + 3] = 1.0f;
          qrow[1 * 128 + 0] = (decode_step_idx % 2 == 0) ? 0.4f : -0.4f;
          qrow[2 * 128 + 2] = 1.0f;  // strongly selects newly completed group 1024 when available!
          std::memcpy(last_query.data(), qrow, 4 * 128 * 4);
          const int g = decode_row_counter / 4;
          fill_key(g, kout);
          if (grp_row == 3) {
            if (static_cast<int>(true_keys.size()) <= g) true_keys.resize(size_t(g + 1));
            std::memcpy(true_keys[size_t(g)].data(), kout, 128 * 4);
          }
        }
      }
    } else if (s == "qwen4_stage_0" && in_num >= 10 && out_num >= 4) {
      // Distinguish pass1 (pass_in_step == 0) vs pass2 (pass_in_step == 1) during QSA decode
      if (decode_row_counter >= 2051) {
        if (stage0_pass_in_step == 0) {
          stage0_pass_in_step = 1;
        } else {
          // Pass 2: capture gathered hk_buf[0] (ins[8]), hv_buf[0] (ins[9]), and mask (ins[7])!
          const int win2 = ins[8].shape.dims[1];
          const auto* kp = static_cast<const uint16_t*>(
              fake_bm::host_ptr(ins[8].device_mem.u.device.device_addr));
          const auto* vp = static_cast<const uint16_t*>(
              fake_bm::host_ptr(ins[9].device_mem.u.device.device_addr));
          const auto* mp = static_cast<const uint16_t*>(
              fake_bm::host_ptr(ins[7].device_mem.u.device.device_addr));
          last_pass2_slots.assign(size_t(win2), -1);
          last_pass2_masked_slots.clear();
          last_pass2_n_visible = 0;
          if (kp && vp && mp) {
            for (int r = 0; r < win2; ++r) {
              if (mp[r] == 0) {
                ++last_pass2_n_visible;
                const int kid = int(kp[size_t(r) * 512 + 0]) | (int(kp[size_t(r) * 512 + 1] & 0xFF) << 16);
                const int vid = int(vp[size_t(r) * 512 + 0]) | (int(vp[size_t(r) * 512 + 1] & 0xFF) << 16);
                last_pass2_slots[size_t(r)] = (kid == vid) ? kid : -2;
              } else {
                last_pass2_masked_slots.push_back(r);
              }
            }
          }
          // Tag newly emitted K (outs[2]) and V (outs[3]) with global row id
          auto* kn = static_cast<uint16_t*>(fake_bm::host_ptr(outs[2].device_mem.u.device.device_addr));
          auto* vn = static_cast<uint16_t*>(fake_bm::host_ptr(outs[3].device_mem.u.device.device_addr));
          if (kn && vn) {
            const int gid = decode_row_counter;
            kn[0] = static_cast<uint16_t>(gid & 0xFFFF);
            kn[1] = static_cast<uint16_t>(0xA500u | ((gid >> 16) & 0xFF));
            vn[0] = static_cast<uint16_t>(gid & 0xFFFF);
            vn[1] = static_cast<uint16_t>(0x5A00u | ((gid >> 16) & 0xFF));
          }
          stage0_pass_in_step = 0;
        }
      }
    }
  };

  // Prefill 4096 tokens (2x2048 -> 4 pages of 1024 rows in ChunkedKvArchive, 1024 groups!)
  std::vector<int32_t> pfx4096(4096, 12);
  int next_tok = -1;
  CHECK(cv_q4f_append(h, pfx4096.data(), 4096, nullptr, nullptr, 0, &next_tok, nullptr),
        "O2 prefill 4096 succeeds");
  CHECK(cv_q4f_length(h) == 4096, "O2 length == 4096");

  // Helper: compute exact reference top-512 groups for stage 0 (matching TPU qsa_select bf16_matmul=True)
  auto ref_top512 = [&](int complete) -> std::vector<int> {
    auto rbf = [](float f) -> float {
      uint32_t u = 0;
      std::memcpy(&u, &f, 4);
      uint32_t lsb = (u >> 16) & 1u;
      u += 0x7FFFu + lsb;
      u &= 0xFFFF0000u;
      float out = 0.0f;
      std::memcpy(&out, &u, 4);
      return out;
    };
    std::vector<float> sc(size_t(complete), 0.0f);
    constexpr float kInv = 0.08838834764831845f;
    for (int g = 0; g < complete; ++g) {
      float sum = 0.0f;
      for (int hd = 0; hd < 4; ++hd) {
        float d = 0.0f;
        for (int k = 0; k < 128; ++k) d += rbf(last_query[size_t(hd) * 128 + k]) * rbf(true_keys[size_t(g)][size_t(k)]);
        if (d > 0.0f) sum += d;
      }
      sc[size_t(g)] = sum * kInv;
    }
    std::vector<int> ord(static_cast<size_t>(complete));
    std::iota(ord.begin(), ord.end(), 0);
    std::nth_element(ord.begin(), ord.begin() + 512, ord.end(), [&](int a, int b) {
      if (sc[size_t(a)] != sc[size_t(b)]) return sc[size_t(a)] > sc[size_t(b)];
      return a < b;
    });
    ord.resize(512);
    std::sort(ord.begin(), ord.end());
    return ord;
  };

  // Run 5 consecutive QSA decode steps crossing pos = 4096, 4097, 4098, 4099 (grp_row=3, partial!), 4100 (full!)
  fake_bm::launches.clear();
  std::vector<int> prev_slots;
  int total_reused_slots = 0;
  for (int step = 0; step < 5; ++step) {
    const int pos = 4096 + step;
    decode_step_idx = step;
    decode_row_counter = pos;
    stage0_pass_in_step = 0;
    int32_t tok = 20 + step;
    CHECK(cv_q4f_append(h, &tok, 1, nullptr, nullptr, 0, &next_tok, nullptr),
          "O2 QSA decode step succeeds across page boundary & all pos%4 phases");

    const int complete = (pos + 1) / 4;
    const auto exp_groups = ref_top512(complete);
    std::vector<int> exp_rows;
    for (int g : exp_groups) {
      for (int r = 0; r < 4; ++r) {
        if (g * 4 + r < pos) exp_rows.push_back(g * 4 + r);
      }
    }
    for (int r = complete * 4; r < pos; ++r) exp_rows.push_back(r);
    std::sort(exp_rows.begin(), exp_rows.end());

    std::vector<int> got_rows;
    for (int r : last_pass2_slots) {
      if (r >= 0) got_rows.push_back(r);
    }
    std::sort(got_rows.begin(), got_rows.end());
    CHECK(got_rows == exp_rows,
          "O2 CPU NEON qsa_select + incremental gather matches exact reference KV row set");

    if (step == 3) {
      // pos = 4099 (grp_row == 3): group 1024 is forced into top-512 -> 3 visible rows (4096,4097,4098) + 1 masked slot!
      CHECK(last_pass2_n_visible == 2047,
            "O2 pos%4==3 masks unwritten 4th row of newly completed group 1024 (2047 visible)");
    } else if (step == 4) {
      // pos = 4100 (grp_row == 0): group 1024 now has all 4 rows (4096..4099) archived & visible!
      CHECK(last_pass2_n_visible == 2048,
            "O2 pos%4==0 reloads all 4 rows of group 1024 including row 4099 (2048 visible)");
    } else if (step == 1) {
      CHECK(last_pass2_n_visible == 2049, "O2 pos%4==1 includes 1 tail row (2049 visible)");
    } else if (step == 2) {
      CHECK(last_pass2_n_visible == 2050, "O2 pos%4==2 includes 2 tail rows (2050 visible)");
    }

    if (step > 0 && !prev_slots.empty()) {
      int reused = 0;
      for (int sl = 0; sl < 512; ++sl) {
        if (last_pass2_slots[size_t(sl) * 4] >= 0 &&
            last_pass2_slots[size_t(sl) * 4] == prev_slots[size_t(sl) * 4]) {
          ++reused;
        }
      }
      total_reused_slots += reused;
    }
    prev_slots = last_pass2_slots;
  }

  int tpu_sel_launches = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qsa_select") ++tpu_sel_launches;
  }
  CHECK(tpu_sel_launches == 0, "O2 default CPU NEON qsa_select issues 0 TPU qsa_select launches");
  CHECK(total_reused_slots > 1000,
        "O2 incremental dirty-block gather preserves resident slots across consecutive steps");

  // Save snapshot at pos=4101, reset, restore snapshot, and verify slot cache was invalidated cleanly!
  const size_t snap_sz = cv_q4f_snapshot_size(h);
  std::vector<uint8_t> snap(snap_sz);
  size_t out_snap_sz = 0;
  CHECK(cv_q4f_snapshot_save(h, snap.data(), snap.size(), &out_snap_sz) && out_snap_sz == snap_sz,
        "O2 snapshot_save at pos=4101 succeeds");
  CHECK(cv_q4f_reset(h), "O2 reset succeeds");
  CHECK(cv_q4f_snapshot_restore(h, snap.data(), snap.size()), "O2 snapshot_restore at pos=4101 succeeds");
  decode_step_idx = 5;
  decode_row_counter = 4101;
  stage0_pass_in_step = 0;
  int32_t tok_after_restore = 33;
  CHECK(cv_q4f_append(h, &tok_after_restore, 1, nullptr, nullptr, 0, &next_tok, nullptr),
        "O2 decode after restore_snapshot succeeds");
  {
    const auto exp_groups = ref_top512((4101 + 1) / 4);
    std::vector<int> exp_rows;
    for (int g : exp_groups) {
      for (int r = 0; r < 4; ++r) exp_rows.push_back(g * 4 + r);
    }
    exp_rows.push_back(4100);  // tail row
    std::sort(exp_rows.begin(), exp_rows.end());
    std::vector<int> got_rows;
    for (int r : last_pass2_slots) if (r >= 0) got_rows.push_back(r);
    std::sort(got_rows.begin(), got_rows.end());
    CHECK(got_rows == exp_rows,
          "O2 restore_snapshot invalidates slot cache and reconstructs exact KV row set from ChunkedKvArchive");
  }

  fake_bm::on_launch = nullptr;
  cv_q4f_close(h);
  fake_bm::coeff_infos.clear();
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
        "O2 close cleans all ION buffers");

  // Verify A/B env toggles (CV_Q4F_TPU_QSA_SELECT=1 + CV_Q4F_NO_INCR_QSA_GATHER=1) invoke TPU qsa_select
  fake_bm::reset();
  FakeNetHolder nets2;
  populate_137_expert_mlp_prefill_nets(nets2, 2304, 4096, /*include_1024=*/true);
  ::setenv("CV_Q4F_TPU_QSA_SELECT", "1", 1);
  ::setenv("CV_Q4F_NO_INCR_QSA_GATHER", "1", 1);
  void* h2 = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 4096);
  CHECK(h2 != nullptr, "O2 TPU fallback mode open succeeds");
  if (h2) {
    std::vector<int32_t> pfx2052(2052, 11);
    CHECK(cv_q4f_append(h2, pfx2052.data(), 2052, nullptr, nullptr, 0, &next_tok, nullptr),
          "O2 TPU fallback prefill 2052 succeeds");
    fake_bm::launches.clear();
    int32_t t1 = 7;
    CHECK(cv_q4f_append(h2, &t1, 1, nullptr, nullptr, 0, &next_tok, nullptr),
          "O2 TPU fallback decode step succeeds");
    int tpu_sel_cnt = 0;
    for (const auto& l : fake_bm::launches) if (l.net == "qsa_select") ++tpu_sel_cnt;
    CHECK(tpu_sel_cnt == 10, "CV_Q4F_TPU_QSA_SELECT=1 falls back to 10x TPU qsa_select launches");
    cv_q4f_close(h2);
    fake_bm::coeff_infos.clear();
  }

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_TPU_QSA_SELECT");
  ::unsetenv("CV_Q4F_NO_INCR_QSA_GATHER");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_o3_qsa_prefill_overlap_and_pos2048_boundary() {
  char tmpl[] = "/tmp/q4f_o3qpf_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for O3 QSA prefill test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/expert137_o3.bmodel";

  auto run_pos2048_plus_2048 = [&](bool overlap,
                                   std::vector<std::vector<uint16_t>>* stage0_fa_k_samples,
                                   int* out_stage0_cnt, int* out_l0_2048_cnt,
                                   int* out_fa_cnt, int* out_bank_alternations) -> bool {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_137_expert_mlp_prefill_nets(nets, 2304, 16384, /*include_1024=*/true);
    ::setenv("CV_Q4F_PLE_MEM", "host", 1);
    if (overlap) ::unsetenv("CV_Q4F_NO_QSA_PF_OVERLAP");
    else ::setenv("CV_Q4F_NO_QSA_PF_OVERLAP", "1", 1);

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
    if (!h) return false;

    int stage0_row_pos = 0;
    bool in_second_chunk = false;
    int stage0_fa_seen = 0;
    unsigned long long prev_hk_addr = 0;
    *out_bank_alternations = 0;

    fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                             bm_tensor_t* outs, int out_num) {
      std::string s(net_name ? net_name : "");
      if (s == "qwen4_pf_L3_pre" && out_num >= 3) {
        const int L = outs[1].shape.dims[1];
        auto* kp = static_cast<uint16_t*>(fake_bm::host_ptr(outs[1].device_mem.u.device.device_addr));
        auto* vp = static_cast<uint16_t*>(fake_bm::host_ptr(outs[2].device_mem.u.device.device_addr));
        if (kp && vp) {
          for (int r = 0; r < L; ++r) {
            const uint16_t tag = static_cast<uint16_t>((stage0_row_pos + r) & 0xFFFF);
            kp[size_t(r) * 512] = tag;
            vp[size_t(r) * 512] = static_cast<uint16_t>(tag ^ 0x5555u);
          }
        }
        stage0_row_pos += L;
      } else if (s == "qwen4_qsa_score" && out_num >= 1) {
        const int gpad = outs[0].shape.dims[0];
        auto* sp = static_cast<float*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
        if (sp) {
          for (int g = 0; g < gpad; ++g) sp[g] = float((g * 37 + stage0_fa_seen * 13) % 1021);
        }
      } else if (in_second_chunk && s == "qwen4_pf_fa" && in_num >= 3 && stage0_fa_seen < 8) {
        const unsigned long long hk_addr = ins[1].device_mem.u.device.device_addr;
        if (stage0_fa_seen > 0 && hk_addr != prev_hk_addr) ++(*out_bank_alternations);
        prev_hk_addr = hk_addr;
        const int mk = ins[1].shape.dims[1];
        const auto* kp = static_cast<const uint16_t*>(fake_bm::host_ptr(hk_addr));
        std::vector<uint16_t> sample(size_t(mk), 0);
        if (kp) {
          for (int r = 0; r < mk; ++r) sample[size_t(r)] = kp[size_t(r) * 512];
        }
        stage0_fa_k_samples->push_back(std::move(sample));
        ++stage0_fa_seen;
      }
    };

    std::vector<int32_t> chunk1(2048, 19);
    std::vector<int32_t> chunk2(2048, 29);
    int next_tok = -1;
    bool ok = cv_q4f_append(h, chunk1.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr);
    ok = ok && (cv_q4f_length(h) == 2048);

    fake_bm::launches.clear();
    in_second_chunk = true;
    ok = ok && cv_q4f_append(h, chunk2.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr);
    ok = ok && (cv_q4f_length(h) == 4096);

    *out_stage0_cnt = 0;
    *out_l0_2048_cnt = 0;
    *out_fa_cnt = 0;
    for (const auto& l : fake_bm::launches) {
      if (l.net == "qwen4_stage_0") ++(*out_stage0_cnt);
      else if (l.net == "qwen4_pf_L0_pre" && l.in_dims[0][1] == 2048) ++(*out_l0_2048_cnt);
      else if (l.net == "qwen4_pf_fa") ++(*out_fa_cnt);
    }

    fake_bm::on_launch = nullptr;
    cv_q4f_close(h);
    fake_bm::coeff_infos.clear();
    return ok && fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() &&
           fake_bm::free_while_mapped_errors == 0;
  };

  std::vector<std::vector<uint16_t>> ov_samples, ser_samples;
  int ov_s0 = -1, ov_l0 = -1, ov_fa = -1, ov_alt = -1;
  int ser_s0 = -1, ser_l0 = -1, ser_fa = -1, ser_alt = -1;
  CHECK(run_pos2048_plus_2048(true, &ov_samples, &ov_s0, &ov_l0, &ov_fa, &ov_alt),
        "O3 pos=2048+2048 overlapped QSA prefill succeeds");
  CHECK(ov_s0 == 0 && ov_l0 == 1 && ov_fa == 80,
        "O3 pos=2048+2048 executes in 1x L=2048 batched QSA chunk (0 seq=1/step_one_qsa, 80 pf_fa)");
  CHECK(ov_alt == 7,
        "O3 double-buffered QSA prefill gather alternates ping-pong KV banks on all 7 slice transitions");

  CHECK(run_pos2048_plus_2048(false, &ser_samples, &ser_s0, &ser_l0, &ser_fa, &ser_alt),
        "O3 pos=2048+2048 serial fallback succeeds");
  CHECK(ser_alt == 0, "O3 serial fallback reuses single stage bank");
  CHECK(ov_samples == ser_samples,
        "O3 double-buffered overlapped QSA gather feeds bit-identical KV rows to pf_fa as serial");

  // Edge cases at pos=2048: +2, +3, +4, +5, and +8 with CV_Q4F_QSA_EXACT_TAIL=8
  fake_bm::reset();
  FakeNetHolder nets3;
  populate_137_expert_mlp_prefill_nets(nets3, 2304, 16384, /*include_1024=*/true);
  ::unsetenv("CV_Q4F_NO_QSA_PF_OVERLAP");
  ::unsetenv("CV_Q4F_QSA_EXACT_TAIL");
  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
  CHECK(h != nullptr, "O3 edge-case engine open succeeds");
  if (h) {
    std::vector<int32_t> p2048(2048, 11);
    std::vector<int32_t> tail(8, 22);
    int next_tok = -1;

    // 2048 + 2 -> 2050 (causal)
    CHECK(cv_q4f_append(h, p2048.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr) &&
              cv_q4f_append(h, tail.data(), 2, nullptr, nullptr, 0, &next_tok, nullptr) &&
              cv_q4f_length(h) == 2050,
          "O3 edge case pos=2048+2 succeeds cleanly");

    // 2048 + 3 -> 2051 (causal)
    CHECK(cv_q4f_reset(h) &&
              cv_q4f_append(h, p2048.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr) &&
              cv_q4f_append(h, tail.data(), 3, nullptr, nullptr, 0, &next_tok, nullptr) &&
              cv_q4f_length(h) == 2051,
          "O3 edge case pos=2048+3 succeeds cleanly");

    // 2048 + 4 -> 2052 (direct batched QSA L=4, 0 stage_0)
    CHECK(cv_q4f_reset(h) &&
              cv_q4f_append(h, p2048.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr),
          "O3 reset + 2048 before +4");
    fake_bm::launches.clear();
    CHECK(cv_q4f_append(h, tail.data(), 4, nullptr, nullptr, 0, &next_tok, nullptr) &&
              cv_q4f_length(h) == 2052,
          "O3 edge case pos=2048+4 succeeds");
    int s0_p4 = 0, l0_p4 = 0;
    for (const auto& l : fake_bm::launches) {
      if (l.net == "qwen4_stage_0") ++s0_p4;
      else if (l.net == "qwen4_pf_L0_pre" && l.in_dims[0][1] == 4) ++l0_p4;
    }
    CHECK(s0_p4 == 0 && l0_p4 == 1, "O3 pos=2048+4 runs direct batched QSA L=4 with 0 seq=1/step_one_qsa");

    // 2048 + 5 -> 2053 (batched QSA L=4 + 1x step_one_qsa at pos=2052)
    CHECK(cv_q4f_reset(h) &&
              cv_q4f_append(h, p2048.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr) &&
              cv_q4f_append(h, tail.data(), 5, nullptr, nullptr, 0, &next_tok, nullptr) &&
              cv_q4f_length(h) == 2053,
          "O3 edge case pos=2048+5 succeeds cleanly");

    // 2048 + 8 with CV_Q4F_QSA_EXACT_TAIL=8 -> defensive causal fallback [2048..2051) + 5x step_one_qsa
    ::setenv("CV_Q4F_QSA_EXACT_TAIL", "8", 1);
    CHECK(cv_q4f_reset(h) &&
              cv_q4f_append(h, p2048.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr) &&
              cv_q4f_append(h, tail.data(), 8, nullptr, nullptr, 0, &next_tok, nullptr) &&
              cv_q4f_length(h) == 2056,
          "O3 edge case pos=2048+8 with QSA_EXACT_TAIL=8 falls back cleanly without failing");
    ::unsetenv("CV_Q4F_QSA_EXACT_TAIL");

    cv_q4f_close(h);
    fake_bm::coeff_infos.clear();
  }

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_NO_QSA_PF_OVERLAP");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_o4_snapshot_slimming_cached_rec_and_precompress() {
  char tmpl[] = "/tmp/q4f_o4snp_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for O4 snapshot test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/expert137_o4.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  populate_137_expert_mlp_prefill_nets(nets, 2304, 16384, /*include_1024=*/true);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);
  ::unsetenv("CV_Q4F_NO_SNAP_PRECOMPRESS");

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
  CHECK(h != nullptr, "O4 cv_q4f_open succeeds");
  if (!h) return;

  // Tag each GDN recurrent state output (outs[1]) with a unique counter so we verify rec_buf/rec_vaddr
  // swap lockstep across all 30 linear layers!
  uint32_t gdn_launch_seq = 0;
  std::vector<uint32_t> expected_rec_tags(30, 0);
  int gdn_layer_idx = 0;
  bool record_gdn = true;
  bool capture_stage_recs = false;
  std::vector<uint32_t> restored_rec_tags(30, 0);

  fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                           bm_tensor_t* outs, int out_num) {
    std::string s(net_name ? net_name : "");
    if (record_gdn && s == "qwen4_pf_gdn" && out_num >= 2) {
      ++gdn_launch_seq;
      const uint32_t tag = 0xCAFE0000u | gdn_launch_seq;
      auto* rp = static_cast<uint32_t*>(fake_bm::host_ptr(outs[1].device_mem.u.device.device_addr));
      if (rp) {
        rp[0] = tag;
        rp[1] = tag ^ 0x12345678u;
      }
      // Each linear layer runs 8x L=256 GDN chunks for L=2048
      expected_rec_tags[size_t(gdn_layer_idx)] = tag;
      if ((gdn_launch_seq % 8u) == 0u) gdn_layer_idx = (gdn_layer_idx + 1) % 30;
    } else if (capture_stage_recs && s.rfind("qwen4_stage_", 0) == 0 && in_num >= 5) {
      const int st_id = std::atoi(s.c_str() + 12);
      if (st_id >= 0 && st_id < 10) {
        for (int j = 0; j < 3; ++j) {
          const auto* rp = static_cast<const uint32_t*>(
              fake_bm::host_ptr(ins[2 + j].device_mem.u.device.device_addr));
          if (rp) restored_rec_tags[size_t(st_id * 3 + j)] = rp[0];
        }
      }
    }
  };

  // 1) Prefill 2048 tokens -> check pre-compressed snapshot size (~78.5 MB < 82 MB vs 160 MB old!)
  std::vector<int32_t> p2048(2048, 17);
  int next_tok = -1;
  CHECK(cv_q4f_append(h, p2048.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr),
        "O4 prefill 2048 succeeds");
  record_gdn = false;

  const size_t sz2k = cv_q4f_snapshot_size(h);
  CHECK(sz2k > 70u * 1024u * 1024u && sz2k < 82u * 1024u * 1024u,
        "O4 2K snapshot pre-compression slims size from 160 MB to ~78.5 MB");

  std::vector<uint8_t> snap2k(sz2k);
  size_t out2k = 0;
  const int d2s_before = fake_bm::d2s_partial_calls;
  CHECK(cv_q4f_snapshot_save(h, snap2k.data(), snap2k.size(), &out2k) && out2k == sz2k,
        "O4 2K pre-compressed snapshot_save succeeds");
  const int d2s_save = fake_bm::d2s_partial_calls - d2s_before;
  CHECK(d2s_save == 11,
        "O4 save_snapshot reads rec_buf via Cached mmap (only 11 d2s calls for conv+ple, 0 for rec_buf)");

  // Verify Q4F2 header fields
  struct SnapHdrView {
    uint32_t magic;
    int32_t length, position, ple_prev0, ple_prev1, qsa_groups_done, hist_base;
  } hdr2k{};
  std::memcpy(&hdr2k, snap2k.data(), sizeof(hdr2k));
  CHECK(hdr2k.magic == 0x51344632u && hdr2k.length == 2048 &&
            hdr2k.qsa_groups_done == 512 && hdr2k.hist_base == 2048,
        "O4 2K snapshot preserves Q4F2 magic with pre-compressed qsa_groups_done=512, hist_base=2048");

  // 2) Reset, restore 2K snapshot, verify s2d skips rec_buf AND all 30 swapped rec_buf tags survived!
  CHECK(cv_q4f_reset(h), "O4 reset before 2K restore succeeds");
  const int s2d_before = fake_bm::s2d_partial_calls;
  CHECK(cv_q4f_snapshot_restore(h, snap2k.data(), snap2k.size()), "O4 2K snapshot_restore succeeds");
  const int s2d_restore = fake_bm::s2d_partial_calls - s2d_before;
  CHECK(s2d_restore == 11,
        "O4 restore_snapshot writes rec_buf via Cached mmap (only 11 s2d calls for conv+ple, 0 for rec_buf)");

  // Verify restored rec_buf[0..29] values match final GDN tags (proving rec_vaddr swapped in lockstep!)
  capture_stage_recs = true;
  int32_t dec_t = 99;
  CHECK(cv_q4f_append(h, &dec_t, 1, nullptr, nullptr, 0, &next_tok, nullptr),
        "O4 causal decode at pos=2048 after 2K pre-compressed restore succeeds");
  capture_stage_recs = false;
  CHECK(restored_rec_tags == expected_rec_tags,
        "O4 rec_buf Cached mmap swap lockstep preserves exact recurrent state across all 30 linear layers");

  // Continue 1-by-1 across kQsaExactThreshold (2049, 2050, 2051, 2052)
  for (int step = 0; step < 4; ++step) {
    int32_t dt = 100 + step;
    CHECK(cv_q4f_append(h, &dt, 1, nullptr, nullptr, 0, &next_tok, nullptr),
          "O4 decode crossing pos=2051 after pre-compressed 2K restore succeeds");
  }
  CHECK(cv_q4f_length(h) == 2053, "O4 length == 2053 after crossing QSA threshold");

  // 3) Restore 2K snapshot again and continue +2048 QSA prefill -> 0 qsa_group calls for [0..2048)!
  CHECK(cv_q4f_snapshot_restore(h, snap2k.data(), snap2k.size()), "O4 second 2K restore succeeds");
  fake_bm::launches.clear();
  CHECK(cv_q4f_append(h, p2048.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr) &&
            cv_q4f_length(h) == 4096,
        "O4 2K pre-compressed restore + 2048 QSA continuation reaches 4096");
  int grp256_cnt = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net.rfind("qsa_group_", 0) == 0 && l.in_dims[0][0] == 256) ++grp256_cnt;
  }
  CHECK(grp256_cnt == 80,
        "O4 2K->4K continuation runs only 80 qsa_group batches for [2048..4096) (0 re-compression of [0..2048))");

  // 4) Save & restore 4096 QSA snapshot -> verify restore skips hk_buf/hv_buf flushes (30 rec flushes only!)
  const size_t sz4k = cv_q4f_snapshot_size(h);
  std::vector<uint8_t> snap4k(sz4k);
  size_t out4k = 0;
  CHECK(cv_q4f_snapshot_save(h, snap4k.data(), snap4k.size(), &out4k) && out4k == sz4k,
        "O4 4K QSA snapshot_save succeeds");
  CHECK(cv_q4f_reset(h), "O4 reset before 4K restore succeeds");
  const int fl_before = fake_bm::flush_partial_calls;
  CHECK(cv_q4f_snapshot_restore(h, snap4k.data(), snap4k.size()), "O4 4K QSA snapshot_restore succeeds");
  const int fl_4k_restore = fake_bm::flush_partial_calls - fl_before;
  CHECK(fl_4k_restore == 30,
        "O4 QSA restore (len>2051) skips 46 MiB hk/hv flushes (only 30 rec_buf Cached flushes)");

  // 5) Partial non-multiple length=1500 in [1024..2048]: pre-compresses 1280 tokens (320 groups) + 220 tail
  CHECK(cv_q4f_reset(h), "O4 reset before 1500 partial pre-compress test");
  std::vector<int32_t> p1500(1500, 23);
  CHECK(cv_q4f_append(h, p1500.data(), 1500, nullptr, nullptr, 0, &next_tok, nullptr),
        "O4 prefill 1500 succeeds");
  const size_t sz1500 = cv_q4f_snapshot_size(h);
  std::vector<uint8_t> snap1500(sz1500);
  size_t out1500 = 0;
  CHECK(cv_q4f_snapshot_save(h, snap1500.data(), snap1500.size(), &out1500) && out1500 == sz1500,
        "O4 1500 partial pre-compressed snapshot_save succeeds");
  SnapHdrView hdr1500{};
  std::memcpy(&hdr1500, snap1500.data(), sizeof(hdr1500));
  CHECK(hdr1500.length == 1500 && hdr1500.qsa_groups_done == 320 && hdr1500.hist_base == 1280,
        "O4 1500 snapshot pre-compresses 320 groups (hist_base=1280) with 220-token tail");
  CHECK(cv_q4f_reset(h) && cv_q4f_snapshot_restore(h, snap1500.data(), snap1500.size()) &&
            cv_q4f_append(h, p1500.data(), 600, nullptr, nullptr, 0, &next_tok, nullptr) &&
            cv_q4f_length(h) == 2100,
        "O4 1500 partial pre-compressed snapshot restores and continues across 2048->2100 cleanly");

  fake_bm::on_launch = nullptr;
  cv_q4f_close(h);
  fake_bm::coeff_infos.clear();
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
        "O4 close unmaps and frees all ION buffers cleanly");
  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_NO_SNAP_PRECOMPRESS");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_o5_emmc_l0_overlap_cross4k_and_qsa_spec() {
  char tmpl[] = "/tmp/q4f_o5emmc_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for O5 eMMC test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  write_synthetic_trans_table(dir + "/ple_trans_v1.bin", 248320);
  std::string bmodel_path = dir + "/expert137_o5.bmodel";
  ::setenv("CV_Q4F_ALLOW_NONDIRECT", "1", 1);

  std::vector<int32_t> toks4096(4096);
  for (int i = 0; i < 4096; ++i) toks4096[i] = 10 + (i % 120);

  auto run_cold4k = [&](bool async_on, bool l0_ov_on,
                        std::vector<std::vector<uint16_t>>* captured_l1_ples,
                        std::vector<unsigned long long>* captured_l1_addrs,
                        CvQ4fPleStats* out_st) -> bool {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_137_expert_mlp_prefill_nets(nets, 2304, 16384, /*include_1024=*/true);
    ::setenv("CV_Q4F_PLE_MEM", "emmc_direct", 1);
    ::setenv("CV_Q4F_PLE_CACHE_MB", "4", 1);
    ::setenv("CV_Q4F_PLE_IO_THREADS", "2", 1);
    ::setenv("CV_Q4F_PLE_IO_BACKEND", "pread", 1);
    ::setenv("CV_Q4F_PLE_HOT_CACHE", "off", 1);
    ::setenv("CV_Q4F_PLE_SPEC_PREFETCH", "0", 1);
    ::setenv("CV_Q4F_PLE_PREFILL_ASYNC", async_on ? "1" : "0", 1);
    if (l0_ov_on) ::unsetenv("CV_Q4F_NO_L0_PLE_OVERLAP");
    else ::setenv("CV_Q4F_NO_L0_PLE_OVERLAP", "1", 1);

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
    if (!h) return false;
    cv_q4f_ple_stats_reset(h);

    fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                             bm_tensor_t*, int) {
      if (net_name && std::strcmp(net_name, "qwen4_pf_L1_pre") == 0 && in_num >= 3 &&
          ins[2].shape.dims[1] == 2048) {
        const unsigned long long addr = ins[2].device_mem.u.device.device_addr;
        captured_l1_addrs->push_back(addr);
        const auto* pp = static_cast<const uint16_t*>(fake_bm::host_ptr(addr));
        if (pp) {
          captured_l1_ples->emplace_back(pp, pp + size_t(2048) * 2048);
        }
      }
    };

    int next_tok = -1;
    bool ok = cv_q4f_append(h, toks4096.data(), 4096, nullptr, nullptr, 0, &next_tok, nullptr);
    ok = ok && (cv_q4f_length(h) == 4096);
    cv_q4f_ple_stats(h, out_st);

    fake_bm::on_launch = nullptr;
    cv_q4f_close(h);
    fake_bm::coeff_infos.clear();
    return ok && fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() &&
           fake_bm::free_while_mapped_errors == 0;
  };

  // 1) Cold 4K with O5-1 (Layer 0 overlap) + O5-2 (cross-boundary causal->QSA async bank 1)
  std::vector<std::vector<uint16_t>> async_ples, sync_ples;
  std::vector<unsigned long long> async_addrs, sync_addrs;
  CvQ4fPleStats st_async{}, st_sync{};
  CHECK(run_cold4k(true, true, &async_ples, &async_addrs, &st_async),
        "O5 cold 4K with L0 overlap + cross-boundary causal->QSA async succeeds");
  CHECK(run_cold4k(false, false, &sync_ples, &sync_addrs, &st_sync),
        "O5 cold 4K synchronous reference succeeds");
  std::vector<std::vector<uint16_t>> vpp_ples;
  std::vector<unsigned long long> vpp_addrs;
  CvQ4fPleStats st_vpp{};
  ::setenv("CV_Q4F_PLE_CACHE_VPP", "1", 1);
  CHECK(run_cold4k(true, true, &vpp_ples, &vpp_addrs, &st_vpp), "VPP row cache releases its mapped payload");
  ::unsetenv("CV_Q4F_PLE_CACHE_VPP");
  CHECK(vpp_ples == sync_ples && st_vpp.cache_bytes == st_sync.cache_bytes,
        "VPP cache placement preserves rows and budget");
  CHECK(async_addrs.size() == 2 && async_addrs[0] != async_addrs[1],
        "O5-2 cross-boundary 4K triggers async PLE prefetch into alternate pf_ple_buf bank for QSA Chunk 0");
  CHECK(sync_addrs.size() == 2 && sync_addrs[0] == sync_addrs[1],
        "O5 synchronous reference reuses bank 0 for both chunks");
  CHECK(async_ples == sync_ples,
        "O5-1 L0 overlap + O5-2 cross-boundary prefetch deliver bit-identical PLE tensors to Layer 1");
  CHECK(st_async.prefill_tokens == 4096 && st_async.lookups == 4096ull * 16ull,
        "O5 cold 4K PLE stats count all 4096 tokens x 16 heads");

  // 2) O5-3: QSA Decode Spec Prefetch & Rescue in step_one_qsa + O5-4 ple_hot_init_v1.bin auto-discovery
  // First create a valid ple_hot_init_v1.bin in dir (with NO .ple_hot_cache_v1.bin!)
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_137_expert_mlp_prefill_nets(nets, 2304, 4096, /*include_1024=*/true);
    ::setenv("CV_Q4F_PLE_MEM", "emmc_direct", 1);
    ::setenv("CV_Q4F_PLE_CACHE_MB", "4", 1);
    ::setenv("CV_Q4F_PLE_HOT_CACHE", "ple_hot_init_v1.bin", 1);
    ::setenv("CV_Q4F_PLE_HOT_SAVE", "1", 1);
    ::setenv("CV_Q4F_PLE_SPEC_PREFETCH", "0", 1);
    void* hs = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 4096);
    CHECK(hs != nullptr, "O5 seed engine open succeeds");
    if (hs) {
      int next_tok = -1;
      CHECK(cv_q4f_append(hs, toks4096.data(), 64, nullptr, nullptr, 0, &next_tok, nullptr),
            "O5 seed prefill 64 populates hot cache");
      cv_q4f_close(hs);
      fake_bm::coeff_infos.clear();
    }
    ::unsetenv("CV_Q4F_PLE_HOT_SAVE");
  }

  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_137_expert_mlp_prefill_nets(nets, 2304, 4096, /*include_1024=*/true);
    ::setenv("CV_Q4F_PLE_MEM", "emmc_direct", 1);
    ::setenv("CV_Q4F_PLE_CACHE_MB", "4", 1);
    ::unsetenv("CV_Q4F_PLE_HOT_CACHE");  // Must auto-discover ple_hot_init_v1.bin!
    ::setenv("CV_Q4F_PLE_SPEC_PREFETCH", "1", 1);
    ::setenv("CV_Q4F_PLE_SPEC_BUDGET_MS", "16", 1);
    ::setenv("CV_Q4F_PLE_PREFILL_ASYNC", "1", 1);
    ::unsetenv("CV_Q4F_NO_L0_PLE_OVERLAP");

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 4096);
    CHECK(h != nullptr, "O5 auto-discover prior + QSA spec engine open succeeds");
    if (h) {
      CHECK(cv_q4f_ple_wait_warmup(h, 5000), "O5 background warmup finishes cleanly");
      CvQ4fPleStats wst{};
      cv_q4f_ple_stats(h, &wst);
      CHECK(wst.warmup_done == 1 && wst.warmup_loaded_rows > 0,
            "O5-4 auto-discovers ple_hot_init_v1.bin fallback when .ple_hot_cache_v1.bin is absent");

      // Enter QSA regime (pos=2052) using unique tokens outside the synthetic transition pair (10,20)->30
      std::vector<int32_t> p2052(2052, 77);
      int next_tok = -1;
      CHECK(cv_q4f_append(h, p2052.data(), 2052, nullptr, nullptr, 0, &next_tok, nullptr),
            "O5 prefill 2052 to enter QSA decode succeeds");
      cv_q4f_ple_stats_reset(h);

      // Add a tiny 4 ms delay on qwen4_stage_0 pass2 so spec_thread runs comfortably during QSA decode
      fake_bm::on_launch = [](const char* net_name, const bm_tensor_t*, int, bm_tensor_t*, int) {
        if (net_name && std::strcmp(net_name, "qwen4_stage_0") == 0) {
          ::usleep(4000);
        }
      };
      // Feed 10 -> 20 -> 30 (synthetic ple_trans_v1.bin predicts 20 after 10, and 30 after (10,20)!)
      const int32_t seq3[3] = {10, 20, 30};
      for (int i = 0; i < 3; ++i) {
        CHECK(cv_q4f_append(h, &seq3[i], 1, nullptr, nullptr, 0, &next_tok, nullptr),
              "O5-3 QSA decode step with spec prefetch succeeds");
      }
      CvQ4fPleStats qst{};
      cv_q4f_ple_stats(h, &qst);
      CHECK(qst.spec_steps >= 1 && qst.spec_cand_hits >= 1 && qst.spec_prefetch_rows > 0,
            "O5-3 step_one_qsa triggers kick_speculative_prefetch and tracks spec rescue hits");

      fake_bm::on_launch = nullptr;
      cv_q4f_close(h);
      fake_bm::coeff_infos.clear();
    }
  }

  ::unsetenv("CV_Q4F_ALLOW_NONDIRECT");
  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_PLE_CACHE_MB");
  ::unsetenv("CV_Q4F_PLE_IO_THREADS");
  ::unsetenv("CV_Q4F_PLE_IO_BACKEND");
  ::unsetenv("CV_Q4F_PLE_HOT_CACHE");
  ::unsetenv("CV_Q4F_PLE_SPEC_PREFETCH");
  ::unsetenv("CV_Q4F_PLE_SPEC_BUDGET_MS");
  ::unsetenv("CV_Q4F_PLE_PREFILL_ASYNC");
  ::unsetenv("CV_Q4F_NO_L0_PLE_OVERLAP");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::unlink((dir + "/ple_trans_v1.bin").c_str());
  ::unlink((dir + "/ple_hot_init_v1.bin").c_str());
  ::rmdir(dir.c_str());
}

struct FakeP1ScaleBacking {
  uint64_t gs_addr = 0;
  uint64_t us_addr = 0;
  uint64_t ds_addr = 0;
};

FakeP1ScaleBacking populate_141_p1_shift_nets(FakeNetHolder& h, int kv_win = 2304,
                                              int qsa_groups = 16384, bool tier2_qsa = false,
                                              bool fused = false, bool windows = false) {
  fake_bm::coeff_infos.clear();
  // Allocate real backing memory in fake_bm heap for gs/us/ds so init_packed_expert_scales() reads real bytes!
  constexpr unsigned int kScaleBytes = 256u * 16u * 512u * 2u;  // 4 MiB
  FakeP1ScaleBacking backing;
  backing.gs_addr = fake_bm::alloc_addr(kScaleBytes);
  backing.us_addr = fake_bm::alloc_addr(kScaleBytes);
  backing.ds_addr = fake_bm::alloc_addr(kScaleBytes);

  auto push_layer_coeffs = [&](std::vector<bm_coeff_info_t>& cis, int lid) {
    const uint64_t base = 0x200000000ULL + uint64_t(lid) * 0x20000000ULL;
    auto push = [&](const char* path, uint64_t addr, unsigned int sz) {
      bm_coeff_info_t ci{};
      std::snprintf(ci.path, sizeof(ci.path), "%s", path);
      ci.device_mem = bm_mem_from_device(addr, sz);
      cis.push_back(ci);
    };
    push("tpu.Mlp.1", base + 0x00000000ULL, 256u * 512u * 1024u);
    push("tpu.Mlp.2", backing.gs_addr, kScaleBytes);
    push("tpu.Mlp.5", base + 0x09000000ULL, 256u * 512u * 1024u);
    push("tpu.Mlp.6", backing.us_addr, kScaleBytes);
    push("tpu.Mlp.9", base + 0x12000000ULL, 256u * 2048u * 256u);
    push("tpu.Mlp.10", backing.ds_addr, kScaleBytes);
  };

  // 1) Half-layer shifted decode: shift_head + 9x shift_stage_{0..8} + shift_tail (11 nets)
  {
    std::vector<std::vector<int>> hins = {
        {1, 1, 8192}, {3, 4, 8192}, {1, 32, 128, 128}, {1, 32, 128, 128}, {1, 32, 128, 128},
        {1, 1, 1, 64}, {1, 1, 1, 64}, {1, 1, 2048}, {1, 9, 8192},
    };
    std::vector<std::vector<int>> houts = {
        {1, 1, 8192}, {3, 4, 8192}, {1, 1, 8192}, {1, 1, 2, 256}, {1, 1, 2, 256},
        {1, 1, 4}, {1, 9, 8192}, {1, 1, 2048},
    };
    h.add("qwen4_shift_head", hins, std::vector<bm_data_type_t>(hins.size(), BM_BFLOAT16),
          houts, std::vector<bm_data_type_t>(houts.size(), BM_BFLOAT16));
    auto& cis = fake_bm::coeff_infos["qwen4_shift_head"];
    for (int lid = 0; lid < 3; ++lid) push_layer_coeffs(cis, lid);
  }
  auto add_window = [&](const std::string& name, std::vector<std::vector<int>> in,
                        const std::vector<std::vector<int>>& out, size_t kv) {
    if (!windows) return;
    in.push_back({513});
    std::vector<std::vector<std::vector<int>>> inputs, outputs;
    for (int g : {2048, 4096, 8192, 16384, 32768}) {
      in[kv] = in[kv + 1] = {g, 2048};
      inputs.push_back(in);
      outputs.push_back(out);
    }
    std::vector<bm_data_type_t> dt(in.size(), BM_BFLOAT16);
    dt.back() = BM_INT32;
    h.add_multi(name, inputs, dt, outputs, std::vector<bm_data_type_t>(out.size(), BM_BFLOAT16));
    h.owned.back()->info.core_num = 4;
    h.owned.back()->info.addr_mode = ADDR_MODE_IO_TAG;
  };
  if (windows) {
    std::vector<std::vector<int>> in = {{1, 1, 16, 256}, {1, 2304, 2, 256}, {1, 2304, 2, 256},
                                        {1, 1, 1, 2304}};
    h.add("qwen4_cb_fa_2304", in, std::vector<bm_data_type_t>(4, BM_BFLOAT16),
          {in.front()}, {BM_BFLOAT16});
    add_window("qwen4_qsa_fa", in, {in.front()}, 1);
  }
  const std::vector<int> wins = {64, 128, 512, kv_win};
  for (int s = 0; s < 9; ++s) {
    const std::string sname = "qwen4_shift_stage_" + std::to_string(s);
    std::vector<std::vector<std::vector<int>>> sin, sout;
    for (int w : wins) {
      sin.push_back({
          {1, 1, 8192}, {1, 1, 8192}, {1, 1, 4},
          {1, w, 2, 256}, {1, w, 2, 256}, {1, 1, 1, w},  // zero-Concat mk=win!
          {3, 4, 8192}, {1, 32, 128, 128}, {1, 32, 128, 128}, {1, 32, 128, 128},
          {1, 1, 1, 64}, {1, 1, 1, 64},
      });
      sout.push_back({
          {1, 1, 8192}, {3, 4, 8192}, {1, 1, 8192},
          {1, 1, 2, 256}, {1, 1, 2, 256}, {1, 1, 4}, {1, 1, 2048},
      });
    }
    h.add_multi(sname, sin, std::vector<bm_data_type_t>(12, BM_BFLOAT16),
                sout, std::vector<bm_data_type_t>(7, BM_BFLOAT16));
    add_window("qwen4_qsa_shift_stage_" + std::to_string(s), sin.back(), sout.back(), 3);
    auto& cis = fake_bm::coeff_infos[sname];
    for (int j = 0; j < 4; ++j) push_layer_coeffs(cis, 4 * s + 3 + j);
  }
  {
    std::vector<std::vector<std::vector<int>>> tin, tout;
    for (int w : wins) {
      tin.push_back({{1, 1, 8192}, {1, 1, 8192}, {1, 1, 4}, {1, w, 2, 256}, {1, w, 2, 256}, {1, 1, 1, w}});
      tout.push_back({{1, 1, 8192}});
    }
    h.add_multi("qwen4_shift_tail", tin, std::vector<bm_data_type_t>(6, BM_BFLOAT16),
                tout, {BM_BFLOAT16});
    add_window("qwen4_qsa_shift_tail", tin.back(), tout.back(), 3);
    push_layer_coeffs(fake_bm::coeff_infos["qwen4_shift_tail"], 39);
  }

  // 2) 80x decoupled prefill pre/mid nets
  const std::vector<int> pf_lens = {4, 16, 64, 256, 512, 1024, 2048};
  for (int lid = 0; lid < 40; ++lid) {
    const bool is_attn = (lid % 4 == 3);
    const bool has_ple = (lid == 1);
    std::vector<std::vector<std::vector<int>>> pre_in, pre_out, mid_in, mid_out;
    for (int L : pf_lens) {
      if (is_attn) {
        pre_in.push_back({{1, L, 8192}, {1, L, 1, 64}, {1, L, 1, 64}});
        pre_out.push_back({{1, L, 16, 256}, {1, L, 2, 256}, {1, L, 2, 256}, {1, L, 4096}, {1, L, 4}, {1, L, 2048}});
        mid_in.push_back({{1, L, 8192}, {1, L, 4096}, {1, L, 4096}, {1, L, 4}});
      } else {
        std::vector<std::vector<int>> pi = {{1, L, 8192}, {1, 4, 8192}};
        std::vector<std::vector<int>> po = {{1, L, 16, 128}, {1, L, 16, 128}, {1, L, 32, 128}, {1, L, 32},
                                            {1, L, 32}, {1, L, 4096}, {1, L, 4}, {1, 4, 8192}};
        if (has_ple) {
          pi.push_back({1, L, 2048});
          pi.push_back({1, 9, 8192});
          po.push_back({1, 9, 8192});
          po.push_back({1, L, 8192});
        }
        pre_in.push_back(pi);
        pre_out.push_back(po);
        mid_in.push_back({{1, L, 8192}, {1, L, 32, 128}, {1, L, 4096}, {1, L, 4}});
      }
      mid_out.push_back({{1, L, 8192}, {1, L, 2048}, {1, L, 4}, {1, L, 8}, {1, L, 8}});
    }
    h.add_multi("qwen4_pf_L" + std::to_string(lid) + "_pre",
                pre_in, std::vector<bm_data_type_t>(pre_in[0].size(), BM_BFLOAT16),
                pre_out, std::vector<bm_data_type_t>(pre_out[0].size(), BM_BFLOAT16));
    h.add_multi("qwen4_pf_L" + std::to_string(lid) + "_mid",
                mid_in, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
                mid_out, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16});
  }

  // 3) O7 Packed 1x/2x/4x expert MLP + pf_row_gather (4 nets)
  {
    auto add_packed_exp = [&](const std::string& name, int cnt, const std::vector<int>& ms) {
      std::vector<std::vector<std::vector<int>>> ei, eo;
      std::vector<bm_data_type_t> idt = {BM_BFLOAT16};
      for (int k = 0; k < cnt; ++k) {
        idt.push_back(BM_UINT8);
        idt.push_back(BM_UINT8);
        idt.push_back(BM_UINT8);
        idt.push_back(BM_BFLOAT16);
      }
      for (int M : ms) {
        std::vector<std::vector<int>> s_in = {{cnt, M, 2048}};
        for (int k = 0; k < cnt; ++k) {
          s_in.push_back({512, 1024});
          s_in.push_back({512, 1024});
          s_in.push_back({2048, 256});
          s_in.push_back({3, 16384});
        }
        ei.push_back(std::move(s_in));
        eo.push_back({{cnt, M, 2048}});
      }
      h.add_multi(name, ei, idt, eo, {BM_BFLOAT16});
    };
    add_packed_exp("qwen4_pf_expert_mlp", 1, {16, 32, 64, 128, 256, 512, 1024});
    add_packed_exp("qwen4_pf_expert_mlp_2x", 2, {16, 32, 64, 128, 256});
    add_packed_exp("qwen4_pf_expert_mlp_4x", 4, {16, 32, 64, 128});

    std::vector<std::vector<std::vector<int>>> gi, go;
    for (int R : {128, 256, 512, 1024, 2048, 4096, 6144}) {
      gi.push_back({{2048, 2048}, {R}});
      go.push_back({{R, 2048}});
    }
    h.add_multi("qwen4_pf_row_gather", gi, {BM_BFLOAT16, BM_INT32}, go, {BM_BFLOAT16});
  }

  // 4) O8 GDN (including L=512, 1024) + hc_add + pf_fa + lm_head (4 nets)
  h.add_multi("qwen4_pf_gdn",
              {{{1, 4, 16, 128}, {1, 4, 16, 128}, {1, 4, 32, 128}, {1, 4, 32}, {1, 4, 32},
                {1, 32, 128, 128}, {4, 4}, {1, 1, 4, 4}, {2, 1, 4, 4}, {1, 1, 4, 4}},
               {{1, 16, 16, 128}, {1, 16, 16, 128}, {1, 16, 32, 128}, {1, 16, 32}, {1, 16, 32},
                {1, 32, 128, 128}, {16, 16}, {1, 1, 16, 16}, {4, 1, 16, 16}, {1, 1, 16, 16}},
               {{1, 64, 16, 128}, {1, 64, 16, 128}, {1, 64, 32, 128}, {1, 64, 32}, {1, 64, 32},
                {1, 32, 128, 128}, {64, 64}, {1, 1, 64, 64}, {6, 1, 64, 64}, {1, 1, 64, 64}},
               {{1, 256, 16, 128}, {1, 256, 16, 128}, {1, 256, 32, 128}, {1, 256, 32}, {1, 256, 32},
                {1, 32, 128, 128}, {64, 64}, {1, 1, 64, 64}, {6, 1, 64, 64}, {1, 1, 64, 64}},
               {{1, 512, 16, 128}, {1, 512, 16, 128}, {1, 512, 32, 128}, {1, 512, 32}, {1, 512, 32},
                {1, 32, 128, 128}, {64, 64}, {1, 1, 64, 64}, {6, 1, 64, 64}, {1, 1, 64, 64}},
               {{1, 1024, 16, 128}, {1, 1024, 16, 128}, {1, 1024, 32, 128}, {1, 1024, 32}, {1, 1024, 32},
                {1, 32, 128, 128}, {64, 64}, {1, 1, 64, 64}, {6, 1, 64, 64}, {1, 1, 64, 64}}},
              std::vector<bm_data_type_t>(10, BM_BFLOAT16),
              {{{1, 4, 32, 128}, {1, 32, 128, 128}}, {{1, 16, 32, 128}, {1, 32, 128, 128}},
               {{1, 64, 32, 128}, {1, 32, 128, 128}}, {{1, 256, 32, 128}, {1, 32, 128, 128}},
               {{1, 512, 32, 128}, {1, 32, 128, 128}}, {{1, 1024, 32, 128}, {1, 32, 128, 128}}},
              {BM_BFLOAT16, BM_BFLOAT16});
  {
    std::vector<std::vector<std::vector<int>>> hi, ho;
    for (int L : pf_lens) {
      hi.push_back({{1, L, 8192}, {1, L, 2048}, {1, L, 4}});
      ho.push_back({{1, L, 8192}});
    }
    h.add_multi("qwen4_pf_hc_add", hi, {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16}, ho, {BM_BFLOAT16});
  }
  h.add("qwen4_lm_head", {{1, 1, 8192}}, {BM_BFLOAT16},
        {{1, 62080}, {1, 62080}, {1, 62080}, {1, 62080}, {1, 4}, {1, 4}},
        {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32, BM_INT32});
  h.add_multi("qwen4_pf_fa",
              {{{1, 4, 16, 256}, {1, 2112, 2, 256}, {1, 2112, 2, 256}, {1, 1, 4, 2112}},
               {{1, 16, 16, 256}, {1, 2112, 2, 256}, {1, 2112, 2, 256}, {1, 1, 16, 2112}},
               {{1, 64, 16, 256}, {1, 2112, 2, 256}, {1, 2112, 2, 256}, {1, 1, 64, 2112}},
               {{1, 256, 16, 256}, {1, 2304, 2, 256}, {1, 2304, 2, 256}, {1, 1, 256, 2304}},
               {{1, 512, 16, 256}, {1, 2560, 2, 256}, {1, 2560, 2, 256}, {1, 1, 512, 2560}}},
              {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16},
              {{{1, 4, 4096}}, {{1, 16, 4096}}, {{1, 64, 4096}}, {{1, 256, 4096}}, {{1, 512, 4096}}},
              {BM_BFLOAT16});

  // 5) O6 BF16 QSA score (mq=1 + prefill) + BF16 qsa_group_{3..39} + qsa_kv_gather + qsa_select (13 nets)
  {
    std::vector<std::vector<std::vector<int>>> si, so;
    std::vector<int> mq1_gs = tier2_qsa
        ? std::vector<int>{1024, 1536, 2048, 3072, 4096, 4608, 6144, 8192, 8704, 10752, 12288, 16384, 16896, 20480, 24576, 32768}
        : std::vector<int>{1024, 2048, 4096, 8192, 16384, 32768};
    for (int G : mq1_gs) {
      si.push_back({{1, 4, 128}, {G, 128}});
      so.push_back({{G}});
    }
    if (fused) {
      std::vector<std::vector<std::vector<int>>> joined;
      for (int G : mq1_gs) joined.push_back({{1, 2048}, {1, 64}, {1, 64}, {G, 128}});
      for (int i = 3; i < 40; i += 4) {
        h.add_multi("qwen4_qsa_query_" + std::to_string(i), joined,
                    {BM_BFLOAT16, BM_FLOAT32, BM_FLOAT32, BM_BFLOAT16}, so, {BM_BFLOAT16});
        h.owned.back()->info.core_num = 4;
        h.owned.back()->info.addr_mode = ADDR_MODE_IO_TAG;
      }
    }
    for (int mq : {4, 16, 64}) {
      for (int G : {1024, 4096, 32768}) {
        si.push_back({{mq, 4, 128}, {G, 128}});
        so.push_back({{G}});
      }
    }
    for (int G : {1024, 2048, 4096, 8192, 16384, 32768}) {
      si.push_back({{256, 4, 128}, {G, 128}});
      so.push_back({{G}});
    }
    h.add_multi("qwen4_qsa_score", si, {BM_BFLOAT16, BM_BFLOAT16}, so,
                {tier2_qsa ? BM_BFLOAT16 : BM_FLOAT32});
  }
  for (int s = 0; s < 10; ++s) {
    std::vector<std::vector<std::vector<int>>> gi = {
        {{4, 2048}, {4, 64}, {4, 64}},
        {{256, 2048}, {256, 64}, {256, 64}},
    };
    std::vector<std::vector<std::vector<int>>> go = {
        {{4, 4, 128}, {1, 128}},
        {{256, 4, 128}, {64, 128}},
    };
    if (tier2_qsa) {
      gi.push_back({{1, 2048}, {1, 64}, {1, 64}});
      go.push_back({{1, 4, 128}, {1, 128}});
    }
    h.add_multi("qsa_group_" + std::to_string(s * 4 + 3), gi,
                {BM_BFLOAT16, BM_FLOAT32, BM_FLOAT32}, go,
                {BM_BFLOAT16, BM_BFLOAT16});
  }
  {
    std::vector<std::vector<std::vector<int>>> ki, ko;
    std::vector<int> ns = tier2_qsa ? std::vector<int>{4, 8, 16, 32, 64, 513, 576}
                                    : std::vector<int>{513, 576};
    for (int G : {2048, 4096, 8192, 16384, 32768}) {
      for (int N : ns) {
        ki.push_back({{G, 2048}, {G, 2048}, {N}});
        ko.push_back({{N, 2048}, {N, 2048}});
      }
    }
    h.add_multi("qwen4_qsa_kv_gather", ki, {BM_BFLOAT16, BM_BFLOAT16, BM_INT32},
                ko, {BM_BFLOAT16, BM_BFLOAT16});
  }
  h.add("qsa_select",
        {{4, 128}, {qsa_groups, 128}, {1}}, {BM_FLOAT32, BM_FLOAT32, BM_FLOAT32},
        {{2051}}, {BM_INT32});

  // 6) Vision (29 nets) -> total 11 + 80 + 4 + 4 + 13 + 29 = 141 nets
  h.add("qwen4_vision_stem", {{256, 1536}}, {BM_FLOAT32}, {{256, 1152}}, {BM_FLOAT32});
  for (int i = 0; i < 27; ++i) {
    h.add("qwen4_vision_" + std::to_string(i),
          {{256, 1152}, {256, 72}, {256, 72}}, {BM_FLOAT32, BM_FLOAT32, BM_FLOAT32},
          {{256, 1152}}, {BM_FLOAT32});
  }
  h.add("qwen4_vision_merger", {{256, 1152}}, {BM_FLOAT32}, {{64, 2048}}, {BM_FLOAT32});
  return backing;
}

void test_engine_p1_o6_o9_shift_short_and_ion_qsa_decode() {
  char tmpl[] = "/tmp/q4f_p1o6_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for P1 O6+O9 test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/p1_shift141.bmodel";

  // Mode A: 64 GB ION-resident QSA + ShiftStage 1-Pass
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_141_p1_shift_nets(nets, 2304, 16384);
    ::setenv("CV_Q4F_PLE_MEM", "host", 1);
    ::setenv("CV_Q4F_ION_KV", "1", 1);
    ::setenv("CV_Q4F_PACKED_SCALES", "host", 1);  // keep fast in test

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
    CHECK(h != nullptr, "P1 141-net ShiftStage open succeeds");
    if (!h) return;
    CHECK(cv_q4f_net_count(h) == 141, "P1 ShiftStage net count == 141");
    CHECK(fake_bm::unaligned_mmap_errors == 0, "P1 ShiftStage all ION mmaps 4KB-aligned");

    // 1) O9 Short Decode: single burst of 12 launches, 1 sync, zero-Concat mask [1,1,1,64]
    fake_bm::launches.clear();
    fake_bm::syncs = 0;
    int32_t tok0 = 42;
    int next_tok = -1;
    CHECK(cv_q4f_append(h, &tok0, 1, nullptr, nullptr, 0, &next_tok, nullptr),
          "P1 O9 short decode step 0 succeeds");
    CHECK(fake_bm::launches.size() == 12 && fake_bm::syncs == 1,
          "P1 O9 short decode issues 12 launches (head+9*shift+tail+lm) in 1 sync");
    CHECK(fake_bm::launches[0].net == "qwen4_shift_head" &&
              fake_bm::launches[1].net == "qwen4_shift_stage_0" &&
              fake_bm::launches[10].net == "qwen4_shift_tail" &&
              fake_bm::launches[11].net == "qwen4_lm_head",
          "P1 O9 short decode follows exact shift_head -> shift_stage_0..8 -> shift_tail -> lm_head order");
    CHECK(fake_bm::launches[1].in_dims.size() >= 6 &&
              fake_bm::launches[1].in_dims[5].size() == 4 &&
              fake_bm::launches[1].in_dims[5][3] == 64,
          "P1 O9 zero-Concat FA mask has exact width win=64 (not win+1=65)");
    CHECK(cv_q4f_reset(h), "P1 reset before 4096 prefill");

    // 2) O6 ION-Resident 1-Pass QSA Decode across all 4 pos%4 phases & lazy 8K growth
    int last_s0_vis = -1;
    std::vector<int32_t> last_s0_gather_idx;
    int last_s0_arch_groups = 0;
    int step_pos = 0;
    bool force_cur_grp_in_top512 = true;
    int stage_score_idx = 0;
    int stage_gather_idx = 0;

    fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                             bm_tensor_t* outs, int out_num) {
      std::string s(net_name ? net_name : "");
      if (s == "qwen4_qsa_score" && in_num >= 2 && outs && out_num >= 1 &&
          ins[0].shape.dims[0] == 1) {
        const int gpad = outs[0].shape.dims[0];
        auto* sp = static_cast<float*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
        if (sp) {
          for (int g = 0; g < gpad; ++g) sp[g] = float(g % 257) * 0.01f;
          const int cur_grp = step_pos / 4;
          if (stage_score_idx == 0 && cur_grp < gpad) {
            sp[cur_grp] = force_cur_grp_in_top512 ? 999.0f : -999.0f;
          }
        }
        ++stage_score_idx;
      } else if (s == "qwen4_qsa_kv_gather" && in_num >= 3 && ins[2].shape.dims[0] == 513) {
        if (stage_gather_idx == 0) {
          last_s0_arch_groups = ins[0].shape.dims[0];
          const auto* ip = static_cast<const int32_t*>(
              fake_bm::host_ptr(ins[2].device_mem.u.device.device_addr));
          if (ip) last_s0_gather_idx.assign(ip, ip + 513);
        }
        ++stage_gather_idx;
      } else if (s == "qwen4_shift_stage_0" && in_num >= 6) {
        const int w = ins[5].shape.dims[3];
        const auto* mp = static_cast<const uint16_t*>(
            fake_bm::host_ptr(ins[5].device_mem.u.device.device_addr));
        if (mp && w == 2304) {
          int vis = 0;
          for (int i = 0; i < w; ++i) {
            if (mp[i] == 0) ++vis;
          }
          last_s0_vis = vis;
        }
      }
    };

    std::vector<int32_t> p4096(4096, 15);
    CHECK(cv_q4f_append(h, p4096.data(), 4096, nullptr, nullptr, 0, &next_tok, nullptr),
          "P1 O6 4096 prefill succeeds");
    CHECK(cv_q4f_length(h) == 4096, "P1 O6 length == 4096");

    // Step across pos = 4096 (r=0), 4097 (r=1), 4098 (r=2), 4099 (r=3, in top512), 4100 (r=0),
    // plus 4101 (r=1), 4102 (r=2), 4103 (r=3, NOT in top512!)
    for (int st = 0; st < 8; ++st) {
      step_pos = 4096 + st;
      force_cur_grp_in_top512 = (st < 5);  // st==3 tests cur_grp IN top512; st==7 tests NOT in top512
      stage_score_idx = 0;
      stage_gather_idx = 0;
      fake_bm::launches.clear();
      fake_bm::syncs = 0;
      int32_t tk = 50 + st;
      CHECK(cv_q4f_append(h, &tk, 1, nullptr, nullptr, 0, &next_tok, nullptr),
            "P1 O6 1-Pass ION QSA decode step succeeds");

      int n_head = 0, n_sh = 0, n_tail = 0, n_kvg = 0, n_sc1 = 0, n_qsel = 0;
      for (const auto& l : fake_bm::launches) {
        if (l.net == "qwen4_shift_head") ++n_head;
        else if (l.net.rfind("qwen4_shift_stage_", 0) == 0) ++n_sh;
        else if (l.net == "qwen4_shift_tail") ++n_tail;
        else if (l.net == "qwen4_qsa_kv_gather" && l.in_dims[2][0] == 513) ++n_kvg;
        else if (l.net == "qwen4_qsa_score" && l.in_dims[0][0] == 1) ++n_sc1;
        else if (l.net == "qsa_select") ++n_qsel;
      }
      CHECK(n_head == 1 && n_sh == 9 && n_tail == 1 && n_kvg == 10 && n_sc1 == 10 && n_qsel == 0,
            "P1 O6 1-Pass ION QSA runs 1x head + 9x shift + 1x tail + 10x kv_gather(513) + 10x qsa_score(mq=1) + 0 qsa_select");
      CHECK(fake_bm::syncs == 11, "P1 O6 1-Pass ION QSA completes in exactly 11 syncs");
      CHECK(last_s0_arch_groups == 2048, "P1 O6 4K context uses lazy 8K (G_arch=2048) ION KV archive");

      const int r = step_pos % 4;
      if (r == 0) {
        CHECK(last_s0_vis == 2049, "P1 O6 pos%4==0 mask has 2048 top + 1 self = 2049 visible");
      } else if (r == 1) {
        CHECK(last_s0_vis == 2050, "P1 O6 pos%4==1 mask has 2048 top + 2 tail(incl self) = 2050 visible");
      } else if (r == 2) {
        CHECK(last_s0_vis == 2051, "P1 O6 pos%4==2 mask has 2048 top + 3 tail(incl self) = 2051 visible");
      } else if (r == 3 && force_cur_grp_in_top512) {
        CHECK(last_s0_vis == 2048,
              "P1 O6 pos%4==3 (cur_grp in top512) has 512*4=2048 visible incl self row 3");
      } else if (r == 3 && !force_cur_grp_in_top512) {
        CHECK(last_s0_vis == 2049,
              "P1 O6 pos%4==3 (cur_grp NOT in top512) unmasks 2048 top + 1 self at slot 2051 -> 2049 visible");
        CHECK(last_s0_gather_idx.size() == 513 && last_s0_gather_idx[512] == step_pos / 4,
              "P1 O6 pos%4==3 (cur_grp NOT in top512) places cur_grp into gather slot 512");
      }
    }

    // 3) Lazy ION growth across 8K (4104 -> 8200) must seamlessly promote G_arch 2048 -> 4096!
    std::vector<int32_t> p4096b(4096, 21);
    CHECK(cv_q4f_append(h, p4096b.data(), 4096, nullptr, nullptr, 0, &next_tok, nullptr),
          "P1 O6 lazy ION growth across 8K boundary (4104->8200) succeeds");
    step_pos = cv_q4f_length(h);
    stage_score_idx = 0;
    stage_gather_idx = 0;
    int32_t tk8k = 88;
    CHECK(cv_q4f_append(h, &tk8k, 1, nullptr, nullptr, 0, &next_tok, nullptr),
          "P1 O6 decode after 8K lazy ION growth succeeds");
    CHECK(last_s0_arch_groups == 4096,
          "P1 O6 crossing 8K grows ION KV archive lazily from G_arch=2048 to G_arch=4096");

    fake_bm::on_launch = nullptr;
    cv_q4f_close(h);
    fake_bm::coeff_infos.clear();
    CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
          "P1 O6 ION mode closes with 0 leaked ION allocs/mmaps");
  }

  // Mode B: 32 GB Host Fallback (CV_Q4F_ION_KV=0) still runs 1-Pass ShiftStage cleanly
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_141_p1_shift_nets(nets, 2304, 16384);
    ::setenv("CV_Q4F_PLE_MEM", "host", 1);
    ::setenv("CV_Q4F_ION_KV", "0", 1);
    ::setenv("CV_Q4F_PACKED_SCALES", "host", 1);

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
    CHECK(h != nullptr, "P1 O6 32 GB Host fallback (CV_Q4F_ION_KV=0) open succeeds");
    if (h) {
      std::vector<int32_t> p4096(4096, 19);
      int next_tok = -1;
      CHECK(cv_q4f_append(h, p4096.data(), 4096, nullptr, nullptr, 0, &next_tok, nullptr),
            "P1 O6 Host fallback 4096 prefill succeeds");
      fake_bm::launches.clear();
      fake_bm::syncs = 0;
      for (int st = 0; st < 4; ++st) {
        int32_t tk = 60 + st;
        CHECK(cv_q4f_append(h, &tk, 1, nullptr, nullptr, 0, &next_tok, nullptr),
              "P1 O6 Host fallback 1-Pass ShiftStage QSA decode succeeds");
      }
      int n_kvg = 0, n_head = 0, n_sh = 0, n_tail = 0;
      for (const auto& l : fake_bm::launches) {
        if (l.net == "qwen4_qsa_kv_gather") ++n_kvg;
        else if (l.net == "qwen4_shift_head") ++n_head;
        else if (l.net.rfind("qwen4_shift_stage_", 0) == 0) ++n_sh;
        else if (l.net == "qwen4_shift_tail") ++n_tail;
      }
      CHECK(n_kvg == 0 && n_head == 4 && n_sh == 36 && n_tail == 4 && fake_bm::syncs == 84,
            "P1 O6 Host fallback issues 0 qsa_kv_gather and runs 1-Pass ShiftStage (1 head + 9 shift + 1 tail per step)");
      cv_q4f_close(h);
      fake_bm::coeff_infos.clear();
      CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
            "P1 O6 Host fallback closes with 0 leaked ION allocs/mmaps");
    }
  }

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_ION_KV");
  ::unsetenv("CV_Q4F_PACKED_SCALES");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_p1_o7_packed_scales_4x_moe_and_row_gather() {
  char tmpl[] = "/tmp/q4f_p1o7_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for P1 O7 test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/p1_o7.bmodel";

  auto run_o7 = [&](const char* scale_mode, const char* rg_mode,
                    int* out_4x, int* out_rg, bool* out_scale_exact, int* out_inv_calls) -> bool {
    fake_bm::reset();
    FakeNetHolder nets;
    FakeP1ScaleBacking backing = populate_141_p1_shift_nets(nets, 2304, 4096);

    // Fill deterministic non-trivial patterns into expert 0 of gs/us/ds to verify bit-exact packing!
    auto* gs_p = static_cast<uint16_t*>(fake_bm::host_ptr(backing.gs_addr));
    auto* us_p = static_cast<uint16_t*>(fake_bm::host_ptr(backing.us_addr));
    auto* ds_p = static_cast<uint16_t*>(fake_bm::host_ptr(backing.ds_addr));
    for (int l = 0; l < 16; ++l) {
      for (int il = 0; il < 32; ++il) {
        for (int gh = 0; gh < 16; ++gh) {
          const size_t idx = (size_t(l) * 32u + size_t(il)) * 16u + size_t(gh);
          gs_p[idx] = static_cast<uint16_t>(0x3C00u + ((l * 17 + il * 5 + gh) & 0xFFu));
          us_p[idx] = static_cast<uint16_t>(0x3D00u + ((l * 13 + il * 7 + gh) & 0xFFu));
        }
      }
    }
    for (int gi = 0; gi < 4; ++gi) {
      for (int h = 0; h < 2048; ++h) {
        ds_p[size_t(gi) * 2048u + size_t(h)] = static_cast<uint16_t>(0x3E00u + ((gi * 31 + h) & 0xFFu));
      }
    }

    ::setenv("CV_Q4F_PLE_MEM", "host", 1);
    ::setenv("CV_Q4F_PACKED_SCALES", scale_mode, 1);
    ::setenv("CV_Q4F_TPU_ROW_GATHER", rg_mode, 1);
    ::setenv("CV_Q4F_MOE_SYNC_LAUNCH", "1", 1);

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 4096);
    if (!h) return false;

    *out_scale_exact = false;
    bool checked_scale = false;
    fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                             bm_tensor_t* outs, int out_num) {
      std::string s(net_name ? net_name : "");
      if (s.rfind("qwen4_pf_L", 0) == 0 && s.find("_mid") != std::string::npos && out_num >= 5) {
        // Assign uniform routing across 16 experts so multiple M buckets have >= 4 experts -> triggers 4x!
        const int L = outs[3].shape.dims[1];
        auto* idx_p = static_cast<uint16_t*>(fake_bm::host_ptr(outs[3].device_mem.u.device.device_addr));
        auto* w_p = static_cast<uint16_t*>(fake_bm::host_ptr(outs[4].device_mem.u.device.device_addr));
        if (idx_p && w_p) {
          for (int t = 0; t < L; ++t) {
            for (int k = 0; k < 8; ++k) {
              const int e = (t * 8 + k) % 16;
              idx_p[size_t(t) * 8 + k] = f32_to_bf16(float(e));
              w_p[size_t(t) * 8 + k] = f32_to_bf16(0.125f);
            }
          }
        }
      } else if (!checked_scale &&
                 (s == "qwen4_pf_expert_mlp_4x" || s == "qwen4_pf_expert_mlp_2x" ||
                  s == "qwen4_pf_expert_mlp") &&
                 in_num >= 5) {
        // Verify slot 0's packed scale buffer matches exact (0x4100, scale) transpose & interleaving for expert 0
        // (expert 0 is always scheduled first in slot 0 when bucket contains experts 0..15)
        const auto* sp = static_cast<const uint16_t*>(
            fake_bm::host_ptr(ins[4].device_mem.u.device.device_addr));
        if (sp) {
          checked_scale = true;
          bool ok_s = true;
          // Check gs slice [0 .. 16384): dst[il*256 + l*16 + gh] -> (0x4100, gs[l*512 + il*16 + gh])
          for (int il = 0; il < 32 && ok_s; ++il) {
            for (int l = 0; l < 16 && ok_s; ++l) {
              for (int gh = 0; gh < 16 && ok_s; ++gh) {
                const size_t pos = (size_t(il) * 16u + size_t(l)) * 16u + size_t(gh);
                const uint16_t exp_gs = gs_p[(size_t(l) * 32u + size_t(il)) * 16u + size_t(gh)];
                const uint16_t exp_us = us_p[(size_t(l) * 32u + size_t(il)) * 16u + size_t(gh)];
                if (sp[pos * 2u] != 0x4100u || sp[pos * 2u + 1u] != exp_gs) ok_s = false;
                if (sp[16384u + pos * 2u] != 0x4100u || sp[16384u + pos * 2u + 1u] != exp_us) ok_s = false;
              }
            }
          }
          // Check ds slice [32768 .. 49152): dst[h*4 + gi] -> (0x4100, ds[gi*2048 + h])
          for (int hh = 0; hh < 2048 && ok_s; ++hh) {
            for (int gi = 0; gi < 4 && ok_s; ++gi) {
              const size_t pos = size_t(hh) * 4u + size_t(gi);
              const uint16_t exp_ds = ds_p[size_t(gi) * 2048u + size_t(hh)];
              if (sp[32768u + pos * 2u] != 0x4100u || sp[32768u + pos * 2u + 1u] != exp_ds) ok_s = false;
            }
          }
          *out_scale_exact = ok_s;
        }
      }
    };

    fake_bm::launches.clear();
    const int inv0 = fake_bm::invalidate_partial_calls;
    std::vector<int32_t> toks(256, 25);
    int next_tok = -1;
    bool ok = cv_q4f_append(h, toks.data(), 256, nullptr, nullptr, 0, &next_tok, nullptr);
    *out_inv_calls = fake_bm::invalidate_partial_calls - inv0;
    *out_4x = 0;
    *out_rg = 0;
    for (const auto& l : fake_bm::launches) {
      if (l.net == "qwen4_pf_expert_mlp_4x") ++(*out_4x);
      else if (l.net == "qwen4_pf_row_gather") ++(*out_rg);
    }

    fake_bm::on_launch = nullptr;
    cv_q4f_close(h);
    fake_bm::coeff_infos.clear();
    return ok && fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() &&
           fake_bm::free_while_mapped_errors == 0;
  };

  int n4x_all = 0, rg_all = 0, inv_all = 0;
  bool sc_ion = false;
  CHECK(run_o7("ion", "all", &n4x_all, &rg_all, &sc_ion, &inv_all),
        "P1 O7 ION packed scales + TPU row gather (all) succeeds and cleans ION");
  CHECK(sc_ion, "P1 O7 pre-interleaved packed scales (gs/us/ds) match (0x4100, scale) transpose bit-exact");
  CHECK(n4x_all >= 40 * 4, "P1 O7 schedules 18-IO qwen4_pf_expert_mlp_4x across all 40 layers");
  CHECK(rg_all >= 80, "P1 O7 TPU row gather (all) dispatches qwen4_pf_row_gather for every wave");

  int n4x_w0 = 0, rg_w0 = 0, inv_w0 = 0;
  bool sc_host = false;
  CHECK(run_o7("host", "wave0", &n4x_w0, &rg_w0, &sc_host, &inv_w0),
        "P1 O7 Host 24MiB scratch fallback + TPU row gather (wave0) succeeds and cleans ION");
  CHECK(sc_host, "P1 O7 Host fallback packed scales match (0x4100, scale) bit-exact");
  CHECK(rg_w0 == 40, "P1 O7 TPU row gather (wave0) runs exactly 1 gather per layer (40 total)");

  int n4x_off = 0, rg_off = 0, inv_off = 0;
  bool sc_off = false;
  CHECK(run_o7("host", "off", &n4x_off, &rg_off, &sc_off, &inv_off),
        "P1 O7 TPU row gather (off) succeeds and cleans ION");
  CHECK(rg_off == 0 && inv_all < inv_off,
        "P1 O7 row gather (off) issues 0 qwen4_pf_row_gather and (all) skips pf_mm_buf invalidates");

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_PACKED_SCALES");
  ::unsetenv("CV_Q4F_TPU_ROW_GATHER");
  ::unsetenv("CV_Q4F_MOE_SYNC_LAUNCH");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_p1_o6_ion_qsa_prefill_gdn1024_and_snapshot() {
  char tmpl[] = "/tmp/q4f_p1pf_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for P1 O6+O8 prefill+snapshot test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/p1_pf.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  populate_141_p1_shift_nets(nets, 2304, 16384);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);
  ::setenv("CV_Q4F_ION_KV", "1", 1);
  ::setenv("CV_Q4F_PACKED_SCALES", "host", 1);

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
  CHECK(h != nullptr, "P1 O6+O8 prefill+snapshot open succeeds");
  if (!h) return;

  // 1) Causal 2048 prefill -> verify O8 GDN L=1024 executes 60x (2 per linear layer x 30)!
  fake_bm::launches.clear();
  std::vector<int32_t> p2048(2048, 31);
  int next_tok = -1;
  CHECK(cv_q4f_append(h, p2048.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr),
        "P1 O8 2048 causal prefill succeeds");
  int gdn1024_cnt = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_pf_gdn" && !l.in_dims.empty() && l.in_dims[0][1] == 1024) ++gdn1024_cnt;
  }
  CHECK(gdn1024_cnt == 60, "P1 O8 2048 prefill dispatches exactly 60x qwen4_pf_gdn(L=1024)");

  // 2) QSA +2048 prefill (2048->4096) -> verify ION-resident D2D qsa_kv_gather(N=576) x 80!
  fake_bm::launches.clear();
  CHECK(cv_q4f_append(h, p2048.data(), 2048, nullptr, nullptr, 0, &next_tok, nullptr) &&
            cv_q4f_length(h) == 4096,
        "P1 O6 ION-resident D2D QSA prefill (2048->4096) succeeds");
  int kvg576_cnt = 0, fa256_cnt = 0, sc256_cnt = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net == "qwen4_qsa_kv_gather" && l.in_dims[2][0] == 576) ++kvg576_cnt;
    else if (l.net == "qwen4_pf_fa" && l.in_dims[0][1] == 256) ++fa256_cnt;
    else if (l.net == "qwen4_qsa_score" && l.in_dims[0][0] == 256) ++sc256_cnt;
  }
  CHECK(kvg576_cnt == 80 && fa256_cnt == 80 && sc256_cnt == 80,
        "P1 O6 ION QSA prefill (2048->4096) issues 80x kv_gather(576) + 80x pf_fa(256) + 80x BF16 qsa_score(256)");

  // 3) Snapshot save + reset + restore at 4096 + 1-Pass QSA decode step
  const size_t snap_sz = cv_q4f_snapshot_size(h);
  std::vector<uint8_t> snap(snap_sz);
  size_t out_sz = 0;
  CHECK(cv_q4f_snapshot_save(h, snap.data(), snap.size(), &out_sz) && out_sz == snap_sz,
        "P1 O6 BF16 ION snapshot_save at 4096 succeeds");
  CHECK(cv_q4f_reset(h) && cv_q4f_length(h) == 0, "P1 O6 reset clears length");
  CHECK(cv_q4f_snapshot_restore(h, snap.data(), snap.size()) && cv_q4f_length(h) == 4096,
        "P1 O6 BF16 ION snapshot_restore at 4096 succeeds");
  int32_t dt = 77;
  CHECK(cv_q4f_append(h, &dt, 1, nullptr, nullptr, 0, &next_tok, nullptr) && cv_q4f_length(h) == 4097,
        "P1 O6 1-Pass ION QSA decode after snapshot_restore reaches 4097");

  cv_q4f_close(h);
  fake_bm::coeff_infos.clear();
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
        "P1 O6+O8 close cleans all ION buffers");

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_ION_KV");
  ::unsetenv("CV_Q4F_PACKED_SCALES");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_q4_cb_switch(bool wide) {
  const int limit = wide ? 8 : 4;
  char tmpl[] = "/tmp/q4f_cb_XXXXXX";
  auto* path = ::mkdtemp(tmpl);
  CHECK(path, "create CB scratch");
  if (!path) return;
  const std::string dir(path);
  write_synthetic_ext_weights(dir);
  fake_bm::reset();
  FakeNetHolder nets;
  populate_141_p1_shift_nets(nets, 2304, 16384, true, wide, wide);
  auto add = [&](std::string name, int inputs, int outputs) {
    nets.add("qwen4_cb_" + name, std::vector<std::vector<int>>(inputs, {1}),
             std::vector<bm_data_type_t>(inputs, BM_BFLOAT16), std::vector<std::vector<int>>(outputs, {1}),
             std::vector<bm_data_type_t>(outputs, BM_BFLOAT16));
  };
  for (int win : {64, 128, 512, 2304})
    if (!wide || win != 2304) add("fa_" + std::to_string(win), 4, 1);
  using Shapes = std::vector<std::vector<int>>;
  auto batch_net = [&](std::string name, const Shapes& in, const Shapes& out) {
    nets.add("qwen4_cb_" + name, in, std::vector<bm_data_type_t>(in.size(), BM_BFLOAT16),
             out, std::vector<bm_data_type_t>(out.size(), BM_BFLOAT16));
    nets.owned.back()->info.addr_mode = ADDR_MODE_IO_TAG;
  };
  if (wide) {
    std::vector<Shapes> ins, outs;
    for (int win : {64, 128, 512, 2304}) {
      Shapes x;
      for (int i = 0; i < 2; ++i)
        x.insert(x.end(), {{1,1,16,256}, {1,win,2,256}, {1,win,2,256}, {1,1,1,win}});
      ins.push_back(x);
      outs.push_back({{1,1,4096}, {1,1,4096}});
    }
    nets.add_multi("qwen4_pair_fa", ins, std::vector<bm_data_type_t>(8, BM_BFLOAT16),
                   outs, {BM_BFLOAT16, BM_BFLOAT16});
    nets.owned.back()->info.addr_mode = ADDR_MODE_IO_TAG;
    nets.owned.back()->info.core_num = 4;
    ins.clear();
    outs.clear();
    for (int g : {2048, 4096, 8192, 16384, 32768}) {
      Shapes x;
      for (int i = 0; i < 2; ++i)
        x.insert(x.end(), {{1, 1, 16, 256}, {g, 2048}, {g, 2048}, {1, 1, 1, 2304}, {513}});
      ins.push_back(x);
      outs.push_back({{1, 1, 4096}, {1, 1, 4096}});
    }
    std::vector<bm_data_type_t> types(10, BM_BFLOAT16);
    types[4] = types[9] = BM_INT32;
    nets.add_multi("qwen4_pair_qsa_fa", ins, types, outs, {BM_BFLOAT16, BM_BFLOAT16});
    nets.owned.back()->info.addr_mode = ADDR_MODE_IO_TAG;
    nets.owned.back()->info.core_num = 4;
  }
  for (int b = 2; b <= limit; ++b) {
    if (!wide && b == 3) continue;
    const auto tag = "_b" + std::to_string(b);
    const Shapes tail = {{b,1,8192}, {b,1,8192}, {b,1,4}, {b,1,4096}};
    for (int i = 0; i <= 9; ++i) {
      Shapes inputs = i ? tail : Shapes{{b,1,8192}};
      inputs.push_back({3*b,4,8192});
      inputs.insert(inputs.end(), 3, {b,32,128,128});
      inputs.insert(inputs.end(), 2, {b,1,1,64});
      if (!i) inputs.insert(inputs.end(), {{b,1,2048}, {b,9,8192}});
      Shapes outputs = {{b,1,8192}, {3*b,4,8192}, {b,1,8192}};
      const int r = b > 4 ? b : 1;
      outputs.insert(outputs.end(), 2*b/r, {r,1,2,256});
      outputs.push_back({b,1,4});
      if (!i) outputs.push_back({b,9,8192});
      outputs.insert(outputs.end(), b/r, {r,1,2048});
      batch_net((i ? "shift_stage_" + std::to_string(i-1) : "shift_head") + tag, inputs, outputs);
    }
    batch_net("shift_tail" + tag, tail, {{b,1,8192}});
    if (b > 4) {
      Shapes rows(2*b, {1,512});
      rows.insert(rows.end(), b, {1,2048});
      batch_net("scatter" + tag, {{b,3072}}, rows);
    }
    nets.add("qwen4_cb_lm_head" + tag, {{1, b, 8192}}, {BM_BFLOAT16},
             {{b, 62080}, {b, 62080}, {b, 62080}, {b, 62080}, {b, 4}, {b, 4}},
             {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_FLOAT32, BM_INT32});
  }
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);
  ::setenv("CV_Q4F_ION_KV", "1", 1);
  ::setenv("CV_Q4F_PACKED_SCALES", "host", 1);
  void* h = cv_q4f_open((dir + "/cb.bmodel").c_str(), 0, 248044, 16384);
  CHECK(h && cv_q4f_supports_batch(h), "complete CB inventory advertised");
  if (h) {
    CHECK(cv_q4f_batch_limit(h) == limit, "native batch limit follows inventory");
    int ids[8], out[8]{}, steps[8]{};
    int32_t tok[8] = {9, 10, 11, 12, 13, 14, 15, 16};
    for (int i = 0; i < limit; ++i) {
      ids[i] = cv_q4f_session_create(h);
      CHECK(ids[i] > 0 && cv_q4f_session_select(h, ids[i]) &&
                cv_q4f_append(h, tok + i, 1, nullptr, nullptr, 0, out + i, nullptr),
            "prime CB slots");
    }
    int dup[2] = {ids[0], ids[0]};
    CHECK(!cv_q4f_step_batch(h, 2, dup, tok, out), "reject duplicate slot");
    CHECK(!cv_q4f_step_batch(h, limit+1, ids, tok, out), "reject oversized batch");
    fake_bm::fail_d2d = true;
    CHECK(!cv_q4f_step_batch(h, 2, ids, tok, out), "do not advance after a failed state copy");
    CHECK(cv_q4f_session_select(h, ids[0]) && cv_q4f_length(h) == 1, "failed pack keeps input unconsumed");
    int previous = 0;
    for (int n : {2, 4, 3, 3, 8, 7, 6, 5, 8, 3}) {
      if (n > limit) continue;
      for (int i = 0; i < n; ++i) ++steps[i];
      if (wide && previous && previous != n) {
        fake_bm::fail_d2d = true;
        CHECK(!cv_q4f_step_batch(h, n, ids, tok, out), "failed suffix copy does not commit a new cohort");
        CHECK(cv_q4f_session_select(h, ids[0]) && cv_q4f_length(h) == steps[0],
              "failed suffix copy does not advance the prefix");
      }
      fake_bm::d2d_ops.clear();
      fake_bm::launches.clear();
      CHECK(cv_q4f_step_batch(h, n, ids, tok, out), "change active lanes");
      if (wide) {
        int copies = std::count_if(fake_bm::d2d_ops.begin(), fake_bm::d2d_ops.end(),
                                   [](const auto& op) { return op.size == 1024 * 1024; });
        CHECK(copies == 30 * std::abs(n - previous), "only changed lanes copy recurrent state");
      }
      previous = n;
      const int pairs = wide ? n / 2 : 0;
      CHECK(fake_bm::launches.size() == size_t(12 + 10 * (n - pairs) + (n > 4 ? 10 : 0)),
            "one FA per pair or single, no FA on padding");
      CHECK(std::count_if(fake_bm::launches.begin(), fake_bm::launches.end(),
                          [](const auto& op) { return op.net == "qwen4_pair_fa"; }) == pairs * 10,
            "two independent windows run together only on the new ABI");
      CHECK(!fake_bm::launches.empty() &&
                fake_bm::launches.back().net == "qwen4_cb_lm_head_b" + std::to_string(n == 3 && !wide ? 4 : n),
            "select packed head");
    }
    if (wide) {
      // Swapping only the middle lane restores it and packs its replacement.
      // The surrounding lanes must not be copied, including on a failed retry.
      auto recurrent_copies = [] {
        return std::count_if(fake_bm::d2d_ops.begin(), fake_bm::d2d_ops.end(),
                             [](const auto& op) { return op.size == 1024 * 1024; });
      };
      int other[] = {ids[0], ids[3], ids[2]};
      fake_bm::fail_d2d = true;
      CHECK(!cv_q4f_step_batch(h, 3, other, tok, out), "reject failed middle lane unpack");
      fake_bm::d2d_ops.clear();
      CHECK(cv_q4f_step_batch(h, 3, other, tok, out) && recurrent_copies() == 60,
            "middle lane only: one unpack and one pack");
      ++steps[0]; ++steps[3]; ++steps[2];
      fake_bm::d2d_ops.clear();
      CHECK(cv_q4f_session_destroy(h, ids[3]) && recurrent_copies() == 0, "retire middle slot in place");
      ids[3] = -1;
      CHECK(!cv_q4f_session_destroy(h, other[1]), "retired slot cannot be destroyed twice");
      fake_bm::fail_d2d = true;
      CHECK(!cv_q4f_step_batch(h, 3, ids, tok, out), "failed pack into an empty lane");
      fake_bm::d2d_ops.clear();
      CHECK(cv_q4f_step_batch(h, 3, ids, tok, out) && recurrent_copies() == 30,
            "fill empty lane without reading its stale state");
      ++steps[0]; ++steps[1]; ++steps[2];
      for (int i = 0; i < 2; ++i) {
        std::vector<int32_t> extra(2051 + i - 1 - steps[i], tok[i]);
        CHECK(cv_q4f_session_select(h, ids[i]) &&
                  cv_q4f_append(h, extra.data(), int(extra.size()), nullptr, nullptr, 0, out+i, nullptr),
              "cross the QSA boundary on two lanes only");
        steps[i] += int(extra.size());
      }
      fake_bm::launches.clear();
      CHECK(cv_q4f_step_batch(h, 3, ids, tok, out), "two sparse lanes plus an independent short lane");
      for (int i = 0; i < 3; ++i) ++steps[i];
      int sparse = 0, single = 0;
      for (const auto& op : fake_bm::launches) {
        if (op.net == "qwen4_pair_qsa_fa") ++sparse;
        if (op.net == "qwen4_cb_fa_64") ++single;
      }
      CHECK(sparse == 10 && single == 10, "independent QSA and dense windows in one batch");
      int mixed[] = {ids[0], ids[2], ids[1], ids[4]};
      fake_bm::launches.clear();
      CHECK(cv_q4f_step_batch(h, 4, mixed, tok, out), "interleaved short and sparse windows");
      for (int i : {0, 2, 1, 4}) ++steps[i];
      sparse = 0;
      int dense = 0;
      for (const auto& op : fake_bm::launches) {
        if (op.net == "qwen4_pair_qsa_fa") ++sparse;
        if (op.net == "qwen4_pair_fa") ++dense;
      }
      CHECK(sparse == 10 && dense == 10, "pair compatible nonadjacent lanes without moving state");
    }
    CHECK(cv_q4f_session_destroy(h, ids[2]), "destroy active batch member");
    for (int i = 0; i < limit; ++i) {
      if (i == 2 || ids[i] < 0) continue;
      CHECK(cv_q4f_session_select(h, ids[i]) && cv_q4f_length(h) == 1 + steps[i],
            "padding cannot advance inactive slot");
      CHECK(cv_q4f_append(h, tok + i, 1, nullptr, nullptr, 0, out + i, nullptr), "resume B1");
      CHECK(cv_q4f_session_destroy(h, ids[i]), "release CB session");
    }
    cv_q4f_close(h);
    CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(), "CB buffers freed");
  }
  fake_bm::coeff_infos.clear();
  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_ION_KV");
  ::unsetenv("CV_Q4F_PACKED_SCALES");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_p1_o10_multislot_isolation_and_zero_leak() {
  char tmpl[] = "/tmp/q4f_p1o10_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for P1 O10 multi-slot test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/p1_o10.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  populate_141_p1_shift_nets(nets, 2304, 16384);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);
  ::setenv("CV_Q4F_ION_KV", "1", 1);
  ::setenv("CV_Q4F_PACKED_SCALES", "host", 1);

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
  CHECK(h != nullptr, "P1 O10 open succeeds");
  CHECK(!cv_q4f_supports_batch(h), "141-net P1 never advertises batched decode");
  CHECK(!cv_q4f_step_batch(h, 2, nullptr, nullptr, nullptr), "reject batch on legacy volume");
  if (!h) return;

  const size_t state_b = cv_q4f_session_state_bytes(h);
  const size_t kv_tok_b = cv_q4f_kv_bytes_per_token(h);
  const size_t lin_b = cv_q4f_linear_state_bytes(h);
  CHECK(state_b > 50u * 1024u * 1024u && state_b < 200u * 1024u * 1024u,
        "P1 O10 slot_base_ion_bytes reports realistic ~84 MiB per-slot base ION footprint");
  CHECK(kv_tok_b == 20480u && lin_b > 30u * 1024u * 1024u,
        "P1 O10 kv_bytes_per_token (20 KiB) and linear_state_bytes (>30 MiB) match engine layout");

  const size_t base_allocs = fake_bm::active_allocs.size();
  const size_t base_mmaps = fake_bm::active_mmaps.size();

  // Create 4 independent SessionSlots
  int slots[4] = {-1, -1, -1, -1};
  for (int i = 0; i < 4; ++i) {
    slots[i] = cv_q4f_session_create(h);
    CHECK(slots[i] > 0, "P1 O10 cv_q4f_session_create returns positive slot_id");
  }
  CHECK(fake_bm::active_allocs.size() > base_allocs,
        "P1 O10 creating 4 slots allocates independent per-slot ION buffers");

  // Track unique per-slot rec_buf[0] device address and value markers across interleaved runs
  uint64_t seen_rec0_addr[4] = {0, 0, 0, 0};
  uint32_t observed_marker = 0;
  uint32_t write_marker = 0;
  int cur_slot_idx = -1;

  fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                           bm_tensor_t*, int) {
    if (cur_slot_idx < 0 || !net_name) return;
    if (std::strcmp(net_name, "qwen4_shift_head") == 0 && in_num >= 3) {
      const uint64_t addr = ins[2].device_mem.u.device.device_addr;
      if (seen_rec0_addr[cur_slot_idx] == 0) seen_rec0_addr[cur_slot_idx] = addr;
      auto* p = static_cast<uint32_t*>(fake_bm::host_ptr(addr));
      if (p) {
        observed_marker = p[0];
        if (write_marker != 0) p[0] = write_marker;
      }
    }
  };

  // Seed each slot with distinct prompt lengths & distinct rec_buf[0] markers
  const int init_lens[4] = {8, 24, 4096, 5};
  int next_tok = -1;
  for (int i = 0; i < 4; ++i) {
    CHECK(cv_q4f_session_select(h, slots[i]), "P1 O10 select slot before prefill");
    cur_slot_idx = i;
    write_marker = 0x51070000u | uint32_t(i + 1);
    std::vector<int32_t> prompt(size_t(init_lens[i]), 10 + i);
    CHECK(cv_q4f_append(h, prompt.data(), init_lens[i], nullptr, nullptr, 0, &next_tok, nullptr),
          "P1 O10 slot initial prompt succeeds");
    // Step 1 decode token so shift_head tags rec_buf[0] with slot i's unique marker
    int32_t dt = 200 + i;
    CHECK(cv_q4f_append(h, &dt, 1, nullptr, nullptr, 0, &next_tok, nullptr),
          "P1 O10 slot initial decode tag step succeeds");
    CHECK(cv_q4f_length(h) == init_lens[i] + 1, "P1 O10 slot length matches after seed");
  }

  // Verify all 4 slots have distinct device addresses for rec_buf[0] (zero D2D copy!)
  bool distinct_addrs = true;
  for (int i = 0; i < 4; ++i) {
    for (int j = i + 1; j < 4; ++j) {
      if (seen_rec0_addr[i] == 0 || seen_rec0_addr[i] == seen_rec0_addr[j]) distinct_addrs = false;
    }
  }
  CHECK(distinct_addrs, "P1 O10 all 4 slots own distinct rec_buf[0] ION device addresses");

  // Interleave 3 rounds across all 4 slots (including QSA slot 2!) verifying 0 D2D switch copies & 0 state bleed
  bool zero_bleed = true;
  const size_t d2d_before_switch = fake_bm::d2d_ops.size();
  for (int round = 0; round < 3; ++round) {
    for (int i = 0; i < 4; ++i) {
      const size_t d2d_pre = fake_bm::d2d_ops.size();
      CHECK(cv_q4f_session_select(h, slots[i]), "P1 O10 select slot succeeds");
      CHECK(fake_bm::d2d_ops.size() == d2d_pre, "P1 O10 session_select issues 0 D2D copies (pure pointer swap)");
      CHECK(cv_q4f_length(h) == init_lens[i] + 1 + round,
            "P1 O10 slot length preserved across interleaved switches");
      cur_slot_idx = i;
      write_marker = 0;  // read-only verify!
      observed_marker = 0;
      int32_t dt = 300 + round * 10 + i;
      CHECK(cv_q4f_append(h, &dt, 1, nullptr, nullptr, 0, &next_tok, nullptr),
            "P1 O10 interleaved decode step succeeds (incl QSA slot 2)");
      if (observed_marker != (0x51070000u | uint32_t(i + 1))) zero_bleed = false;
    }
  }
  (void)d2d_before_switch;
  CHECK(zero_bleed, "P1 O10 zero cross-slot state bleed across 3 interleaved rounds (short + QSA slots)");

  // Destroy currently-active slot first, then remaining 3 slots -> must return to exact Slot 0 baseline!
  fake_bm::on_launch = nullptr;
  CHECK(cv_q4f_session_destroy(h, slots[3]), "P1 O10 destroy currently active slot succeeds (auto-switches to slot 0)");
  CHECK(cv_q4f_session_destroy(h, slots[2]), "P1 O10 destroy QSA slot (with ION KV archive) frees all buffers");
  CHECK(cv_q4f_session_destroy(h, slots[1]), "P1 O10 destroy slot 1 succeeds");
  CHECK(cv_q4f_session_destroy(h, slots[0]), "P1 O10 destroy slot 0 succeeds");
  CHECK(!cv_q4f_session_destroy(h, 0), "P1 O10 permanent default slot 0 cannot be destroyed");
  CHECK(fake_bm::active_allocs.size() == base_allocs && fake_bm::active_mmaps.size() == base_mmaps,
        "P1 O10 destroying all 4 slots restores exact Slot-0 ION alloc/mmap count (0 leak)");
  CHECK(fake_bm::free_while_mapped_errors == 0, "P1 O10 0 free-while-mapped errors during slot destroy");

  cv_q4f_close(h);
  fake_bm::coeff_infos.clear();
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty() && fake_bm::free_while_mapped_errors == 0,
        "P1 O10 close cleans every ION buffer");

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_ION_KV");
  ::unsetenv("CV_Q4F_PACKED_SCALES");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_p1_blocker1_dirty_ion_kv_zero_init() {
  char tmpl[] = "/tmp/q4f_p1b1_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for P1 Blocker1 dirty-ION KV test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/p1_b1.bmodel";

  fake_bm::reset();
  // Simulate CV84X6 recycled ION containing BF16 NaN (0x7FC0) + async D2D/memset visibility!
  fake_bm::poison_alloc_u16 = 0x7FC0u;
  fake_bm::defer_device_writes = true;
  FakeNetHolder nets;
  populate_141_p1_shift_nets(nets, 2304, 16384);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);
  ::setenv("CV_Q4F_ION_KV", "1", 1);
  ::setenv("CV_Q4F_PACKED_SCALES", "host", 1);

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
  CHECK(h != nullptr, "Blocker1 dirty-ION open succeeds");
  if (!h) return;

  int nan_rows_seen = 0;
  int kvg_checks = 0;
  unsigned long long last_hk0_addr = 0;
  unsigned long long last_hv0_addr = 0;
  fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                           bm_tensor_t* outs, int out_num) {
    if (!net_name) return;
    const std::string s(net_name);
    if (s == "qwen4_shift_head" || s.rfind("qwen4_shift_stage_", 0) == 0) {
      // Simulate TPU writing finite non-zero BF16 (0x3F80 = 1.0f) to current K/V row output
      // via fake_bm::device_write so it retires in order after fake_bm's default token marker.
      if (out_num >= 5) {
        std::vector<unsigned char> finite_row(1024);
        for (size_t i = 0; i < 1024; i += 2) {
          finite_row[i] = 0x80u;
          finite_row[i + 1] = 0x3Fu;
        }
        fake_bm::device_write(outs[3].device_mem.u.device.device_addr, finite_row.data(), 1024);
        fake_bm::device_write(outs[4].device_mem.u.device.device_addr, finite_row.data(), 1024);
      }
    } else if (s.rfind("qwen4_pf_L", 0) == 0 && s.size() > 4 &&
               s.compare(s.size() - 4, 4, "_pre") == 0 && out_num == 6) {
      // Simulate batched attention prefill (qwen4_pf_L{3,7,...,39}_pre) writing finite BF16 (0x3F80) to K/V outputs
      const size_t kb = outs[1].device_mem.size;
      std::vector<unsigned char> finite_kv(kb);
      for (size_t i = 0; i + 1 < kb; i += 2) {
        finite_kv[i] = 0x80u;
        finite_kv[i + 1] = 0x3Fu;
      }
      fake_bm::device_write(outs[1].device_mem.u.device.device_addr, finite_kv.data(), kb);
      fake_bm::device_write(outs[2].device_mem.u.device.device_addr, finite_kv.data(), kb);
    } else if (s == "qwen4_qsa_score" && out_num >= 1) {
      const int g_pad = outs[0].shape.dims[0];
      auto* sp = static_cast<float*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
      if (sp) {
        for (int g = 0; g < g_pad; ++g) sp[g] = 0.01f * float((g % 31) + 1);
      }
    } else if (s == "qwen4_qsa_kv_gather" && in_num >= 3) {
      const int N = ins[2].shape.dims[0];
      const unsigned long long hk_base = ins[0].device_mem.u.device.device_addr;
      const unsigned long long hv_base = ins[1].device_mem.u.device.device_addr;
      if (last_hk0_addr == 0) {
        last_hk0_addr = hk_base;
        last_hv0_addr = hv_base;
      }
      const auto* idx = static_cast<const int32_t*>(fake_bm::host_ptr(ins[2].device_mem.u.device.device_addr));
      if (idx) {
        std::vector<unsigned char> blk(4096);
        // Check last group (which holds partial tail rows during N=513 decode!) plus sample head groups
        const int check_slots[3] = {0, N / 2, N - 1};
        for (int cs : check_slots) {
          const int g = idx[cs];
          for (unsigned long long base : {hk_base, hv_base}) {
            fake_bm::committed_read(base + size_t(g) * 4096u, blk.data(), 4096u);
            for (size_t b = 0; b + 1 < 4096u; b += 2) {
              const uint16_t v = uint16_t(blk[b]) | (uint16_t(blk[b + 1]) << 8);
              if ((v & 0x7FFFu) > 0x7F80u) {
                ++nan_rows_seen;
                break;
              }
            }
          }
        }
        ++kvg_checks;
      }
    }
  };

  // 1) Prefill 4096 -> Decode 4 steps covering all 4 pos%4 phases (0, 1, 2, 3)
  std::vector<int32_t> p4096(4096, 17);
  int next_tok = -1;
  CHECK(cv_q4f_append(h, p4096.data(), 4096, nullptr, nullptr, 0, &next_tok, nullptr) &&
            cv_q4f_length(h) == 4096,
        "Blocker1 dirty-ION 4096 prefill succeeds");
  for (int step = 0; step < 4; ++step) {
    int32_t dt = 50 + step;
    CHECK(cv_q4f_append(h, &dt, 1, nullptr, nullptr, 0, &next_tok, nullptr),
          "Blocker1 dirty-ION QSA decode succeeds across all pos%4 phases");
  }
  CHECK(kvg_checks > 0 && nan_rows_seen == 0,
        "Blocker1 0 BF16 NaN tail rows observed in qsa_kv_gather under 0x7FC0 poisoned ION");
  CHECK(fake_bm::stale_device_reads == 0,
        "Blocker1 0 stale async device reads (zero_ion_kv_range properly synced before gather)");

  // 2) Snapshot at 4097 (pos%4 == 1), advance to 4105 (dirtying rows 4097..4104), restore to 4097 -> tail [4097..4105) MUST be zeroed!
  CHECK(cv_q4f_reset(h), "Blocker1 reset zeroes previously dirty ION KV archive");
  CHECK(last_hk0_addr != 0 && fake_bm::bytes_are(last_hk0_addr, 4100u * 1024u, 0) &&
            fake_bm::bytes_are(last_hv0_addr, 4100u * 1024u, 0),
        "Blocker1 reset leaves [0..4100) of ion_hk_arch/ion_hv_arch strictly zeroed");

  CHECK(cv_q4f_append(h, p4096.data(), 4096, nullptr, nullptr, 0, &next_tok, nullptr),
        "Blocker1 re-prefill 4096 after reset succeeds");
  int32_t dt1 = 61;
  CHECK(cv_q4f_append(h, &dt1, 1, nullptr, nullptr, 0, &next_tok, nullptr) && cv_q4f_length(h) == 4097,
        "Blocker1 decode to 4097 before snapshot");
  const size_t snap_sz = cv_q4f_snapshot_size(h);
  std::vector<uint8_t> snap4097(snap_sz);
  size_t out_sz = 0;
  CHECK(cv_q4f_snapshot_save(h, snap4097.data(), snap4097.size(), &out_sz) && out_sz == snap_sz,
        "Blocker1 snapshot_save at 4097 succeeds");
  // Advance 8 more steps so rows [4097..4105) hold non-zero 0x3F80 data in ION
  for (int i = 0; i < 8; ++i) {
    int32_t dt = 70 + i;
    CHECK(cv_q4f_append(h, &dt, 1, nullptr, nullptr, 0, &next_tok, nullptr),
          "Blocker1 advance past 4097 succeeds");
  }
  CHECK(cv_q4f_snapshot_restore(h, snap4097.data(), snap4097.size()) && cv_q4f_length(h) == 4097,
        "Blocker1 snapshot_restore back to shorter 4097 succeeds");
  CHECK(fake_bm::bytes_are(last_hk0_addr + 4097u * 1024u, 8u * 1024u, 0) &&
            fake_bm::bytes_are(last_hv0_addr + 4097u * 1024u, 8u * 1024u, 0),
        "Blocker1 snapshot_restore zeroes stale tail rows [4097..4105) in reused ION KV archive");
  int32_t dt2 = 88;
  CHECK(cv_q4f_append(h, &dt2, 1, nullptr, nullptr, 0, &next_tok, nullptr) && cv_q4f_length(h) == 4098,
        "Blocker1 decode after shorter snapshot_restore succeeds cleanly");
  CHECK(nan_rows_seen == 0 && fake_bm::stale_device_reads == 0,
        "Blocker1 0 NaN and 0 stale reads across reset + shorter snapshot_restore");

  fake_bm::on_launch = nullptr;
  cv_q4f_close(h);
  fake_bm::coeff_infos.clear();
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(),
        "Blocker1 close cleans all ION buffers");
  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_ION_KV");
  ::unsetenv("CV_Q4F_PACKED_SCALES");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_p1_blocker2_fast_topk_nan_safe() {
  char tmpl[] = "/tmp/q4f_p1b2_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for P1 Blocker2 NaN-safe top-K test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/p1_b2.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  populate_141_p1_shift_nets(nets, 2304, 16384);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);
  ::setenv("CV_Q4F_ION_KV", "1", 1);
  ::setenv("CV_Q4F_PACKED_SCALES", "host", 1);

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
  CHECK(h != nullptr, "Blocker2 open succeeds");
  if (!h) return;

  int mode = 0;  // 0=normal, 1=all +qNaN, 2=513 +qNaN + finite, 3=mixed +qNaN/-qNaN/+Inf/-Inf/-0.0f/finite
  bool indices_valid = true;
  bool inf_selected_in_mode3 = false;
  int kvg_seen = 0;

  fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                           bm_tensor_t* outs, int out_num) {
    if (!net_name) return;
    const std::string s(net_name);
    if (s == "qwen4_qsa_score" && out_num >= 1) {
      const int g_pad = outs[0].shape.dims[0];
      auto* sp = static_cast<float*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
      if (!sp) return;
      const uint32_t pos_qnan_bits = 0x7FC00000u;
      const uint32_t neg_qnan_bits = 0xFFC00000u;
      float pos_qnan = 0.0f, neg_qnan = 0.0f;
      std::memcpy(&pos_qnan, &pos_qnan_bits, 4);
      std::memcpy(&neg_qnan, &neg_qnan_bits, 4);
      if (mode == 0) {
        for (int g = 0; g < g_pad; ++g) sp[g] = 0.01f * float(g % 17);
      } else if (mode == 1) {
        for (int g = 0; g < g_pad; ++g) sp[g] = pos_qnan;
      } else if (mode == 2) {
        for (int g = 0; g < g_pad; ++g) sp[g] = (g < 520) ? pos_qnan : (0.5f + 0.001f * float(g));
      } else if (mode == 3) {
        for (int g = 0; g < g_pad; ++g) {
          if (g == 77) sp[g] = std::numeric_limits<float>::infinity();
          else if (g == 88) sp[g] = -std::numeric_limits<float>::infinity();
          else if (g % 3 == 0) sp[g] = pos_qnan;
          else if (g % 5 == 0) sp[g] = neg_qnan;
          else if (g % 7 == 0) sp[g] = -0.0f;
          else sp[g] = 1.0e-6f * float(g);
        }
      }
    } else if (s == "qwen4_qsa_kv_gather" && in_num >= 3 && mode > 0) {
      const int N = ins[2].shape.dims[0];
      const auto* idx = static_cast<const int32_t*>(fake_bm::host_ptr(ins[2].device_mem.u.device.device_addr));
      if (idx && N == 513) {
        ++kvg_seen;
        for (int k = 0; k < 512; ++k) {
          if (idx[k] < 0 || idx[k] >= 2048) indices_valid = false;
          if (k > 0 && idx[k] <= idx[k - 1]) indices_valid = false;
          if (mode == 3 && idx[k] == 77) inf_selected_in_mode3 = true;
        }
      }
    }
  };

  std::vector<int32_t> p4096(4096, 13);
  int next_tok = -1;
  CHECK(cv_q4f_append(h, p4096.data(), 4096, nullptr, nullptr, 0, &next_tok, nullptr),
        "Blocker2 4096 prefill succeeds");
  for (int m = 1; m <= 3; ++m) {
    mode = m;
    int32_t dt = 90 + m;
    CHECK(cv_q4f_append(h, &dt, 1, nullptr, nullptr, 0, &next_tok, nullptr),
          "Blocker2 adversarial NaN/Inf fast_top_k_sorted decode succeeds without heap corruption");
  }
  CHECK(kvg_seen == 30 && indices_valid && inf_selected_in_mode3,
        "Blocker2 all 30 NaN/Inf top-512 outputs strictly ascending, in-bounds, and rank +Inf ahead of NaN");

  fake_bm::on_launch = nullptr;
  cv_q4f_close(h);
  fake_bm::coeff_infos.clear();
  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_ION_KV");
  ::unsetenv("CV_Q4F_PACKED_SCALES");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_engine_p1_blocker3_asym_qsa_score_and_nonfatal_recovery() {
  char tmpl[] = "/tmp/q4f_p1b3_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for P1 Blocker3 asymmetric qsa_score & recovery test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/p1_b3.bmodel";

  fake_bm::reset();
  FakeNetHolder nets;
  // Asymmetric qsa_score stages: mq={4,16,64} only has {1024, 4096, 32768}, while mq={1,256} has {1024..32768}
  populate_141_p1_shift_nets(nets, 2304, 32768);
  ::setenv("CV_Q4F_PLE_MEM", "host", 1);
  ::setenv("CV_Q4F_ION_KV", "1", 1);
  ::setenv("CV_Q4F_PACKED_SCALES", "host", 1);

  void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 32768);
  CHECK(h != nullptr, "Blocker3 open succeeds");
  if (!h) return;

  // 1) Exact MYS-3441 crash lengths where tail slice picks mq in {4,16,64} with g_pad > ion_kv_groups_cap:
  //    4107 (g=1026), 4360 (g_hist=1088 -> g_pad=4096 > 2048), 16650 (g_hist=4160 -> g_pad=32768 > 8192)
  const int crash_lens[3] = {4107, 4360, 16650};
  int next_tok = -1;
  for (int pt : crash_lens) {
    CHECK(cv_q4f_reset(h), "Blocker3 reset before asymmetric-length prefill");
    fake_bm::launches.clear();
    std::vector<int32_t> prompt(size_t(pt), 21);
    CHECK(cv_q4f_append(h, prompt.data(), pt, nullptr, nullptr, 0, &next_tok, nullptr) &&
              cv_q4f_length(h) == pt,
          "Blocker3 asymmetric g_pad prompt succeeds on ION_KV=1 without line-6830 failure");
    int kvg_cnt = 0;
    for (const auto& l : fake_bm::launches) {
      if (l.net == "qwen4_qsa_kv_gather") ++kvg_cnt;
    }
    CHECK(kvg_cnt > 0, "Blocker3 asymmetric g_pad prompt stays on ION_KV fast path (uses qsa_kv_gather)");
    for (int step = 0; step < 3; ++step) {
      int32_t dt = 100 + step;
      CHECK(cv_q4f_append(h, &dt, 1, nullptr, nullptr, 0, &next_tok, nullptr),
            "Blocker3 post-prefill QSA decode succeeds");
    }
  }

  // 2) Non-hardware software/validation error MUST NOT brick engine-wide `failed` flag!
  CHECK(cv_q4f_reset(h), "Blocker3 reset before non-fatal error isolation test");
  const int slot_a = cv_q4f_session_create(h);
  CHECK(slot_a > 0 && cv_q4f_session_select(h, slot_a), "Blocker3 create & select slot_a");
  int32_t bad_tok = -7;
  CHECK(!cv_q4f_append(h, &bad_tok, 1, nullptr, nullptr, 0, &next_tok, nullptr),
        "Blocker3 invalid token returns false");
  // Missing image_embeds on a patch >= 0 token also returns false without bricking engine
  std::vector<int32_t> img_toks(2060, 15);
  std::vector<int32_t> bad_patches(2060, -1);
  bad_patches[2050] = 0;
  CHECK(!cv_q4f_append(h, img_toks.data(), 2060, bad_patches.data(), nullptr, 0, &next_tok, nullptr),
        "Blocker3 missing image_embeds returns false");
  // Engine MUST still allow create_session, select_session, reset, and valid append!
  const int slot_b = cv_q4f_session_create(h);
  CHECK(slot_b > 0 && cv_q4f_session_select(h, slot_b),
        "Blocker3 non-hardware append failure does NOT brick create_session / select_session");
  int32_t good_tok = 42;
  CHECK(cv_q4f_append(h, &good_tok, 1, nullptr, nullptr, 0, &next_tok, nullptr) && cv_q4f_length(h) == 1,
        "Blocker3 valid append on sibling slot succeeds after non-hardware error");
  CHECK(cv_q4f_session_select(h, slot_a) && cv_q4f_reset(h) &&
            cv_q4f_append(h, &good_tok, 1, nullptr, nullptr, 0, &next_tok, nullptr),
        "Blocker3 reset + valid append on errored slot recovers cleanly");
  CHECK(cv_q4f_session_destroy(h, slot_b) && cv_q4f_session_destroy(h, slot_a),
        "Blocker3 destroy both test slots succeeds");

  // 3) Genuine hardware fault (bmrt_launch_tensor_ex failure) DOES still latch engine-wide `failed`
  fake_bm::fail_launch = true;
  CHECK(!cv_q4f_append(h, &good_tok, 1, nullptr, nullptr, 0, &next_tok, nullptr),
        "Blocker3 hardware launch failure returns false");
  CHECK(cv_q4f_session_create(h) == -1 && !cv_q4f_reset(h),
        "Blocker3 genuine hardware launch fault latches engine-wide failed state");

  cv_q4f_close(h);
  fake_bm::coeff_infos.clear();
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(),
        "Blocker3 close cleans all ION buffers");
  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_ION_KV");
  ::unsetenv("CV_Q4F_PACKED_SCALES");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

void test_direct_moe_schedule() {
  using namespace cv84x6::q4expert;
  constexpr uint64_t m = 1u << 20;
  CHECK(valid_offsets(267*m, 5*m, 9*m, 396*m, 138*m, m), "Direct views allow a bank base offset");
  CHECK(!valid_offsets(267*m, 5*m, 9*m, 396*m+1, 138*m, m), "Reject shifted scale views");
  CHECK(!valid_offsets(266*m-1, 4*m-1, 8*m-1, 395*m-1, 137*m-1, UINT64_MAX),
        "Reject wrapped coefficient address");
  Stages sizes;
  sizes[1] = {4, 16, 512, 1024};
  sizes[2] = {16, 512};
  sizes[4] = sizes[8] = sizes[12] = {16, 128};
  struct Slice { int valid_rows; };
  std::vector<Slice> rows(13, {11});
  auto cuts = plan(rows, sizes, 8192);
  CHECK(cuts.size() == 14 && cuts[0].width == 12 && cuts[12].width == 1,
        "Static expert plan fits 12 views and one tail");
  cuts = plan(rows, sizes, 128);
  CHECK(!cuts.empty() && cuts[0].width == 8, "Plan respects bank capacity");
  rows = {{512}, {4}};
  cuts = plan(rows, sizes, 8192);
  CHECK(!cuts.empty() && cuts[0].width == 1 && cuts[1].width == 1, "Avoid expensive expert padding");
  cuts = plan(rows, sizes, 8192, 1024);
  CHECK(!cuts.empty() && cuts[0].width == 2 && cuts[0].stage == 1, "Launch penalty favors one dispatch");
  CHECK(plan(rows, sizes, 256).empty(), "Reject unrepresentable bank");
  rows = {{3}, {0}};
  CHECK(plan(rows, sizes, 8192).empty(), "Reject an empty slice without reordering neighbors");
}

void test_engine_tier12_qsa_bf16_q1_stage_and_multithread_topk() {
  char tmpl[] = "/tmp/q4f_t12_XXXXXX";
  char* tdir = ::mkdtemp(tmpl);
  CHECK(tdir != nullptr, "mkdtemp for Tier1+2 QSA test");
  if (!tdir) return;
  std::string dir(tdir);
  write_synthetic_ext_weights(dir);
  std::string bmodel_path = dir + "/tier2_qsa141.bmodel";

  auto run_with_threads = [&](int topk_threads, bool allow_q1,
                              std::vector<int32_t>* out_step0_idx,
                              int* out_q1_launches, int* out_n4_launches,
                              int* out_gpad_step3, bool fused = false, bool windows = false) {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_141_p1_shift_nets(nets, 2304, 16384, /*tier2_qsa=*/true, fused, windows);
    ::setenv("CV_Q4F_PLE_MEM", "host", 1);
    ::setenv("CV_Q4F_ION_KV", "1", 1);
    ::setenv("CV_Q4F_PACKED_SCALES", "host", 1);
    std::string nt_str = std::to_string(topk_threads);
    ::setenv("CV_Q4F_TOPK_THREADS", nt_str.c_str(), 1);
    ::setenv("CV_Q4F_QSA_GROUP_Q1", allow_q1 ? "1" : "0", 1);

    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
    CHECK(h != nullptr, "Tier-2 141-net open succeeds");
    if (!h) return;

    auto f32_to_bf16_bits = [](float f) -> uint16_t {
      uint32_t u = 0;
      std::memcpy(&u, &f, 4);
      uint32_t rounding = ((u >> 16) & 1u) + 0x7FFFu;
      return static_cast<uint16_t>((u + rounding) >> 16);
    };

    int captured_step = -1;
    bool captured_idx = false;
    fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                             bm_tensor_t* outs, int out_num) {
      if (!net_name) return;
      const std::string s(net_name);
      if ((s == "qwen4_qsa_score" || s.rfind("qwen4_qsa_query_", 0) == 0) && out_num >= 1) {
        const int g_pad = outs[0].shape.dims[0];
        auto* sp = static_cast<uint16_t*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
        if (sp) {
          // Include ties (every 8th group equal), negatives, and NaN at groups 0, 17, 511
          for (int g = 0; g < g_pad; ++g) {
            if (g == 0 || g == 17 || g == 511) {
              sp[g] = 0x7FC0u;  // BF16 quiet NaN
            } else {
              float sc = float(((g / 8) * 37) % 101) - 10.0f;
              sp[g] = f32_to_bf16_bits(sc);
            }
          }
        }
      } else if ((s == "qwen4_qsa_kv_gather" || s.rfind("qwen4_qsa_shift_", 0) == 0) &&
                 in_num >= 3 && captured_step == 0 && !captured_idx) {
        const auto& index = ins[in_num - 1];
        const int N = index.shape.dims[0];
        const auto* idx = static_cast<const int32_t*>(fake_bm::host_ptr(index.device_mem.u.device.device_addr));
        if (idx && N == 513 && out_step0_idx) {
          out_step0_idx->assign(idx, idx + 512);
          captured_idx = true;
        }
      }
    };

    std::vector<int32_t> p4096(4096, 13);
    int next_tok = -1;
    CHECK(cv_q4f_append(h, p4096.data(), 4096, nullptr, nullptr, 0, &next_tok, nullptr),
          "Tier-2 4096 prefill succeeds");

    int q1_cnt = 0, n4_cnt = 0, gpad_s3 = -1;
    for (int st = 0; st < 4; ++st) {
      captured_step = st;
      fake_bm::launches.clear();
      fake_bm::syncs = 0;
      int32_t tk = 60 + st;
      CHECK(cv_q4f_append(h, &tk, 1, nullptr, nullptr, 0, &next_tok, nullptr),
            "Tier-2 QSA decode step succeeds");
      CHECK(fake_bm::syncs == 11, "Tier-2 QSA decode completes in exactly 11 syncs");
      int step_q1 = 0, step_n4 = 0, step_fused = 0, step_score = 0;
      int standalone = 0, gathered = 0;
      for (const auto& l : fake_bm::launches) {
        if (l.net.rfind("qsa_group_", 0) == 0 && !l.in_dims.empty()) {
          if (l.in_dims[0][0] == 1) ++step_q1;
          else if (l.in_dims[0][0] == 4) ++step_n4;
        } else if (l.net.rfind("qwen4_qsa_shift_", 0) == 0) {
          ++gathered;
          CHECK(l.in_dims.back()[0] == 513 && l.in_dims[3][1] == 2048,
                "Fused QSA reads group indices and original BF16 archive");
        } else if (l.net == "qwen4_qsa_kv_gather") {
          ++standalone;
        } else if (l.net.rfind("qwen4_qsa_query_", 0) == 0) {
          ++step_fused;
          CHECK(l.in_dims.size() == 4 && l.in_dims[3][0] == 1024, "Tier-2 fused Q1 reads completed keys");
        } else if (l.net == "qwen4_qsa_score" && l.in_dims.size() >= 2) {
          if (st == 3) gpad_s3 = l.in_dims[1][0];
          ++step_score;
        }
      }
      CHECK(gathered == (windows ? 10 : 0) && standalone == (windows ? 0 : 10),
            "Sparse decode issues one gather per stage");
      const bool joined = fused && allow_q1 && st < 3;
      CHECK(step_fused == (joined ? 10 : 0) && step_score == (joined ? 0 : 10),
            "Q1 scores once per layer, last token always stores the new archive key first");
      if (joined) {
        CHECK(step_q1 == 0 && step_n4 == 0, "Fused queries need no separate projection");
      } else if (allow_q1 && st < 3) {
        CHECK(step_q1 == 10 && step_n4 == 0, "Tier-2 grp_row in {0,1,2} dispatches 10x qsa_group Stage 2 (N=1)");
      } else {
        CHECK(step_q1 == 0 && step_n4 == 10, "Tier-2 grp_row==3 (or Q1=0) dispatches 10x qsa_group Stage 0 (N=4)");
      }
      q1_cnt += step_q1;
      n4_cnt += step_n4;
    }
    if (out_q1_launches) *out_q1_launches = q1_cnt;
    if (out_n4_launches) *out_n4_launches = n4_cnt;
    if (out_gpad_step3) *out_gpad_step3 = gpad_s3;

    fake_bm::on_launch = nullptr;
    cv_q4f_close(h);
    fake_bm::coeff_infos.clear();
    CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(),
          "Tier-2 close cleans all ION buffers");
  };

  std::vector<int32_t> idx_t1, idx_t2, idx_t4, idx_noq1;
  int q1_1 = 0, n4_1 = 0, gpad3 = 0;
  run_with_threads(1, true, &idx_t1, &q1_1, &n4_1, &gpad3);
  run_with_threads(2, true, &idx_t2, nullptr, nullptr, nullptr);
  run_with_threads(4, true, &idx_t4, nullptr, nullptr, nullptr);
  std::vector<int32_t> idx_fused;
  run_with_threads(1, true, &idx_fused, nullptr, nullptr, nullptr, true);
  CHECK(idx_fused == idx_t1, "Tier-2 fused Q1 keeps group indices including ties and NaNs");
  std::vector<int32_t> idx_window;
  run_with_threads(1, true, &idx_window, nullptr, nullptr, nullptr, true, true);
  CHECK(idx_window == idx_t1, "Fused window receives exactly the standalone gather indices");
  int q1_off = 0, n4_off = 0;
  run_with_threads(1, false, &idx_noq1, &q1_off, &n4_off, nullptr);

  CHECK(q1_1 == 30 && n4_1 == 10, "Tier-2 4-step cycle runs 30x N=1 + 10x N=4");
  CHECK(q1_off == 0 && n4_off == 40, "CV_Q4F_QSA_GROUP_Q1=0 disables Stage 2 cleanly");
  CHECK(gpad3 == 1536, "Tier-2 anti-jump qsa_score picks G_pad=1536 (not 2048) at complete=1025");
  CHECK(idx_t1.size() == 512 && idx_t1 == idx_t2 && idx_t1 == idx_t4,
        "BF16 fast_top_k_sorted produces bit-exact Top-512 across 1T/2T/4T with ties and NaNs");
  bool has_nan_grp = false;
  for (int32_t g : idx_t1) {
    if (g == 0 || g == 17 || g == 511) has_nan_grp = true;
  }
  CHECK(!has_nan_grp, "BF16 fast_top_k_sorted orders NaN below all finite scores (0 NaN groups selected)");

  // 32 GB Host-RAM fallback (CV_Q4F_ION_KV=0) on Tier-2 BF16 qwen4_qsa_score:
  // Verify prefill passes BF16 output size (g_pad * 2, not * 4) and selects exact BF16 top-512 groups.
  {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_141_p1_shift_nets(nets, 2304, 16384, /*tier2_qsa=*/true);
    ::setenv("CV_Q4F_PLE_MEM", "host", 1);
    ::setenv("CV_Q4F_ION_KV", "0", 1);
    ::setenv("CV_Q4F_PACKED_SCALES", "host", 1);
    void* h = cv_q4f_open(bmodel_path.c_str(), 0, 248044, 16384);
    CHECK(h != nullptr, "Tier-2 Host-RAM fallback (CV_Q4F_ION_KV=0) open succeeds");
    if (h) {
      auto f32_to_bf16_bits = [](float f) -> uint16_t {
        uint32_t u = 0;
        std::memcpy(&u, &f, 4);
        uint32_t rounding = ((u >> 16) & 1u) + 0x7FFFu;
        return static_cast<uint16_t>((u + rounding) >> 16);
      };
      int host_sc_launches = 0;
      bool host_sc_size_ok = true;
      bool host_needle_gathered = false;
      const uint16_t kNeedleMarker = 0x5A3Cu;
      const int kNeedleGroup = 700;  // Row 2800 (chunk 2 row 752); in history for g_hist >= 768!
      int pre_l3_calls = 0;
      fake_bm::on_launch = [&](const char* net_name, const bm_tensor_t* ins, int in_num,
                               bm_tensor_t* outs, int out_num) {
        if (!net_name) return;
        const std::string s(net_name);
        if (s == "qwen4_pf_L3_pre" && out_num >= 2) {
          const int L = (outs[1].shape.num_dims >= 2 && outs[1].shape.dims[0] == 1)
                            ? outs[1].shape.dims[1]
                            : outs[1].shape.dims[0];
          auto* kp = static_cast<uint16_t*>(fake_bm::host_ptr(outs[1].device_mem.u.device.device_addr));
          if (kp) {
            for (int r = 0; r < L; ++r) kp[size_t(r) * 512u] = 0x1111u;
            if (pre_l3_calls == 1 && L == 2048) {
              // Chunk 2 covers global rows [2048..4096); group 700 is at chunk-local row 752..755
              const int local_r = kNeedleGroup * 4 - 2048;
              kp[size_t(local_r) * 512u] = kNeedleMarker;
            }
          }
          ++pre_l3_calls;
        } else if (s == "qwen4_qsa_score" && out_num >= 1) {
          ++host_sc_launches;
          const int g_pad = outs[0].shape.dims[0];
          if (outs[0].device_mem.size != static_cast<unsigned int>(g_pad * 2)) {
            host_sc_size_ok = false;
          }
          auto* sp = static_cast<uint16_t*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
          if (sp) {
            for (int g = 0; g < g_pad; ++g) {
              // Give group 700 and [0..510] high BF16 score so group 700 is strictly selected in top-512!
              float sc = (g == kNeedleGroup) ? 500.0f : ((g < 511) ? 10.0f : 0.1f);
              sp[g] = f32_to_bf16_bits(sc);
            }
          }
        } else if (s == "qwen4_pf_fa" && in_num >= 2) {
          const int mk = (ins[1].shape.num_dims >= 2 && ins[1].shape.dims[0] == 1)
                             ? ins[1].shape.dims[1]
                             : ins[1].shape.dims[0];
          const auto* kp = static_cast<const uint16_t*>(fake_bm::host_ptr(ins[1].device_mem.u.device.device_addr));
          if (kp && mk >= 2048) {
            for (int r = 0; r < 2048; ++r) {
              if (kp[size_t(r) * 512u] == kNeedleMarker) host_needle_gathered = true;
            }
          }
        }
      };
      std::vector<int32_t> p4096(4096, 17);
      int next_tok = -1;
      CHECK(cv_q4f_append(h, p4096.data(), 4096, nullptr, nullptr, 0, &next_tok, nullptr) &&
                cv_q4f_length(h) == 4096,
            "Tier-2 Host-RAM fallback 4096 prefill succeeds");
      int32_t dt = 88;
      CHECK(cv_q4f_append(h, &dt, 1, nullptr, nullptr, 0, &next_tok, nullptr) &&
                cv_q4f_length(h) == 4097,
            "Tier-2 Host-RAM fallback QSA decode succeeds");
      CHECK(host_sc_launches > 0 && host_sc_size_ok && host_needle_gathered,
            "Tier-2 Host-RAM fallback uses BF16 qsa_score output size (g_pad*2) and gathers exact BF16 top-512 needle group");
      fake_bm::on_launch = nullptr;
      cv_q4f_close(h);
      fake_bm::coeff_infos.clear();
      CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(),
            "Tier-2 Host-RAM fallback close cleans all ION buffers");
    }
  }

  ::unsetenv("CV_Q4F_PLE_MEM");
  ::unsetenv("CV_Q4F_ION_KV");
  ::unsetenv("CV_Q4F_PACKED_SCALES");
  ::unsetenv("CV_Q4F_TOPK_THREADS");
  ::unsetenv("CV_Q4F_QSA_GROUP_Q1");
  ::unlink((dir + "/ple_w4.bin").c_str());
  ::unlink((dir + "/embed_w8.bin").c_str());
  ::rmdir(dir.c_str());
}

}  // namespace

int main() {
  test_direct_moe_schedule();
  test_fp16_and_bf16();
  test_ple_hash_and_w4_unpack();
  test_ple_header_rejects_int3();
  test_bigram_priority_row_cache_and_snapshot();
  test_trans_table_and_session_tracker();
  test_embed_w8_unpack();
  test_mrope_1d_and_3d();
  test_engine_51_net_host_ion_alignment_and_cleanup();
  test_engine_emmc_async_io_uring_warmup_and_spec();
  test_engine_batched_prefill_gate1_and_gate2();
  test_engine_decoupled_prefill_and_cap16_moe();
  test_engine_expert_mlp_prefill_and_zero_tail_qsa();
  test_engine_pad_single_causal_guardrails_and_1024();
  test_engine_pad_single_cross_2k_and_qsa_continuation();
  test_engine_pad_single_legacy_bmodel_without_1024();
  test_engine_o1_moe_token_major_l1_and_async_worker();
  test_engine_o2_qsa_decode_chunked_cpu_select_and_incr_gather();
  test_engine_o3_qsa_prefill_overlap_and_pos2048_boundary();
  test_engine_o4_snapshot_slimming_cached_rec_and_precompress();
  test_engine_o5_emmc_l0_overlap_cross4k_and_qsa_spec();
  test_engine_p1_o6_o9_shift_short_and_ion_qsa_decode();
  test_engine_p1_o7_packed_scales_4x_moe_and_row_gather();
  test_engine_p1_o6_ion_qsa_prefill_gdn1024_and_snapshot();
  test_q4_cb_switch(false);
  test_q4_cb_switch(true);
  test_engine_p1_o10_multislot_isolation_and_zero_leak();
  test_engine_p1_blocker1_dirty_ion_kv_zero_init();
  test_engine_p1_blocker2_fast_topk_nan_safe();
  test_engine_p1_blocker3_asym_qsa_score_and_nonfatal_recovery();
  test_engine_tier12_qsa_bf16_q1_stage_and_multithread_topk();
  std::printf("test_qwen4_fast_engine: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
