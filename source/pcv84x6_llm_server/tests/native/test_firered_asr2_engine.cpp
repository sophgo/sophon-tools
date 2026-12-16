// Host unit tests for FireRedAsr2Engine (no NPU, linked against fake_bm.cpp).

#include "aux_common.h"
#include "fake_bm.h"
#include "firered_asr2_engine.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond, msg)                                                               \
  do {                                                                                 \
    if (cond) {                                                                        \
      ++g_passed;                                                                      \
    } else {                                                                           \
      ++g_failed;                                                                      \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));           \
    }                                                                                  \
  } while (0)

bm_shape_t mk_shape(const std::vector<int>& dims) {
  bm_shape_t s{};
  s.num_dims = static_cast<int>(dims.size());
  for (size_t i = 0; i < dims.size(); ++i) s.dims[i] = dims[i];
  return s;
}

struct MultiStageNet {
  std::string name;
  std::vector<bm_data_type_t> in_dt;
  std::vector<bm_data_type_t> out_dt;
  std::vector<std::vector<bm_shape_t>> in_shapes;
  std::vector<std::vector<bm_shape_t>> out_shapes;
  std::vector<std::vector<bm_device_mem_t>> in_mems;
  std::vector<std::vector<bm_device_mem_t>> out_mems;
  std::vector<bm_stage_info_t> stages;
  bm_net_info_t info{};
};

std::vector<MultiStageNet*> g_ms_nets;

void clear_ms_nets() {
  for (auto* n : g_ms_nets) delete n;
  g_ms_nets.clear();
  for (auto* n : fake_bm::nets) delete n;
  fake_bm::nets.clear();
}

void build_fake_firered_bmodel(int n_enc_segs = 1, bool with_logits = true, int d_model = 16,
                               int n_dec_layers = 2, int n_heads = 2, int max_dec_len = 16,
                               int vocab = 32,
                               const std::vector<int>& t_encs = {128, 256, 512, 768}) {
  fake_bm::reset();
  clear_ms_nets();

  const int d_k = d_model / n_heads;
  const int feat_dim = 80;

  auto register_net = [&](MultiStageNet* m) {
    m->stages.resize(m->in_shapes.size());
    for (size_t s = 0; s < m->in_shapes.size(); ++s) {
      m->stages[s].input_shapes = m->in_shapes[s].data();
      m->stages[s].output_shapes = m->out_shapes[s].data();
      m->stages[s].input_mems = m->in_mems[s].data();
      m->stages[s].output_mems = m->out_mems[s].data();
    }
    m->info.name = m->name.c_str();
    m->info.core_num = 4;
    m->info.input_num = static_cast<int>(m->in_dt.size());
    m->info.output_num = static_cast<int>(m->out_dt.size());
    m->info.input_dtypes = m->in_dt.data();
    m->info.output_dtypes = m->out_dt.data();
    m->info.stage_num = static_cast<int>(m->stages.size());
    m->info.stages = m->stages.data();
    m->info.addr_mode = ADDR_MODE_IO_TAG;
    g_ms_nets.push_back(m);

    // Register via fake_bm::nets wrapper pointing to the multi-stage info
    auto* fn = new fake_bm::FakeNet();
    fn->name = m->name;
    fn->info = m->info;
    fake_bm::nets.push_back(fn);
  };

  auto tag_mem = [](unsigned int bytes) {
    return fake_bm::mem(0x40000000000ULL, bytes);
  };

  // Encoder net(s)
  for (int seg = 0; seg < n_enc_segs; ++seg) {
    auto* m = new MultiStageNet();
    m->name = (n_enc_segs == 1) ? "encoder" : ("encoder_" + std::to_string(seg));
    m->in_dt = {BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16};
    m->out_dt = {BM_BFLOAT16};
    for (int t_enc : t_encs) {
      const int t_in = 4 * t_enc + 3;
      const int plen = 2 * t_enc - 1;
      std::vector<bm_shape_t> is;
      if (seg == 0) {
        is.push_back(mk_shape({1, t_in, feat_dim}));
      } else {
        is.push_back(mk_shape({1, t_enc, d_model}));
      }
      is.push_back(mk_shape({1, plen, d_model}));
      is.push_back(mk_shape({1, 1, t_enc}));
      is.push_back(mk_shape({1, 1, 1, t_enc}));
      m->in_shapes.push_back(is);
      m->out_shapes.push_back({mk_shape({1, t_enc, d_model})});
      m->in_mems.push_back({tag_mem(2u * t_in * feat_dim), tag_mem(2u * plen * d_model),
                            tag_mem(2u * t_enc), tag_mem(2u * t_enc)});
      m->out_mems.push_back({tag_mem(2u * t_enc * d_model)});
    }
    register_net(m);
  }

  // Cross-KV net
  {
    auto* m = new MultiStageNet();
    m->name = "cross_kv";
    m->in_dt = {BM_BFLOAT16};
    m->out_dt = {BM_BFLOAT16, BM_BFLOAT16};
    for (int t_enc : t_encs) {
      m->in_shapes.push_back({mk_shape({1, t_enc, d_model})});
      m->out_shapes.push_back({mk_shape({n_dec_layers, n_heads, d_k, t_enc}),
                               mk_shape({n_dec_layers, n_heads, t_enc, d_k})});
      m->in_mems.push_back({tag_mem(2u * t_enc * d_model)});
      m->out_mems.push_back(
          {tag_mem(2u * n_dec_layers * n_heads * d_k * t_enc),
           tag_mem(2u * n_dec_layers * n_heads * t_enc * d_k)});
    }
    register_net(m);
  }

  // Decoder net
  {
    auto* m = new MultiStageNet();
    m->name = "decoder";
    m->in_dt = {BM_INT32,    BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16,
                BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16, BM_BFLOAT16};
    if (with_logits) {
      m->out_dt = {BM_INT32, BM_FLOAT32, BM_BFLOAT16, BM_BFLOAT16};
    } else {
      m->out_dt = {BM_INT32, BM_BFLOAT16, BM_BFLOAT16};
    }
    for (int t_enc : t_encs) {
      m->in_shapes.push_back({
          mk_shape({1, 1}),
          mk_shape({1, 1, d_model}),
          mk_shape({1, 1, 1, max_dec_len + 1}),
          mk_shape({1, 1, 1, t_enc}),
          mk_shape({n_dec_layers, n_heads, max_dec_len, d_k}),
          mk_shape({n_dec_layers, n_heads, max_dec_len, d_k}),
          mk_shape({n_dec_layers, n_heads, d_k, t_enc}),
          mk_shape({n_dec_layers, n_heads, t_enc, d_k}),
      });
      if (with_logits) {
        m->out_shapes.push_back({
            mk_shape({1, 1}),
            mk_shape({1, vocab}),
            mk_shape({n_dec_layers, n_heads, 1, d_k}),
            mk_shape({n_dec_layers, n_heads, 1, d_k}),
        });
        m->out_mems.push_back({tag_mem(4), tag_mem(4u * vocab),
                               tag_mem(2u * n_dec_layers * n_heads * d_k),
                               tag_mem(2u * n_dec_layers * n_heads * d_k)});
      } else {
        m->out_shapes.push_back({
            mk_shape({1, 1}),
            mk_shape({n_dec_layers, n_heads, 1, d_k}),
            mk_shape({n_dec_layers, n_heads, 1, d_k}),
        });
        m->out_mems.push_back({tag_mem(4), tag_mem(2u * n_dec_layers * n_heads * d_k),
                               tag_mem(2u * n_dec_layers * n_heads * d_k)});
      }
      m->in_mems.push_back({
          tag_mem(4), tag_mem(2u * d_model), tag_mem(2u * (max_dec_len + 1)),
          tag_mem(2u * t_enc), tag_mem(2u * n_dec_layers * n_heads * max_dec_len * d_k),
          tag_mem(2u * n_dec_layers * n_heads * max_dec_len * d_k),
          tag_mem(2u * n_dec_layers * n_heads * d_k * t_enc),
          tag_mem(2u * n_dec_layers * n_heads * t_enc * d_k),
      });
    }
    register_net(m);
  }
}

void test_buckets_greedy_and_zero_copy() {
  build_fake_firered_bmodel(/*n_enc_segs=*/1, /*with_logits=*/true);
  // Poison newly allocated ION pages with BF16 NaN (0x7FC0) to verify zeroing immunity!
  fake_bm::poison_alloc_u16 = 0x7FC0u;

  cv84x6::FireRedAsr2Engine eng;
  CHECK(eng.load("/fake/fireredasr2.bmodel", 0), "load succeeds");
  CHECK(eng.loaded(), "loaded()==true");
  CHECK(eng.feat_dim() == 80, "feat_dim==80");
  CHECK(eng.d_model() == 16, "d_model==16");
  CHECK(eng.num_dec_layers() == 2, "num_dec_layers==2");
  CHECK(eng.num_heads() == 2, "num_heads==2");
  CHECK(eng.head_dim() == 8, "head_dim==8");
  CHECK(eng.max_dec_len() == 16, "max_dec_len==16");
  CHECK(eng.vocab_size() == 32, "vocab_size==32");
  CHECK(eng.has_logits(), "has_logits==true");
  CHECK(eng.using_ion_mmap(), "using_ion_mmap==true");
  CHECK(eng.num_buckets() == 4, "num_buckets==4");

  const std::vector<int32_t> script = {11, 22, 15, 4};  // 4 == eos_id
  int dec_call = 0;
  bool past_kv_was_clean_zero_at_step0 = true;
  bool self_mask_ok = true;
  bool kv_scatter_ok = true;
  bool pos_emb_center_ok = false;

  fake_bm::on_launch = [&](const char* name, const bm_tensor_t* ins, int n_in,
                           bm_tensor_t* outs, int n_out) {
    (void)n_in;
    (void)n_out;
    if (std::strcmp(name, "encoder") == 0) {
      // Check RelPositionalEncoding at center index (T_enc - 1): pos = 0 -> sin(0)=0, cos(0)=1
      const int t_enc = outs[0].shape.dims[1];
      const auto* pe =
          static_cast<const uint16_t*>(fake_bm::host_ptr(ins[1].device_mem.u.device.device_addr));
      const int center = t_enc - 1;
      const float s0 = cv84x6::aux::bf16_to_f32(pe[center * 16 + 0]);
      const float c0 = cv84x6::aux::bf16_to_f32(pe[center * 16 + 1]);
      pos_emb_center_ok = (std::fabs(s0) < 1e-4f && std::fabs(c0 - 1.0f) < 1e-4f);
    } else if (std::strcmp(name, "decoder") == 0) {
      const int step = dec_call;
      const auto* past_k =
          static_cast<const uint16_t*>(fake_bm::host_ptr(ins[4].device_mem.u.device.device_addr));
      const auto* self_mask =
          static_cast<const uint16_t*>(fake_bm::host_ptr(ins[2].device_mem.u.device.device_addr));
      if (step == 0) {
        // Verify past_k has ZERO 0x7FC0 NaN poison anywhere!
        const int elems = 2 * 2 * 16 * 8;
        for (int i = 0; i < elems; ++i) {
          if (past_k[i] != 0) past_kv_was_clean_zero_at_step0 = false;
        }
      } else {
        // Verify slot (step - 1) received the marker written on step - 1
        const uint16_t want = static_cast<uint16_t>(0x3F80u + step);  // 1.0 + step LSBs
        for (int lh = 0; lh < 4; ++lh) {
          if (past_k[(lh * 16 + (step - 1)) * 8] != want) kv_scatter_ok = false;
        }
      }
      // Verify self_mask: [0..step-1] == 0.0, [step..15] < -1000, [16] == 0.0
      for (int i = 0; i < 16; ++i) {
        const float mv = cv84x6::aux::bf16_to_f32(self_mask[i]);
        if (i < step && std::fabs(mv) > 1e-4f) self_mask_ok = false;
        if (i >= step && mv > -1000.0f) self_mask_ok = false;
      }
      if (std::fabs(cv84x6::aux::bf16_to_f32(self_mask[16])) > 1e-4f) self_mask_ok = false;

      // Write scripted argmax_id and unique marker into new_k / new_v
      auto* am = static_cast<int32_t*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
      *am = script[static_cast<size_t>(std::min<int>(step, static_cast<int>(script.size()) - 1))];
      auto* nk = static_cast<uint16_t*>(fake_bm::host_ptr(outs[2].device_mem.u.device.device_addr));
      auto* nv = static_cast<uint16_t*>(fake_bm::host_ptr(outs[3].device_mem.u.device.device_addr));
      const uint16_t marker = static_cast<uint16_t>(0x3F80u + step + 1);
      for (int i = 0; i < 4 * 8; ++i) {
        nk[i] = marker;
        nv[i] = marker;
      }
      ++dec_call;
    }
  };

  // Run 200 frames -> bucket 0 (t_in=515, t_enc=128)
  std::vector<float> feats(200 * 80, 0.25f);
  std::vector<int32_t> tokens;
  cv84x6::FireRedAsr2DecodeOpts opts;
  opts.sos_id = 3;
  opts.eos_id = 4;
  opts.beam_size = 1;

  const int s2d_before = fake_bm::s2d_partial_calls;
  const int d2s_before = fake_bm::d2s_partial_calls;
  CHECK(eng.transcribe(feats.data(), 200, 80, opts, &tokens), "transcribe greedy 200f");
  CHECK(fake_bm::s2d_partial_calls == s2d_before, "zero s2d calls during ION mmap transcribe");
  CHECK(fake_bm::d2s_partial_calls == d2s_before, "zero d2s calls during ION mmap transcribe");
  CHECK(pos_emb_center_ok, "RelPositionalEncoding center is sin(0)=0, cos(0)=1");
  CHECK(past_kv_was_clean_zero_at_step0, "past_k zeroed despite 0x7FC0 ION NaN poison");
  CHECK(self_mask_ok, "incremental self_mask exact on every step");
  CHECK(kv_scatter_ok, "new_k scattered into exact past_k[lh, step, :] slots");
  CHECK(tokens.size() == 3 && tokens[0] == 11 && tokens[1] == 22 && tokens[2] == 15,
        "emitted greedy tokens match script before eos");

  const auto tm = eng.last_timings();
  CHECK(tm.bucket_index == 0 && tm.bucket_t_in == 515 && tm.bucket_t_enc == 128,
        "200f selected bucket 0");
  CHECK(tm.valid_frames == 200 && tm.enc_valid_len == 50 && tm.decode_steps == 4,
        "200f timings fields exact");

  // Verify zero-copy buffer chaining: enc_out -> cross_kv -> decoder, and attn_bias -> cross_mask!
  const auto* enc_l = fake_bm::last_launch_of("encoder");
  const auto* ckv_l = fake_bm::last_launch_of("cross_kv");
  const auto* dec_l = fake_bm::last_launch_of("decoder");
  CHECK(enc_l && ckv_l && dec_l, "all 3 nets launched");
  if (enc_l && ckv_l && dec_l) {
    CHECK(ckv_l->in_addrs[0] == enc_l->out_addrs[0], "cross_kv reads enc_out zero-copy");
    CHECK(dec_l->in_addrs[6] == ckv_l->out_addrs[0], "decoder reads cross_k zero-copy");
    CHECK(dec_l->in_addrs[7] == ckv_l->out_addrs[1], "decoder reads cross_v zero-copy");
    CHECK(dec_l->in_addrs[3] == enc_l->in_addrs[3], "decoder reuses attn_bias as cross_mask");
  }

  // Test bucket boundaries: 509 -> b0, 510 -> b1, 1200 -> b2, 3000 -> b3, 3500 -> clamped b3
  struct BCase {
    int frames;
    int want_b;
    int want_t_enc;
    int want_valid_enc;
  };
  const BCase cases[] = {
      {509, 0, 128, 128},
      {510, 1, 256, 128},
      {1200, 2, 512, 300},
      {3000, 3, 768, 750},
      {3500, 3, 768, 768},
  };
  for (const auto& c : cases) {
    dec_call = 0;
    std::vector<float> f(static_cast<size_t>(c.frames) * 80u, 0.1f);
    CHECK(eng.transcribe(f.data(), c.frames, 80, opts, &tokens), "bucket boundary transcribe");
    const auto btm = eng.last_timings();
    CHECK(btm.bucket_index == c.want_b && btm.bucket_t_enc == c.want_t_enc &&
              btm.enc_valid_len == c.want_valid_enc,
          "bucket boundary stage & enc_valid_len match");
  }

  eng.close();
  CHECK(fake_bm::unaligned_mmap_errors == 0, "zero unaligned mmap errors");
  CHECK(fake_bm::free_while_mapped_errors == 0, "zero free-while-mapped errors");
  CHECK(fake_bm::active_mmaps.empty(), "all ION mmaps unmapped on close");
  CHECK(fake_bm::active_allocs.empty(), "all ION allocs freed on close");
}

void test_segmented_encoder_chaining() {
  build_fake_firered_bmodel(/*n_enc_segs=*/2, /*with_logits=*/true);
  cv84x6::FireRedAsr2Engine eng;
  CHECK(eng.load("/fake/firered_2seg.bmodel", 0), "2-seg encoder loads");

  fake_bm::on_launch = [&](const char* name, const bm_tensor_t*, int, bm_tensor_t* outs, int) {
    if (std::strcmp(name, "decoder") == 0) {
      auto* am = static_cast<int32_t*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
      *am = 4;  // immediate eos
    }
  };

  std::vector<float> feats(100 * 80, 0.0f);
  std::vector<int32_t> tokens;
  cv84x6::FireRedAsr2DecodeOpts opts;
  CHECK(eng.transcribe(feats.data(), 100, 80, opts, &tokens), "2-seg transcribe succeeds");
  CHECK(tokens.empty(), "immediate eos yields empty tokens");
  const auto* e0 = fake_bm::last_launch_of("encoder_0");
  const auto* e1 = fake_bm::last_launch_of("encoder_1");
  const auto* ckv = fake_bm::last_launch_of("cross_kv");
  CHECK(e0 && e1 && ckv, "encoder_0, encoder_1, cross_kv all launched");
  if (e0 && e1 && ckv) {
    CHECK(e1->in_addrs[0] == e0->out_addrs[0], "encoder_1 reads encoder_0 output zero-copy");
    CHECK(ckv->in_addrs[0] == e1->out_addrs[0], "cross_kv reads encoder_1 output zero-copy");
    CHECK(e0->out_addrs[0] != e1->out_addrs[0], "ping-pong avoids aliasing enc_out");
  }
  eng.close();
  CHECK(fake_bm::active_allocs.empty(), "2-seg ION freed");
}

void test_beam_search_beats_greedy_and_isolates_kv() {
  build_fake_firered_bmodel(/*n_enc_segs=*/1, /*with_logits=*/true, 16, 2, 2, 16, 32);
  cv84x6::FireRedAsr2Engine eng;
  CHECK(eng.load("/fake/firered_beam.bmodel", 0), "beam model loads");

  // Step 0 (input=3 <sos>): token 10 logit=5.0 (greedy winner), token 20 logit=4.5 (runner-up)
  // Step 1:
  //   - from tok=10 (marker=100): best next is tok=4 (eos) with flat logits -> bad log-prob
  //   - from tok=20 (marker=200): tok=30 has huge logit=12.0 -> wins overall!
  // Step 2:
  //   - from tok=30: tok=4 (eos) has logit=12.0
  bool saw_isolated_kv_for_beam20 = false;

  fake_bm::on_launch = [&](const char* name, const bm_tensor_t* ins, int, bm_tensor_t* outs, int) {
    if (std::strcmp(name, "decoder") != 0) return;
    const int32_t cur_tok =
        *static_cast<const int32_t*>(fake_bm::host_ptr(ins[0].device_mem.u.device.device_addr));
    const auto* past_k =
        static_cast<const uint16_t*>(fake_bm::host_ptr(ins[4].device_mem.u.device.device_addr));
    auto* am = static_cast<int32_t*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
    auto* logits = static_cast<float*>(fake_bm::host_ptr(outs[1].device_mem.u.device.device_addr));
    auto* nk = static_cast<uint16_t*>(fake_bm::host_ptr(outs[2].device_mem.u.device.device_addr));
    auto* nv = static_cast<uint16_t*>(fake_bm::host_ptr(outs[3].device_mem.u.device.device_addr));

    for (int v = 0; v < 32; ++v) logits[v] = 0.0f;
    uint16_t k_tag = 0x3F80u;
    if (cur_tok == 3) {
      logits[10] = 5.0f;
      logits[20] = 4.6f;
      logits[25] = 1.0f;
      *am = 10;
      k_tag = 0x4000u;  // 2.0f
    } else if (cur_tok == 10) {
      // Uniform low logits -> logp ~ -3.46
      logits[4] = 0.1f;
      *am = 4;
      k_tag = 0x4040u;
    } else if (cur_tok == 20) {
      if (past_k[0] == 0x4000u) saw_isolated_kv_for_beam20 = true;
      logits[30] = 12.0f;
      *am = 30;
      k_tag = 0x4080u;
    } else if (cur_tok == 30) {
      logits[4] = 12.0f;
      *am = 4;
      k_tag = 0x40A0u;
    } else {
      logits[4] = 10.0f;
      *am = 4;
    }
    for (int i = 0; i < 4 * 8; ++i) {
      nk[i] = k_tag;
      nv[i] = k_tag;
    }
  };

  std::vector<float> feats(100 * 80, 0.0f);
  std::vector<int32_t> greedy_toks, beam_toks;
  cv84x6::FireRedAsr2DecodeOpts gopts;
  gopts.beam_size = 1;
  CHECK(eng.transcribe(feats.data(), 100, 80, gopts, &greedy_toks), "greedy runs");
  CHECK(greedy_toks.size() == 1 && greedy_toks[0] == 10, "greedy picks suboptimal [10]");

  cv84x6::FireRedAsr2DecodeOpts bopts;
  bopts.beam_size = 3;
  bopts.softmax_smoothing = 1.0f;
  bopts.length_penalty = 0.6f;
  bopts.eos_penalty = 1.0f;
  CHECK(eng.transcribe(feats.data(), 100, 80, bopts, &beam_toks), "beam=3 runs");
  CHECK(saw_isolated_kv_for_beam20, "beam 20 received parent step-0 KV intact");
  CHECK(beam_toks.size() == 2 && beam_toks[0] == 20 && beam_toks[1] == 30,
        "beam=3 finds higher-scoring path [20, 30]");
  eng.close();
}

void test_mmap_fallback_and_errors() {
  // 1. mmap failure fallback still works via s2d/d2s
  build_fake_firered_bmodel(/*n_enc_segs=*/1, /*with_logits=*/false);
  fake_bm::fail_next_mmap = true;
  cv84x6::FireRedAsr2Engine eng;
  CHECK(eng.load("/fake/firered_nommap.bmodel", 0), "loads even when first mmap fails");
  CHECK(!eng.has_logits(), "3-output decoder reports has_logits()==false");
  CHECK(!eng.using_ion_mmap(), "partial mmap failure reports using_ion_mmap()==false");

  fake_bm::on_launch = [&](const char* name, const bm_tensor_t*, int, bm_tensor_t* outs, int) {
    if (std::strcmp(name, "decoder") == 0) {
      static int k = 0;
      auto* am = static_cast<int32_t*>(fake_bm::host_ptr(outs[0].device_mem.u.device.device_addr));
      *am = (k++ == 0) ? 7 : 4;
    }
  };
  std::vector<float> feats(60 * 80, 0.5f);
  std::vector<int32_t> toks;
  cv84x6::FireRedAsr2DecodeOpts opts;
  opts.beam_size = 1;
  CHECK(eng.transcribe(feats.data(), 60, 80, opts, &toks), "s2d/d2s fallback transcribe succeeds");
  CHECK(toks.size() == 1 && toks[0] == 7, "fallback produced [7]");

  // Beam search refused cleanly on greedy-only bmodel
  opts.beam_size = 3;
  CHECK(!eng.transcribe(feats.data(), 60, 80, opts, &toks), "beam>1 rejected on greedy-only");

  // Bad args rejected cleanly
  opts.beam_size = 1;
  CHECK(!eng.transcribe(feats.data(), 0, 80, opts, &toks), "n_frames<=0 rejected");
  CHECK(!eng.transcribe(feats.data(), 60, 128, opts, &toks), "wrong feat_dim rejected");

  // Launch failure sets sticky fault
  fake_bm::fail_launch = true;
  CHECK(!eng.transcribe(feats.data(), 60, 80, opts, &toks), "launch failure reported");
  CHECK(!eng.transcribe(feats.data(), 60, 80, opts, &toks), "sticky hw_fault blocks further calls");

  // bmrt_destroy throw absorbed safely
  fake_bm::bmrt_destroy_throws = true;
  eng.close();
  CHECK(fake_bm::bmrt_destroys >= 1, "bmrt_destroy called and throw absorbed");
  CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(),
        "no leaks even after fallback + fault + throw");
}

}  // namespace

int main() {
  test_buckets_greedy_and_zero_copy();
  test_segmented_encoder_chaining();
  test_beam_search_beats_greedy_and_isolates_kv();
  test_mmap_fallback_and_errors();
  clear_ms_nets();
  std::printf("test_firered_asr2_engine: %d passed, %d failed\n", g_passed, g_failed);
  return g_failed == 0 ? 0 : 1;
}
