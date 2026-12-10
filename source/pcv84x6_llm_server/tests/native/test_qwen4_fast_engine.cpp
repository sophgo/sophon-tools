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

}  // namespace

int main() {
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
  std::printf("test_qwen4_fast_engine: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
