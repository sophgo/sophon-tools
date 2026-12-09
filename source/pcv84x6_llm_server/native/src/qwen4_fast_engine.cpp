// Zero-copy pipelined 4-core static Qwen4-35B-A3B engine (10x 4-layer fused stages + W4/W8 lm_head + 4-core PLE + lazy TPU QSA).
#include <bmruntime_interface.h>
#include <bmlib_runtime.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

namespace {

constexpr int kNumStages = 10;
constexpr int kLinearPerStage = 3;
constexpr int kNumLinear = kNumStages * kLinearPerStage;  // 30
constexpr int kHidden = 2048;
constexpr int kHc = 4;
constexpr int kResDim = kHidden * kHc;  // 8192
constexpr int kConvDim = 8192;
constexpr int kConvK = 4;
constexpr int kRecElems = 32 * 128 * 128;  // 524288
constexpr int kPleHistCols = 9;
constexpr int kKvRowElems = 2 * 256;  // 512 bf16 = 1024 bytes
constexpr int kKvRowBytes = kKvRowElems * 2;
constexpr int kRopeDim = 64;
constexpr int kVocab = 248320;
constexpr int kLmChunks = 4;
constexpr int kLmChunk = kVocab / kLmChunks;  // 62080
constexpr int kQsaGroup = 4;
constexpr int kQsaBudget = 2048;
constexpr int kQsaExactThreshold = 2051;  // pos <= 2050 => count <= 2051 => all tokens selected
constexpr int kQsaSelectOut = 2051;
constexpr int kMaskStrideElems = 4096;    // 8192 bytes (4KB page aligned!)
constexpr int kRopeStrideElems = 2048;    // 4096 bytes (4KB page aligned!)
constexpr int kMaxCapacity = 262144;      // supports 2304, 131072 (128K), and beyond
constexpr int kVisionDepth = 27;

inline uint16_t f32_to_bf16(float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  uint32_t lsb = (u >> 16) & 1u;
  uint32_t rounding = 0x7FFFu + lsb;
  return static_cast<uint16_t>((u + rounding) >> 16);
}

inline float bf16_to_f32(uint16_t b) {
  uint32_t u = static_cast<uint32_t>(b) << 16;
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}

inline bm_device_mem_t view_mem(const bm_device_mem_t& base, size_t offset, size_t size) {
  return bm_mem_from_device(base.u.device.device_addr + offset, static_cast<unsigned int>(size));
}

inline bm_tensor_t make_t(bm_device_mem_t mem, bm_data_type_t dtype, const bm_shape_t& shape) {
  bm_tensor_t t{};
  bmrt_tensor_with_device(&t, mem, dtype, shape);
  t.st_mode = BM_STORE_1N;
  return t;
}

struct FastEngine {
  bm_handle_t dev = nullptr;
  void* rt = nullptr;
  int eos_id = 248044;
  int capacity = 2304;
  int max_stage_win = 2304;
  int qsa_max_groups = 576;
  bool failed = false;
  bool trace = false;
  bool sync_each = false;

  // Feature flags auto-detected from loaded BModel (supports both 61-net quad4 and legacy 73-net head16)
  bool use_ple_quad = false;
  bool use_lm_argmax = false;
  bool embed_is_bf16_tiled = false;
  bool decode_prep_is_rope = false;
  bool ple_ids_two_stage = false;

  // Network handles
  const bm_net_info_t* stage_net[kNumStages]{};
  std::vector<int> stage_wins[kNumStages];  // ascending FA window sizes per stage
  const bm_net_info_t* lm_head_net = nullptr;
  const bm_net_info_t* decode_prep_net = nullptr;
  const bm_net_info_t* embed_net = nullptr;
  const bm_net_info_t* pos_net = nullptr;
  const bm_net_info_t* ple_ids_net = nullptr;
  const bm_net_info_t* ple_head_net[16]{};
  const bm_net_info_t* ple_quad_net[4]{};
  const bm_net_info_t* qsa_group_net[kNumStages]{};
  const bm_net_info_t* qsa_select_net = nullptr;
  const bm_net_info_t* vis_norm_net = nullptr;
  const bm_net_info_t* vis_pos_net = nullptr;
  const bm_net_info_t* vis_stem_net = nullptr;
  const bm_net_info_t* vis_layer_net[kVisionDepth]{};
  const bm_net_info_t* vis_merger_net = nullptr;

  // All allocated device buffers for clean teardown
  std::vector<bm_device_mem_t> owned_mems;

  // Core trunk device buffers
  bm_device_mem_t res_buf[2]{};
  bm_device_mem_t conv_buf[2][kNumLinear]{};
  bm_device_mem_t rec_buf[kNumLinear]{};
  bm_device_mem_t rec_backup[kLinearPerStage]{};  // for 2-pass exact QSA at pos >= 2051
  bm_device_mem_t ple_hist_buf[2]{};
  bm_device_mem_t hk_buf[kNumStages]{};
  bm_device_mem_t hv_buf[kNumStages]{};
  bm_device_mem_t k_tmp_buf{};
  bm_device_mem_t v_tmp_buf{};
  bm_device_mem_t mixed_one_buf[kNumStages]{};
  bm_device_mem_t dev_mixed_hist[kNumStages]{};  // capacity * 4KB (lazy D2S for QSA/snapshot)
  bm_device_mem_t dev_cos_hist{};                // capacity * 4KB (4KB-aligned stride per row)
  bm_device_mem_t dev_sin_hist{};                // capacity * 4KB (4KB-aligned stride per row)
  bm_device_mem_t lm_out_buf[kLmChunks]{};
  bm_device_mem_t lm_am_val_dev{};
  bm_device_mem_t lm_am_idx_dev{};

  // Prefill batch buffers (allocated lazily on first prefill or fixed max)
  bm_device_mem_t pf_res_buf{};
  bm_device_mem_t pf_ple_buf{};
  bm_device_mem_t pf_cos_buf{};
  bm_device_mem_t pf_sin_buf{};
  bm_device_mem_t pf_mask_buf{};
  bm_device_mem_t pf_mixed_buf[kNumStages]{};
  bm_device_mem_t pf_pos_cur_buf{};
  bm_device_mem_t pf_pos_cos_f32{};
  bm_device_mem_t pf_pos_sin_f32{};
  int pf_cap = 0;

  // Single-token decode aux buffers
  bm_device_mem_t tok_ids_dev{};
  bm_device_mem_t embed_out_dev{};
  bm_device_mem_t ple_win_dev{};
  bm_device_mem_t ple_ids_out_dev{};
  bm_device_mem_t ple_row_dev[16]{};
  bm_device_mem_t ple_head_out_dev[15]{};
  bm_device_mem_t ple_quad_out_dev[3]{};
  bm_device_mem_t ple_lex_out_dev{};
  bm_device_mem_t pos_i32_dev{};
  bm_device_mem_t pos_cursor_dev{};
  bm_device_mem_t pos_patch_dev{};
  bm_device_mem_t pos_cos_dev{};
  bm_device_mem_t pos_sin_dev{};
  bm_device_mem_t pos_ids_dev{};
  bm_device_mem_t pos_next_dev{};
  bm_device_mem_t dec_ple_bf16{};
  bm_device_mem_t dec_cos_bf16{};
  bm_device_mem_t dec_sin_bf16{};
  bm_device_mem_t dec_mask_bf16{};

  // QSA aux buffers
  bm_device_mem_t qsa_hidden_dev{};
  bm_device_mem_t qsa_cos_dev{};
  bm_device_mem_t qsa_sin_dev{};
  bm_device_mem_t qsa_queries_dev{};
  bm_device_mem_t qsa_comp_out_dev{};
  bm_device_mem_t qsa_sel_q_dev{};
  bm_device_mem_t qsa_sel_k_dev{};
  bm_device_mem_t qsa_sel_cnt_dev{};
  bm_device_mem_t qsa_sel_idx_dev{};

  // Session state
  int length = 0;
  int position = 0;
  int conv_bank = 0;
  int ple_bank = 0;
  int ple_prev[2]{0, 0};  // [older, prev]

  // Host-side history for lazy TPU QSA & 128K Host-RAM KV archive (allocated on demand at pos >= 2051)
  // Invariants:
  //   - [0 .. host_kv_len) reside in host_hk/host_hv (host_kv_len == 0 while length <= 2051 in fast causal mode).
  //   - [0 .. hist_base) are already compressed into qsa_compressed[s][0 .. qsa_groups_done * 128).
  //   - [hist_base .. host_hist_synced) reside in mixed_hist/cos_hist/sin_hist (at most 3 rows once pos >= 2051).
  //   - [host_hist_synced .. length) reside on device in dev_mixed_hist/dev_cos_hist/dev_sin_hist (only when length <= max_stage_win).
  int host_kv_len = 0;
  int hist_base = 0;
  int host_hist_synced = 0;
  std::vector<uint16_t> host_hk[kNumStages];     // host_kv_len * 512 bf16
  std::vector<uint16_t> host_hv[kNumStages];     // host_kv_len * 512 bf16
  std::vector<uint16_t> h_gather_k;              // scratch for compact QSA gather (<= max_stage_win * 512 bf16)
  std::vector<uint16_t> h_gather_v;              // scratch for compact QSA gather (<= max_stage_win * 512 bf16)
  std::vector<uint16_t> mixed_hist[kNumStages];  // (host_hist_synced - hist_base) * 2048 bf16
  std::vector<float> cos_hist;                   // (host_hist_synced - hist_base) * 64 f32
  std::vector<float> sin_hist;                   // (host_hist_synced - hist_base) * 64 f32
  std::vector<float> qsa_compressed[kNumStages]; // qsa_groups_done * 128 f32 (lazy growth up to qsa_max_groups)
  int qsa_groups_done = 0;

  // Host scratch
  std::vector<uint16_t> h_logits_bf16;

  bool alloc(bm_device_mem_t* out, size_t bytes) {
    if (bm_malloc_device_byte(dev, out, static_cast<unsigned int>(bytes)) != BM_SUCCESS) {
      return false;
    }
    owned_mems.push_back(*out);
    return true;
  }

  bool zero_mem(bm_device_mem_t mem, size_t bytes) {
    constexpr size_t kChunk = 2 * 1024 * 1024;
    std::vector<uint8_t> z(std::min(bytes, kChunk), 0);
    size_t off = 0;
    while (off < bytes) {
      size_t n = std::min(z.size(), bytes - off);
      bm_device_mem_t dst = view_mem(mem, off, n);
      if (bm_memcpy_s2d_partial(dev, dst, z.data(), static_cast<unsigned int>(n)) != BM_SUCCESS) {
        return false;
      }
      off += n;
    }
    return true;
  }

  ~FastEngine() {
    for (auto& m : owned_mems) {
      bm_free_device(dev, m);
    }
    owned_mems.clear();
    if (rt) bmrt_destroy(rt);
    if (dev) bm_dev_free(dev);
  }

  int pick_stage_idx(int s, int pos) const {
    const auto& wins = stage_wins[s];
    for (size_t i = 0; i < wins.size(); ++i) {
      if (wins[i] > pos) return static_cast<int>(i);
    }
    return static_cast<int>(wins.size()) - 1;
  }

  bool launch(const bm_net_info_t* net, const bm_tensor_t* ins, bm_tensor_t* outs) {
    if (trace) {
      std::fprintf(stderr, "[q4f] launch %s (in=%d out=%d)\n", net->name, net->input_num, net->output_num);
      std::fflush(stderr);
    }
    bool ok = bmrt_launch_tensor_ex(rt, net->name, ins, net->input_num, outs, net->output_num, true, true);
    if (!ok) {
      std::fprintf(stderr, "[q4f] launch FAILED %s\n", net->name);
      std::fflush(stderr);
      return false;
    }
    if (sync_each) {
      bm_status_t st = bm_thread_sync(dev);
      if (trace) {
        std::fprintf(stderr, "[q4f]   sync %s rc=%d\n", net->name, int(st));
        std::fflush(stderr);
      }
      return st == BM_SUCCESS;
    }
    return true;
  }

  bool reset() {
    if (failed) return false;
    length = 0;
    position = 0;
    conv_bank = 0;
    ple_bank = 0;
    ple_prev[0] = eos_id;
    ple_prev[1] = eos_id;
    host_kv_len = 0;
    hist_base = 0;
    host_hist_synced = 0;
    qsa_groups_done = 0;
    cos_hist.clear();
    sin_hist.clear();
    for (int s = 0; s < kNumStages; ++s) {
      mixed_hist[s].clear();
      host_hk[s].clear();
      host_hv[s].clear();
      if (host_hk[s].capacity() > size_t(max_stage_win) * kKvRowElems) {
        std::vector<uint16_t>().swap(host_hk[s]);
        std::vector<uint16_t>().swap(host_hv[s]);
      }
      qsa_compressed[s].clear();
      if (qsa_compressed[s].capacity() > size_t(max_stage_win / kQsaGroup + 1) * 128) {
        std::vector<float>().swap(qsa_compressed[s]);
      }
    }
    // Zero device states (working KV is bounded by max_stage_win, not capacity)
    const size_t kv_dev_bytes = size_t(max_stage_win) * kKvRowBytes;
    std::vector<uint8_t> z(std::max<size_t>(kRecElems * 2, kv_dev_bytes), 0);
    for (int i = 0; i < kNumLinear; ++i) {
      if (bm_memcpy_s2d_partial(dev, conv_buf[0][i], z.data(), kConvDim * kConvK * 2) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, rec_buf[i], z.data(), kRecElems * 2) != BM_SUCCESS) return false;
    }
    if (bm_memcpy_s2d_partial(dev, ple_hist_buf[0], z.data(), kResDim * kPleHistCols * 2) != BM_SUCCESS) return false;
    for (int s = 0; s < kNumStages; ++s) {
      if (bm_memcpy_s2d_partial(dev, hk_buf[s], z.data(), static_cast<unsigned int>(kv_dev_bytes)) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, hv_buf[s], z.data(), static_cast<unsigned int>(kv_dev_bytes)) != BM_SUCCESS) return false;
    }
    if (!zero_mem(qsa_sel_k_dev, size_t(qsa_max_groups) * 128 * 4)) return false;
    return true;
  }

  // One-time flush of device KV [0 .. length) into Host-RAM 128K archive when entering QSA (pos >= 2051).
  bool ensure_host_kv_archived() {
    if (host_kv_len >= length) return true;
    if (host_kv_len != 0 || length > max_stage_win) return false;
    const size_t elems = size_t(length) * kKvRowElems;
    const size_t bytes = size_t(length) * kKvRowBytes;
    for (int s = 0; s < kNumStages; ++s) {
      host_hk[s].resize(elems);
      host_hv[s].resize(elems);
      if (bytes > 0) {
        if (bm_memcpy_d2s_partial(dev, host_hk[s].data(), hk_buf[s], static_cast<unsigned int>(bytes)) != BM_SUCCESS) {
          return false;
        }
        if (bm_memcpy_d2s_partial(dev, host_hv[s].data(), hv_buf[s], static_cast<unsigned int>(bytes)) != BM_SUCCESS) {
          return false;
        }
      }
    }
    host_kv_len = length;
    return true;
  }

  // Flush device-resident history [host_hist_synced .. length) into host vectors (called lazily on QSA/snapshot/VLM).
  bool ensure_host_hist_synced() {
    if (host_hist_synced >= length) return true;
    if (length > max_stage_win) return false;
    const int n = length - host_hist_synced;
    const size_t off_rows = static_cast<size_t>(host_hist_synced);
    std::vector<uint16_t> tmp_mx(size_t(n) * kHidden);
    for (int s = 0; s < kNumStages; ++s) {
      bm_device_mem_t src = view_mem(dev_mixed_hist[s], off_rows * kHidden * 2, size_t(n) * kHidden * 2);
      if (bm_memcpy_d2s_partial(dev, tmp_mx.data(), src, static_cast<unsigned int>(size_t(n) * kHidden * 2)) != BM_SUCCESS) {
        return false;
      }
      mixed_hist[s].insert(mixed_hist[s].end(), tmp_mx.begin(), tmp_mx.end());
    }
    std::vector<float> tmp_cs(size_t(n) * 1024);
    {
      bm_device_mem_t src = view_mem(dev_cos_hist, off_rows * 4096, size_t(n) * 4096);
      if (bm_memcpy_d2s_partial(dev, tmp_cs.data(), src, static_cast<unsigned int>(size_t(n) * 4096)) != BM_SUCCESS) {
        return false;
      }
      for (int i = 0; i < n; ++i) {
        cos_hist.insert(cos_hist.end(), tmp_cs.data() + size_t(i) * 1024, tmp_cs.data() + size_t(i) * 1024 + kRopeDim);
      }
    }
    {
      bm_device_mem_t src = view_mem(dev_sin_hist, off_rows * 4096, size_t(n) * 4096);
      if (bm_memcpy_d2s_partial(dev, tmp_cs.data(), src, static_cast<unsigned int>(size_t(n) * 4096)) != BM_SUCCESS) {
        return false;
      }
      for (int i = 0; i < n; ++i) {
        sin_hist.insert(sin_hist.end(), tmp_cs.data() + size_t(i) * 1024, tmp_cs.data() + size_t(i) * 1024 + kRopeDim);
      }
    }
    host_hist_synced = length;
    return true;
  }

  // Launch 4-core 1-token RoPE Gather table (qwen4_decode_prep): pos[1] -> cos_bf16, sin_bf16, cos_f32, sin_f32.
  bool launch_decode_rope_prep(bm_device_mem_t pos_in, bm_device_mem_t cos_bf, bm_device_mem_t sin_bf,
                               bm_device_mem_t cos_f32_out, bm_device_mem_t sin_f32_out) {
    const auto* net = decode_prep_net;
    const auto& st = net->stages[0];
    bm_tensor_t in0 = make_t(pos_in, net->input_dtypes[0], st.input_shapes[0]);
    bm_tensor_t outs[4] = {
        make_t(cos_bf, net->output_dtypes[0], st.output_shapes[0]),
        make_t(sin_bf, net->output_dtypes[1], st.output_shapes[1]),
        make_t(cos_f32_out, net->output_dtypes[2], st.output_shapes[2]),
        make_t(sin_f32_out, net->output_dtypes[3], st.output_shapes[3]),
    };
    return launch(net, &in0, outs);
  }

  // Launch 4-core ple_quad_0..3 at stage st_idx (0=1-row, 1=8-row) directly from ple_ids_out_dev -> lex_out_bf16.
  bool launch_ple_quad_stage(int st_idx, bm_device_mem_t lex_out_bf16) {
    for (int q = 0; q < 3; ++q) {
      const auto* net = ple_quad_net[q];
      const auto& st = net->stages[st_idx];
      bm_tensor_t in0 = make_t(ple_ids_out_dev, net->input_dtypes[0], st.input_shapes[0]);
      bm_tensor_t out0 = make_t(ple_quad_out_dev[q], net->output_dtypes[0], st.output_shapes[0]);
      if (!launch(net, &in0, &out0)) return false;
    }
    {
      const auto* net = ple_quad_net[3];
      const auto& st = net->stages[st_idx];
      bm_tensor_t ins[4] = {
          make_t(ple_ids_out_dev, net->input_dtypes[0], st.input_shapes[0]),
          make_t(ple_quad_out_dev[0], net->input_dtypes[1], st.input_shapes[1]),
          make_t(ple_quad_out_dev[1], net->input_dtypes[2], st.input_shapes[2]),
          make_t(ple_quad_out_dev[2], net->input_dtypes[3], st.input_shapes[3]),
      };
      bm_tensor_t out0 = make_t(lex_out_bf16, net->output_dtypes[0], st.output_shapes[0]);
      if (!launch(net, ins, &out0)) return false;
    }
    return true;
  }

  // Launch text_positions on TPU for (cursor, patch) -> writes pos_cos/sin/ids/next
  bool launch_text_pos(float cursor, float patch) {
    if (bm_memcpy_s2d_partial(dev, pos_cursor_dev, &cursor, 4) != BM_SUCCESS) return false;
    if (bm_memcpy_s2d_partial(dev, pos_patch_dev, &patch, 4) != BM_SUCCESS) return false;
    const auto& st = pos_net->stages[0];
    bm_tensor_t ins[2] = {
        make_t(pos_cursor_dev, pos_net->input_dtypes[0], st.input_shapes[0]),
        make_t(pos_patch_dev, pos_net->input_dtypes[1], st.input_shapes[1]),
    };
    bm_tensor_t outs[4] = {
        make_t(pos_cos_dev, pos_net->output_dtypes[0], st.output_shapes[0]),
        make_t(pos_sin_dev, pos_net->output_dtypes[1], st.output_shapes[1]),
        make_t(pos_ids_dev, pos_net->output_dtypes[2], st.output_shapes[2]),
        make_t(pos_next_dev, pos_net->output_dtypes[3], st.output_shapes[3]),
    };
    return launch(pos_net, ins, outs);
  }

  // Run ple_ids -> 16x ple_head (pipelined on TPU), outputs into ple_lex_out_dev ([8, 2048] f32).
  // Caller has already uploaded ple_win_dev ([8, 3] i32).
  bool launch_ple_after_ids_d2s(const int32_t ids_16x8[16 * 8]) {
    for (int h = 0; h < 16; ++h) {
      if (bm_memcpy_s2d_partial(dev, ple_row_dev[h], const_cast<int32_t*>(ids_16x8 + h * 8), 8 * 4) != BM_SUCCESS) {
        return false;
      }
    }
    for (int h = 0; h < 15; ++h) {
      const auto* net = ple_head_net[h];
      const auto& st = net->stages[0];
      bm_tensor_t in0 = make_t(ple_row_dev[h], net->input_dtypes[0], st.input_shapes[0]);
      bm_tensor_t out0 = make_t(ple_head_out_dev[h], net->output_dtypes[0], st.output_shapes[0]);
      if (!launch(net, &in0, &out0) || bm_thread_sync(dev) != BM_SUCCESS) return false;
    }
    {
      const auto* net = ple_head_net[15];
      const auto& st = net->stages[0];
      bm_tensor_t ins[16];
      ins[0] = make_t(ple_row_dev[15], net->input_dtypes[0], st.input_shapes[0]);
      for (int h = 0; h < 15; ++h) {
        ins[h + 1] = make_t(ple_head_out_dev[h], net->input_dtypes[h + 1], st.input_shapes[h + 1]);
      }
      bm_tensor_t out0 = make_t(ple_lex_out_dev, net->output_dtypes[0], st.output_shapes[0]);
      if (!launch(net, ins, &out0) || bm_thread_sync(dev) != BM_SUCCESS) return false;
    }
    return true;
  }

  bool launch_stage_kv(int s, int st_idx,
                       bm_device_mem_t k_out_m, bm_device_mem_t v_out_m,
                       bm_device_mem_t res_in, bm_device_mem_t res_out,
                       bm_device_mem_t cos_m, bm_device_mem_t sin_m, bm_device_mem_t mask_m,
                       bm_device_mem_t mixed_out_m,
                       bm_device_mem_t ple_emb_m,
                       int cb_in, int cb_out, int pb_in, int pb_out) {
    const auto* net = stage_net[s];
    const auto& st = net->stages[st_idx];
    const int win = stage_wins[s][st_idx];
    const int l0 = s * 3;

    bm_tensor_t ins[14];
    ins[0] = make_t(res_in, net->input_dtypes[0], st.input_shapes[0]);
    ins[1] = make_t(conv_buf[cb_in][l0 + 0], net->input_dtypes[1], st.input_shapes[1]);
    ins[2] = make_t(rec_buf[l0 + 0], net->input_dtypes[2], st.input_shapes[2]);
    ins[3] = make_t(conv_buf[cb_in][l0 + 1], net->input_dtypes[3], st.input_shapes[3]);
    ins[4] = make_t(rec_buf[l0 + 1], net->input_dtypes[4], st.input_shapes[4]);
    ins[5] = make_t(conv_buf[cb_in][l0 + 2], net->input_dtypes[5], st.input_shapes[5]);
    ins[6] = make_t(rec_buf[l0 + 2], net->input_dtypes[6], st.input_shapes[6]);
    ins[7] = make_t(cos_m, net->input_dtypes[7], st.input_shapes[7]);
    ins[8] = make_t(sin_m, net->input_dtypes[8], st.input_shapes[8]);
    ins[9] = make_t(mask_m, net->input_dtypes[9], st.input_shapes[9]);
    ins[10] = make_t(view_mem(hk_buf[s], 0, static_cast<size_t>(win) * kKvRowBytes),
                     net->input_dtypes[10], st.input_shapes[10]);
    ins[11] = make_t(view_mem(hv_buf[s], 0, static_cast<size_t>(win) * kKvRowBytes),
                     net->input_dtypes[11], st.input_shapes[11]);

    bm_tensor_t outs[8];
    outs[0] = make_t(res_out, net->output_dtypes[0], st.output_shapes[0]);
    outs[1] = make_t(conv_buf[cb_out][l0 + 0], net->output_dtypes[1], st.output_shapes[1]);
    outs[2] = make_t(conv_buf[cb_out][l0 + 1], net->output_dtypes[2], st.output_shapes[2]);
    outs[3] = make_t(conv_buf[cb_out][l0 + 2], net->output_dtypes[3], st.output_shapes[3]);
    outs[4] = make_t(k_out_m, net->output_dtypes[4], st.output_shapes[4]);
    outs[5] = make_t(v_out_m, net->output_dtypes[5], st.output_shapes[5]);
    outs[6] = make_t(mixed_out_m, net->output_dtypes[6], st.output_shapes[6]);

    if (s == 0) {
      ins[12] = make_t(ple_emb_m, net->input_dtypes[12], st.input_shapes[12]);
      ins[13] = make_t(ple_hist_buf[pb_in], net->input_dtypes[13], st.input_shapes[13]);
      outs[7] = make_t(ple_hist_buf[pb_out], net->output_dtypes[7], st.output_shapes[7]);
    }
    if (!launch(net, ins, outs)) return false;
    return true;
  }

  bool launch_stage(int s, int st_idx, int cur_pos,
                    bm_device_mem_t res_in, bm_device_mem_t res_out,
                    bm_device_mem_t cos_m, bm_device_mem_t sin_m, bm_device_mem_t mask_m,
                    bm_device_mem_t mixed_out_m,
                    bm_device_mem_t ple_emb_m,
                    int cb_in, int cb_out, int pb_in, int pb_out) {
    const size_t kv_off = static_cast<size_t>(cur_pos) * kKvRowBytes;
    return launch_stage_kv(s, st_idx,
                           view_mem(hk_buf[s], kv_off, kKvRowBytes),
                           view_mem(hv_buf[s], kv_off, kKvRowBytes),
                           res_in, res_out, cos_m, sin_m, mask_m, mixed_out_m, ple_emb_m,
                           cb_in, cb_out, pb_in, pb_out);
  }

  bool launch_lm_head(bm_device_mem_t res_final) {
    const auto& st = lm_head_net->stages[0];
    bm_tensor_t in0 = make_t(res_final, lm_head_net->input_dtypes[0], st.input_shapes[0]);
    bm_tensor_t outs[kLmChunks + 2];
    for (int i = 0; i < kLmChunks; ++i) {
      outs[i] = make_t(lm_out_buf[i], lm_head_net->output_dtypes[i], st.output_shapes[i]);
    }
    if (use_lm_argmax) {
      outs[kLmChunks] = make_t(lm_am_val_dev, lm_head_net->output_dtypes[kLmChunks], st.output_shapes[kLmChunks]);
      outs[kLmChunks + 1] = make_t(lm_am_idx_dev, lm_head_net->output_dtypes[kLmChunks + 1], st.output_shapes[kLmChunks + 1]);
    }
    return launch(lm_head_net, &in0, outs);
  }

  bool read_logits_and_argmax(int* out_token, float* out_logits_opt) {
    if (use_lm_argmax && !out_logits_opt) {
      float vals[kLmChunks];
      int32_t idxs[kLmChunks];
      if (bm_memcpy_d2s_partial(dev, vals, lm_am_val_dev, sizeof(vals)) != BM_SUCCESS) return false;
      if (bm_memcpy_d2s_partial(dev, idxs, lm_am_idx_dev, sizeof(idxs)) != BM_SUCCESS) return false;
      int best_chunk = 0;
      for (int c = 1; c < kLmChunks; ++c) {
        if (vals[c] > vals[best_chunk]) best_chunk = c;
      }
      *out_token = best_chunk * kLmChunk + idxs[best_chunk];
      return true;
    }
    if (h_logits_bf16.size() != kVocab) h_logits_bf16.resize(kVocab);
    for (int i = 0; i < kLmChunks; ++i) {
      if (bm_memcpy_d2s_partial(dev, h_logits_bf16.data() + i * kLmChunk,
                                lm_out_buf[i], kLmChunk * 2) != BM_SUCCESS) {
        return false;
      }
    }
    int best_id = 0;
    float best_val = -1e30f;
    const uint16_t* p = h_logits_bf16.data();
    if (out_logits_opt) {
      for (int i = 0; i < kVocab; ++i) {
        float v = bf16_to_f32(p[i]);
        out_logits_opt[i] = v;
        if (v > best_val) {
          best_val = v;
          best_id = i;
        }
      }
    } else {
      for (int i = 0; i < kVocab; ++i) {
        float v = bf16_to_f32(p[i]);
        if (v > best_val) {
          best_val = v;
          best_id = i;
        }
      }
    }
    *out_token = best_id;
    return true;
  }

  // Run qsa_group_{s} on 4 consecutive tokens (hidden_4x2048 f32, cos_4x64 f32, sin_4x64 f32)
  bool run_qsa_group(int s, const float* hidden4, const float* cos4, const float* sin4,
                     float* queries_4x4x128, float* comp_key_128) {
    if (bm_memcpy_s2d_partial(dev, qsa_hidden_dev, const_cast<float*>(hidden4), 4 * kHidden * 4) != BM_SUCCESS) return false;
    if (bm_memcpy_s2d_partial(dev, qsa_cos_dev, const_cast<float*>(cos4), 4 * kRopeDim * 4) != BM_SUCCESS) return false;
    if (bm_memcpy_s2d_partial(dev, qsa_sin_dev, const_cast<float*>(sin4), 4 * kRopeDim * 4) != BM_SUCCESS) return false;
    const auto* net = qsa_group_net[s];
    const auto& st = net->stages[0];
    bm_tensor_t ins[3] = {
        make_t(qsa_hidden_dev, net->input_dtypes[0], st.input_shapes[0]),
        make_t(qsa_cos_dev, net->input_dtypes[1], st.input_shapes[1]),
        make_t(qsa_sin_dev, net->input_dtypes[2], st.input_shapes[2]),
    };
    bm_tensor_t outs[2] = {
        make_t(qsa_queries_dev, net->output_dtypes[0], st.output_shapes[0]),
        make_t(qsa_comp_out_dev, net->output_dtypes[1], st.output_shapes[1]),
    };
    if (!launch(net, ins, outs) || bm_thread_sync(dev) != BM_SUCCESS) return false;
    if (queries_4x4x128) {
      if (bm_memcpy_d2s_partial(dev, queries_4x4x128, qsa_queries_dev, 4 * 4 * 128 * 4) != BM_SUCCESS) return false;
    }
    if (comp_key_128) {
      if (bm_memcpy_d2s_partial(dev, comp_key_128, qsa_comp_out_dev, 128 * 4) != BM_SUCCESS) return false;
    }
    return true;
  }

  bool run_qsa_select(int s, const float* query_4x128, int count, int32_t* out_indices) {
    const int complete = count / kQsaGroup;
    if (complete < 0 || complete > qsa_max_groups ||
        size_t(complete) * 128 > qsa_compressed[s].size()) {
      return false;
    }
    float fcnt = static_cast<float>(count);
    if (bm_memcpy_s2d_partial(dev, qsa_sel_q_dev, const_cast<float*>(query_4x128), 4 * 128 * 4) != BM_SUCCESS) return false;
    if (complete > 0) {
      if (bm_memcpy_s2d_partial(dev, qsa_sel_k_dev, qsa_compressed[s].data(),
                                static_cast<unsigned int>(size_t(complete) * 128 * 4)) != BM_SUCCESS) {
        return false;
      }
    }
    if (bm_memcpy_s2d_partial(dev, qsa_sel_cnt_dev, &fcnt, 4) != BM_SUCCESS) return false;
    const auto* net = qsa_select_net;
    const auto& st = net->stages[0];
    bm_tensor_t ins[3] = {
        make_t(qsa_sel_q_dev, net->input_dtypes[0], st.input_shapes[0]),
        make_t(qsa_sel_k_dev, net->input_dtypes[1], st.input_shapes[1]),
        make_t(qsa_sel_cnt_dev, net->input_dtypes[2], st.input_shapes[2]),
    };
    bm_tensor_t out0 = make_t(qsa_sel_idx_dev, net->output_dtypes[0], st.output_shapes[0]);
    if (!launch(net, ins, &out0) || bm_thread_sync(dev) != BM_SUCCESS) return false;
    return bm_memcpy_d2s_partial(dev, out_indices, qsa_sel_idx_dev, kQsaSelectOut * 4) == BM_SUCCESS;
  }

  // Lazily compress all completed 4-token groups [qsa_groups_done .. cur_len/4) and compact mixed/cos/sin history
  // so only the active partial group (< 4 tokens) remains in Host RAM.
  bool ensure_qsa_compressed_upto(int cur_len) {
    const int target_groups = cur_len / kQsaGroup;
    if (qsa_groups_done >= target_groups) return true;
    if (target_groups > qsa_max_groups) return false;
    for (int s = 0; s < kNumStages; ++s) {
      if (qsa_compressed[s].size() < size_t(target_groups) * 128) {
        qsa_compressed[s].resize(size_t(target_groups) * 128, 0.0f);
      }
    }
    std::vector<float> h4(4 * kHidden);
    for (int g = qsa_groups_done; g < target_groups; ++g) {
      const int local_t0 = g * kQsaGroup - hist_base;
      if (local_t0 < 0 || size_t(local_t0 + kQsaGroup) * kRopeDim > cos_hist.size()) return false;
      const float* c4 = cos_hist.data() + size_t(local_t0) * kRopeDim;
      const float* s4 = sin_hist.data() + size_t(local_t0) * kRopeDim;
      for (int s = 0; s < kNumStages; ++s) {
        if (size_t(local_t0 + kQsaGroup) * kHidden > mixed_hist[s].size()) return false;
        const uint16_t* src = mixed_hist[s].data() + size_t(local_t0) * kHidden;
        for (int i = 0; i < 4 * kHidden; ++i) h4[i] = bf16_to_f32(src[i]);
        if (!run_qsa_group(s, h4.data(), c4, s4, nullptr, qsa_compressed[s].data() + size_t(g) * 128)) {
          return false;
        }
      }
    }
    const int drop_rows = target_groups * kQsaGroup - hist_base;
    if (drop_rows > 0) {
      cos_hist.erase(cos_hist.begin(), cos_hist.begin() + ptrdiff_t(size_t(drop_rows) * kRopeDim));
      sin_hist.erase(sin_hist.begin(), sin_hist.begin() + ptrdiff_t(size_t(drop_rows) * kRopeDim));
      for (int s = 0; s < kNumStages; ++s) {
        mixed_hist[s].erase(mixed_hist[s].begin(), mixed_hist[s].begin() + ptrdiff_t(size_t(drop_rows) * kHidden));
      }
      hist_base = target_groups * kQsaGroup;
    }
    qsa_groups_done = target_groups;
    return true;
  }

  // Fast single-token text decode path (count == 1, patch < 0, length < 2051):
  // On 61-net quad4 BModels: zero host-TPU roundtrips (150B S2D -> Burst1[9] sync -> Burst2[9] sync -> 32B D2S)!
  bool decode_one_fast(int32_t tok, int* out_next, float* out_logits) {
    const int pos = length;
    const int st_idx = pick_stage_idx(0, pos);
    const int win = stage_wins[0][st_idx];

    const uint16_t bf_zero = f32_to_bf16(0.0f);
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);
    std::vector<uint16_t> h_mask(win + 1, bf_neg);
    for (int i = 0; i < pos; ++i) h_mask[i] = bf_zero;
    h_mask[win] = bf_zero;

    if (use_ple_quad && embed_is_bf16_tiled && decode_prep_is_rope && ple_ids_two_stage) {
      if (position < 0 || position >= capacity) return false;
      int32_t cur_pos_id = position;
      int32_t ple_win1[3] = {tok, ple_prev[1], ple_prev[0]};
      if (tok == eos_id) {
        ple_prev[0] = eos_id;
        ple_prev[1] = eos_id;
      } else {
        ple_prev[0] = ple_prev[1];
        ple_prev[1] = tok;
      }
      position += 1;

      if (bm_memcpy_s2d_partial(dev, pos_i32_dev, &cur_pos_id, 4) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, tok_ids_dev, &tok, 4) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, ple_win_dev, ple_win1, 3 * 4) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, dec_mask_bf16, h_mask.data(), (win + 1) * 2) != BM_SUCCESS) return false;

      // Burst 1 (9x 4-core launches <= 16-slot hwq): decode_prep, embed, ple_ids, ple_quad_0..3, stage_0, stage_1
      bm_device_mem_t cos_h_m = view_mem(dev_cos_hist, size_t(pos) * 4096, kRopeDim * 4);
      bm_device_mem_t sin_h_m = view_mem(dev_sin_hist, size_t(pos) * 4096, kRopeDim * 4);
      if (!launch_decode_rope_prep(pos_i32_dev, dec_cos_bf16, dec_sin_bf16, cos_h_m, sin_h_m)) return false;
      {
        const auto& st = embed_net->stages[0];
        bm_tensor_t in0 = make_t(tok_ids_dev, embed_net->input_dtypes[0], st.input_shapes[0]);
        bm_tensor_t out0 = make_t(res_buf[0], embed_net->output_dtypes[0], st.output_shapes[0]);
        if (!launch(embed_net, &in0, &out0)) return false;
      }
      {
        const auto& st = ple_ids_net->stages[0];
        bm_tensor_t in0 = make_t(ple_win_dev, ple_ids_net->input_dtypes[0], st.input_shapes[0]);
        bm_tensor_t out0 = make_t(ple_ids_out_dev, ple_ids_net->output_dtypes[0], st.output_shapes[0]);
        if (!launch(ple_ids_net, &in0, &out0)) return false;
      }
      if (!launch_ple_quad_stage(0, dec_ple_bf16)) return false;

      const int cb_in = conv_bank;
      const int cb_out = 1 - conv_bank;
      const int pb_in = ple_bank;
      const int pb_out = 1 - ple_bank;
      for (int s = 0; s < kNumStages; ++s) {
        bm_device_mem_t mx_m = view_mem(dev_mixed_hist[s], size_t(pos) * kHidden * 2, kHidden * 2);
        if (!launch_stage(s, st_idx, pos,
                          res_buf[s & 1], res_buf[(s + 1) & 1],
                          dec_cos_bf16, dec_sin_bf16, dec_mask_bf16,
                          mx_m, dec_ple_bf16,
                          cb_in, cb_out, pb_in, pb_out)) {
          return false;
        }
        if (s == 1 && bm_thread_sync(dev) != BM_SUCCESS) return false;
      }
      // Burst 2 (9x 4-core launches): stage_2..9 + lm_head
      if (!launch_lm_head(res_buf[kNumStages & 1])) return false;
      if (bm_thread_sync(dev) != BM_SUCCESS) return false;

      conv_bank = cb_out;
      ple_bank = pb_out;
      length += 1;
      return read_logits_and_argmax(out_next, out_logits);
    }

    // Legacy 73-net head16 single-token decode path
    if (!ensure_host_hist_synced()) return false;
    int32_t tok8[8] = {tok, 0, 0, 0, 0, 0, 0, 0};
    int32_t ple_win[8 * 3];
    for (int i = 0; i < 8 * 3; ++i) ple_win[i] = eos_id;
    ple_win[0] = tok;
    ple_win[1] = ple_prev[1];
    ple_win[2] = ple_prev[0];
    if (tok == eos_id) {
      ple_prev[0] = eos_id;
      ple_prev[1] = eos_id;
    } else {
      ple_prev[0] = ple_prev[1];
      ple_prev[1] = tok;
    }

    if (bm_memcpy_s2d_partial(dev, tok_ids_dev, tok8, 8 * 4) != BM_SUCCESS) return false;
    if (bm_memcpy_s2d_partial(dev, ple_win_dev, ple_win, 8 * 3 * 4) != BM_SUCCESS) return false;
    if (bm_memcpy_s2d_partial(dev, dec_mask_bf16, h_mask.data(), (win + 1) * 2) != BM_SUCCESS) return false;

    if (!launch_text_pos(static_cast<float>(position), -1.0f) || bm_thread_sync(dev) != BM_SUCCESS) return false;
    {
      const auto& st = embed_net->stages[0];
      bm_tensor_t in0 = make_t(tok_ids_dev, embed_net->input_dtypes[0], st.input_shapes[0]);
      bm_tensor_t out0 = make_t(embed_out_dev, embed_net->output_dtypes[0], st.output_shapes[0]);
      if (!launch(embed_net, &in0, &out0) || bm_thread_sync(dev) != BM_SUCCESS) return false;
    }
    {
      const auto& st = ple_ids_net->stages[0];
      bm_tensor_t in0 = make_t(ple_win_dev, ple_ids_net->input_dtypes[0], st.input_shapes[0]);
      bm_tensor_t out0 = make_t(ple_ids_out_dev, ple_ids_net->output_dtypes[0], st.output_shapes[0]);
      if (!launch(ple_ids_net, &in0, &out0) || bm_thread_sync(dev) != BM_SUCCESS) return false;
    }

    int32_t ids_16x8[16 * 8];
    int32_t next_cur = 0;
    float h_cos[kRopeDim], h_sin[kRopeDim];
    if (bm_memcpy_d2s_partial(dev, ids_16x8, ple_ids_out_dev, 16 * 8 * 4) != BM_SUCCESS) return false;
    if (bm_memcpy_d2s_partial(dev, &next_cur, pos_next_dev, 4) != BM_SUCCESS) return false;
    if (bm_memcpy_d2s_partial(dev, h_cos, pos_cos_dev, kRopeDim * 4) != BM_SUCCESS) return false;
    if (bm_memcpy_d2s_partial(dev, h_sin, pos_sin_dev, kRopeDim * 4) != BM_SUCCESS) return false;
    position = next_cur;
    cos_hist.insert(cos_hist.end(), h_cos, h_cos + kRopeDim);
    sin_hist.insert(sin_hist.end(), h_sin, h_sin + kRopeDim);

    if (!launch_ple_after_ids_d2s(ids_16x8)) return false;
    if (bm_thread_sync(dev) != BM_SUCCESS) return false;
    {
      float f_emb[kHidden], f_lex[kHidden];
      uint16_t h_res0[kResDim], h_ple0[kHidden], h_c[kRopeDim], h_s[kRopeDim];
      if (bm_memcpy_d2s_partial(dev, f_emb, embed_out_dev, kHidden * 4) != BM_SUCCESS) return false;
      if (bm_memcpy_d2s_partial(dev, f_lex, ple_lex_out_dev, kHidden * 4) != BM_SUCCESS) return false;
      for (int k = 0; k < kHidden; ++k) {
        uint16_t v = f32_to_bf16(f_emb[k]);
        h_res0[k] = h_res0[k + kHidden] = h_res0[k + 2 * kHidden] = h_res0[k + 3 * kHidden] = v;
        h_ple0[k] = f32_to_bf16(f_lex[k]);
      }
      for (int k = 0; k < kRopeDim; ++k) {
        h_c[k] = f32_to_bf16(h_cos[k]);
        h_s[k] = f32_to_bf16(h_sin[k]);
      }
      if (bm_memcpy_s2d_partial(dev, res_buf[0], h_res0, kResDim * 2) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, dec_ple_bf16, h_ple0, kHidden * 2) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, dec_cos_bf16, h_c, kRopeDim * 2) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, dec_sin_bf16, h_s, kRopeDim * 2) != BM_SUCCESS) return false;
    }

    const int cb_in = conv_bank;
    const int cb_out = 1 - conv_bank;
    const int pb_in = ple_bank;
    const int pb_out = 1 - ple_bank;
    for (int s = 0; s < kNumStages; ++s) {
      if (!launch_stage(s, st_idx, pos,
                        res_buf[s & 1], res_buf[(s + 1) & 1],
                        dec_cos_bf16, dec_sin_bf16, dec_mask_bf16,
                        mixed_one_buf[s], dec_ple_bf16,
                        cb_in, cb_out, pb_in, pb_out)) {
        return false;
      }
      if (s == 4 && bm_thread_sync(dev) != BM_SUCCESS) return false;
    }
    if (!launch_lm_head(res_buf[kNumStages & 1])) return false;
    if (bm_thread_sync(dev) != BM_SUCCESS) return false;

    conv_bank = cb_out;
    ple_bank = pb_out;
    length += 1;

    uint16_t tmp_mx[kHidden];
    for (int s = 0; s < kNumStages; ++s) {
      if (bm_memcpy_d2s_partial(dev, tmp_mx, mixed_one_buf[s], kHidden * 2) != BM_SUCCESS) return false;
      mixed_hist[s].insert(mixed_hist[s].end(), tmp_mx, tmp_mx + kHidden);
    }
    host_hist_synced = length;

    return read_logits_and_argmax(out_next, out_logits);
  }

  // Pipelined multi-token prefill for tokens all at pos < 2051 (text or VLM!).
  bool prefill_chunk_causal(const int32_t* token_ids, int count,
                            const int32_t* patches, const float* image_embeds, int num_image_embeds, int* img_cursor,
                            bool compute_logits, int* out_next, float* out_logits) {
    const bool fast_front = (use_ple_quad && embed_is_bf16_tiled && ple_ids_two_stage);
    int done = 0;
    while (done < count) {
      int n = std::min(count - done, pf_cap);
      bool is_last_chunk = (done + n == count);
      bool all_text = true;
      if (patches) {
        for (int i = 0; i < n; ++i) {
          if (patches[done + i] >= 0) {
            all_text = false;
            break;
          }
        }
      }
      const bool dev_only_hist = (fast_front && decode_prep_is_rope && all_text);
      if (!dev_only_hist) {
        if (!ensure_host_hist_synced()) return false;
      }

      const uint16_t bf_zero = f32_to_bf16(0.0f);
      std::vector<uint16_t> h_masks(size_t(n) * kMaskStrideElems, f32_to_bf16(-10000.0f));
      for (int i = 0; i < n; ++i) {
        int cur_pos = length + i;
        int st_idx = pick_stage_idx(0, cur_pos);
        int win = stage_wins[0][st_idx];
        uint16_t* mrow = h_masks.data() + size_t(i) * kMaskStrideElems;
        for (int k = 0; k < cur_pos; ++k) mrow[k] = bf_zero;
        mrow[win] = bf_zero;
      }
      if (bm_memcpy_s2d_partial(dev, pf_mask_buf, h_masks.data(), static_cast<unsigned int>(size_t(n) * kMaskStrideElems * 2)) != BM_SUCCESS) return false;

      // 1a) Embed + PLE in batches of 8 on TPU
      if (fast_front) {
        for (int off = 0; off < n; off += 8) {
          int b = std::min(8, n - off);
          int32_t tok8[8] = {0, 0, 0, 0, 0, 0, 0, 0};
          int32_t ple_win[8 * 3];
          for (int i = 0; i < 8 * 3; ++i) ple_win[i] = eos_id;
          for (int j = 0; j < b; ++j) {
            int32_t t = token_ids[done + off + j];
            tok8[j] = t;
            ple_win[j * 3 + 0] = t;
            ple_win[j * 3 + 1] = ple_prev[1];
            ple_win[j * 3 + 2] = ple_prev[0];
            if (t == eos_id) {
              ple_prev[0] = eos_id;
              ple_prev[1] = eos_id;
            } else {
              ple_prev[0] = ple_prev[1];
              ple_prev[1] = t;
            }
          }
          if (bm_memcpy_s2d_partial(dev, tok_ids_dev, tok8, 8 * 4) != BM_SUCCESS) return false;
          if (bm_memcpy_s2d_partial(dev, ple_win_dev, ple_win, 8 * 3 * 4) != BM_SUCCESS) return false;
          // 6x 4-core launches directly into pf_res_buf and pf_ple_buf (allocated with +8 row tail padding!)
          {
            const auto& st = embed_net->stages[1];
            bm_tensor_t in0 = make_t(tok_ids_dev, embed_net->input_dtypes[0], st.input_shapes[0]);
            bm_device_mem_t out_m = view_mem(pf_res_buf, size_t(off) * kResDim * 2, 8 * kResDim * 2);
            bm_tensor_t out0 = make_t(out_m, embed_net->output_dtypes[0], st.output_shapes[0]);
            if (!launch(embed_net, &in0, &out0)) return false;
          }
          {
            const auto& st = ple_ids_net->stages[1];
            bm_tensor_t in0 = make_t(ple_win_dev, ple_ids_net->input_dtypes[0], st.input_shapes[0]);
            bm_tensor_t out0 = make_t(ple_ids_out_dev, ple_ids_net->output_dtypes[0], st.output_shapes[0]);
            if (!launch(ple_ids_net, &in0, &out0)) return false;
          }
          bm_device_mem_t ple_dst = view_mem(pf_ple_buf, size_t(off) * kHidden * 2, 8 * kHidden * 2);
          if (!launch_ple_quad_stage(1, ple_dst)) return false;
          if (bm_thread_sync(dev) != BM_SUCCESS) return false;
        }
        // Overwrite VLM image token rows in pf_res_buf if any patch >= 0
        if (!all_text) {
          uint16_t h_row[kResDim];
          for (int i = 0; i < n; ++i) {
            if (patches[done + i] >= 0) {
              if (!image_embeds || *img_cursor >= num_image_embeds) return false;
              const float* row_f = image_embeds + size_t((*img_cursor)++) * kHidden;
              for (int k = 0; k < kHidden; ++k) {
                uint16_t v = f32_to_bf16(row_f[k]);
                h_row[k] = h_row[k + kHidden] = h_row[k + 2 * kHidden] = h_row[k + 3 * kHidden] = v;
              }
              bm_device_mem_t dst_m = view_mem(pf_res_buf, size_t(i) * kResDim * 2, kResDim * 2);
              if (bm_memcpy_s2d_partial(dev, dst_m, h_row, kResDim * 2) != BM_SUCCESS) return false;
            }
          }
        }
      } else {
        std::vector<uint16_t> h_res(size_t(n) * kResDim);
        std::vector<uint16_t> h_ple(size_t(n) * kHidden);
        std::vector<float> f_emb(8 * kHidden);
        std::vector<float> f_lex(8 * kHidden);
        int32_t ids_16x8[16 * 8];
        for (int off = 0; off < n; off += 8) {
          int b = std::min(8, n - off);
          int32_t tok8[8] = {0, 0, 0, 0, 0, 0, 0, 0};
          int32_t ple_win[8 * 3];
          for (int i = 0; i < 8 * 3; ++i) ple_win[i] = eos_id;
          for (int j = 0; j < b; ++j) {
            int32_t t = token_ids[done + off + j];
            tok8[j] = t;
            ple_win[j * 3 + 0] = t;
            ple_win[j * 3 + 1] = ple_prev[1];
            ple_win[j * 3 + 2] = ple_prev[0];
            if (t == eos_id) {
              ple_prev[0] = eos_id;
              ple_prev[1] = eos_id;
            } else {
              ple_prev[0] = ple_prev[1];
              ple_prev[1] = t;
            }
          }
          if (bm_memcpy_s2d_partial(dev, tok_ids_dev, tok8, 8 * 4) != BM_SUCCESS) return false;
          if (bm_memcpy_s2d_partial(dev, ple_win_dev, ple_win, 8 * 3 * 4) != BM_SUCCESS) return false;
          {
            const auto& st = embed_net->stages[0];
            bm_tensor_t in0 = make_t(tok_ids_dev, embed_net->input_dtypes[0], st.input_shapes[0]);
            bm_tensor_t out0 = make_t(embed_out_dev, embed_net->output_dtypes[0], st.output_shapes[0]);
            if (!launch(embed_net, &in0, &out0) || bm_thread_sync(dev) != BM_SUCCESS) return false;
          }
          {
            const auto& st = ple_ids_net->stages[0];
            bm_tensor_t in0 = make_t(ple_win_dev, ple_ids_net->input_dtypes[0], st.input_shapes[0]);
            bm_tensor_t out0 = make_t(ple_ids_out_dev, ple_ids_net->output_dtypes[0], st.output_shapes[0]);
            if (!launch(ple_ids_net, &in0, &out0) || bm_thread_sync(dev) != BM_SUCCESS) return false;
          }
          if (bm_memcpy_d2s_partial(dev, ids_16x8, ple_ids_out_dev, 16 * 8 * 4) != BM_SUCCESS) return false;
          if (!launch_ple_after_ids_d2s(ids_16x8)) return false;
          if (bm_memcpy_d2s_partial(dev, f_emb.data(), embed_out_dev, b * kHidden * 4) != BM_SUCCESS) return false;
          if (bm_memcpy_d2s_partial(dev, f_lex.data(), ple_lex_out_dev, b * kHidden * 4) != BM_SUCCESS) return false;

          for (int j = 0; j < b; ++j) {
            int idx = off + j;
            const float* row_f = f_emb.data() + j * kHidden;
            if (patches && patches[done + idx] >= 0) {
              if (!image_embeds || *img_cursor >= num_image_embeds) return false;
              row_f = image_embeds + size_t((*img_cursor)++) * kHidden;
            }
            uint16_t* dst_r = h_res.data() + size_t(idx) * kResDim;
            for (int k = 0; k < kHidden; ++k) {
              uint16_t v = f32_to_bf16(row_f[k]);
              dst_r[k] = v;
              dst_r[k + kHidden] = v;
              dst_r[k + 2 * kHidden] = v;
              dst_r[k + 3 * kHidden] = v;
            }
            const float* lex_f = f_lex.data() + j * kHidden;
            uint16_t* dst_p = h_ple.data() + size_t(idx) * kHidden;
            for (int k = 0; k < kHidden; ++k) dst_p[k] = f32_to_bf16(lex_f[k]);
          }
        }
        if (bm_memcpy_s2d_partial(dev, pf_res_buf, h_res.data(), static_cast<unsigned int>(size_t(n) * kResDim * 2)) != BM_SUCCESS) return false;
        if (bm_memcpy_s2d_partial(dev, pf_ple_buf, h_ple.data(), static_cast<unsigned int>(size_t(n) * kHidden * 2)) != BM_SUCCESS) return false;
      }

      // 1b) M-RoPE positions on TPU
      if (dev_only_hist) {
        if (position < 0 || position + n > capacity) return false;
        std::vector<int32_t> h_pos(size_t(n) * 1024, 0);  // 4KB stride per entry
        for (int i = 0; i < n; ++i) h_pos[size_t(i) * 1024] = position + i;
        if (bm_memcpy_s2d_partial(dev, pf_pos_cur_buf, h_pos.data(), static_cast<unsigned int>(size_t(n) * 4096)) != BM_SUCCESS) return false;
        for (int i = 0; i < n; ++i) {
          bm_device_mem_t pos_m = view_mem(pf_pos_cur_buf, size_t(i) * 4096, 4);
          bm_device_mem_t cos_m = view_mem(pf_cos_buf, size_t(i) * kRopeStrideElems * 2, kRopeDim * 2);
          bm_device_mem_t sin_m = view_mem(pf_sin_buf, size_t(i) * kRopeStrideElems * 2, kRopeDim * 2);
          bm_device_mem_t cos_h_m = view_mem(dev_cos_hist, size_t(length + i) * 4096, kRopeDim * 4);
          bm_device_mem_t sin_h_m = view_mem(dev_sin_hist, size_t(length + i) * 4096, kRopeDim * 4);
          if (!launch_decode_rope_prep(pos_m, cos_m, sin_m, cos_h_m, sin_h_m)) return false;
          if ((i % 12 == 11 || i + 1 == n) && bm_thread_sync(dev) != BM_SUCCESS) return false;
        }
        position += n;
      } else {
        std::vector<uint16_t> h_cos(size_t(n) * kRopeStrideElems, 0);
        std::vector<uint16_t> h_sin(size_t(n) * kRopeStrideElems, 0);
        float c_tmp[kRopeDim], s_tmp[kRopeDim];
        int32_t next_cur = position;
        for (int i = 0; i < n; ++i) {
          int patch = patches ? patches[done + i] : -1;
          if (!launch_text_pos(static_cast<float>(position), static_cast<float>(patch))) return false;
          if (bm_thread_sync(dev) != BM_SUCCESS) return false;
          if (bm_memcpy_d2s_partial(dev, c_tmp, pos_cos_dev, kRopeDim * 4) != BM_SUCCESS) return false;
          if (bm_memcpy_d2s_partial(dev, s_tmp, pos_sin_dev, kRopeDim * 4) != BM_SUCCESS) return false;
          if (bm_memcpy_d2s_partial(dev, &next_cur, pos_next_dev, 4) != BM_SUCCESS) return false;
          position = next_cur;
          cos_hist.insert(cos_hist.end(), c_tmp, c_tmp + kRopeDim);
          sin_hist.insert(sin_hist.end(), s_tmp, s_tmp + kRopeDim);
          for (int k = 0; k < kRopeDim; ++k) {
            h_cos[size_t(i) * kRopeStrideElems + k] = f32_to_bf16(c_tmp[k]);
            h_sin[size_t(i) * kRopeStrideElems + k] = f32_to_bf16(s_tmp[k]);
          }
        }
        if (bm_memcpy_s2d_partial(dev, pf_cos_buf, h_cos.data(), static_cast<unsigned int>(size_t(n) * kRopeStrideElems * 2)) != BM_SUCCESS) return false;
        if (bm_memcpy_s2d_partial(dev, pf_sin_buf, h_sin.data(), static_cast<unsigned int>(size_t(n) * kRopeStrideElems * 2)) != BM_SUCCESS) return false;
      }

      // 3) Run n tokens through 10 fused stages (+ lm_head on final token); 10 or 11 launches <= 16-slot hwq!
      for (int i = 0; i < n; ++i) {
        const int cur_pos = length + i;
        const int st_idx = pick_stage_idx(0, cur_pos);
        const int win = stage_wins[0][st_idx];
        const int cb_in = conv_bank;
        const int cb_out = 1 - conv_bank;
        const int pb_in = ple_bank;
        const int pb_out = 1 - ple_bank;

        bm_device_mem_t r_in0 = view_mem(pf_res_buf, size_t(i) * kResDim * 2, kResDim * 2);
        bm_device_mem_t ple_m = view_mem(pf_ple_buf, size_t(i) * kHidden * 2, kHidden * 2);
        bm_device_mem_t cos_m = view_mem(pf_cos_buf, size_t(i) * kRopeStrideElems * 2, kRopeDim * 2);
        bm_device_mem_t sin_m = view_mem(pf_sin_buf, size_t(i) * kRopeStrideElems * 2, kRopeDim * 2);
        bm_device_mem_t msk_m = view_mem(pf_mask_buf, size_t(i) * kMaskStrideElems * 2, (win + 1) * 2);

        for (int s = 0; s < kNumStages; ++s) {
          bm_device_mem_t in_r = (s == 0) ? r_in0 : res_buf[s & 1];
          bm_device_mem_t out_r = res_buf[(s + 1) & 1];
          bm_device_mem_t mx_m = dev_only_hist
              ? view_mem(dev_mixed_hist[s], size_t(cur_pos) * kHidden * 2, kHidden * 2)
              : view_mem(pf_mixed_buf[s], size_t(i) * kHidden * 2, kHidden * 2);
          if (!launch_stage(s, st_idx, cur_pos, in_r, out_r, cos_m, sin_m, msk_m, mx_m, ple_m,
                            cb_in, cb_out, pb_in, pb_out)) {
            return false;
          }
        }
        conv_bank = cb_out;
        ple_bank = pb_out;
        if (is_last_chunk && compute_logits && i + 1 == n) {
          if (!launch_lm_head(res_buf[kNumStages & 1])) return false;
        }
        if (bm_thread_sync(dev) != BM_SUCCESS) return false;
      }

      length += n;
      if (!dev_only_hist) {
        std::vector<uint16_t> tmp_mx(size_t(n) * kHidden);
        for (int s = 0; s < kNumStages; ++s) {
          if (bm_memcpy_d2s_partial(dev, tmp_mx.data(), pf_mixed_buf[s], static_cast<unsigned int>(size_t(n) * kHidden * 2)) != BM_SUCCESS) return false;
          mixed_hist[s].insert(mixed_hist[s].end(), tmp_mx.begin(), tmp_mx.end());
        }
        host_hist_synced = length;
      }

      done += n;
    }

    if (compute_logits) {
      return read_logits_and_argmax(out_next, out_logits);
    }
    return true;
  }

  // Exact TPU QSA token step for pos >= 2051 up to capacity - 1 (131071):
  // Uses Host-RAM 128K KV archive + compact Gather S2D into max_stage_win (2304) device KV buffer.
  bool step_one_qsa(int32_t tok, int patch, const float* img_embed_opt,
                    bool compute_logits, int* out_next, float* out_logits) {
    const int pos = length;
    if (pos < kQsaExactThreshold || pos >= capacity) return false;
    if (position < 0 || position >= capacity) return false;
    if (!ensure_host_kv_archived()) return false;
    if (!ensure_host_hist_synced()) return false;
    if (!ensure_qsa_compressed_upto(pos)) return false;

    // 1) Embed + PLE + M-RoPE on TPU
    if (!launch_text_pos(static_cast<float>(position), static_cast<float>(patch)) || bm_thread_sync(dev) != BM_SUCCESS) return false;
    int32_t next_cur = position;
    float h_cos[kRopeDim], h_sin[kRopeDim];
    if (bm_memcpy_d2s_partial(dev, &next_cur, pos_next_dev, 4) != BM_SUCCESS) return false;
    if (bm_memcpy_d2s_partial(dev, h_cos, pos_cos_dev, kRopeDim * 4) != BM_SUCCESS) return false;
    if (bm_memcpy_d2s_partial(dev, h_sin, pos_sin_dev, kRopeDim * 4) != BM_SUCCESS) return false;
    position = next_cur;
    cos_hist.insert(cos_hist.end(), h_cos, h_cos + kRopeDim);
    sin_hist.insert(sin_hist.end(), h_sin, h_sin + kRopeDim);

    uint16_t h_c[kRopeDim], h_s[kRopeDim];
    for (int k = 0; k < kRopeDim; ++k) {
      h_c[k] = f32_to_bf16(h_cos[k]);
      h_s[k] = f32_to_bf16(h_sin[k]);
    }
    if (bm_memcpy_s2d_partial(dev, dec_cos_bf16, h_c, kRopeDim * 2) != BM_SUCCESS) return false;
    if (bm_memcpy_s2d_partial(dev, dec_sin_bf16, h_s, kRopeDim * 2) != BM_SUCCESS) return false;

    if (use_ple_quad && embed_is_bf16_tiled && ple_ids_two_stage) {
      int32_t ple_win1[3] = {tok, ple_prev[1], ple_prev[0]};
      if (tok == eos_id) {
        ple_prev[0] = eos_id;
        ple_prev[1] = eos_id;
      } else {
        ple_prev[0] = ple_prev[1];
        ple_prev[1] = tok;
      }
      if (bm_memcpy_s2d_partial(dev, ple_win_dev, ple_win1, 3 * 4) != BM_SUCCESS) return false;
      if (patch >= 0 && img_embed_opt) {
        uint16_t h_res0[kResDim];
        for (int k = 0; k < kHidden; ++k) {
          uint16_t v = f32_to_bf16(img_embed_opt[k]);
          h_res0[k] = h_res0[k + kHidden] = h_res0[k + 2 * kHidden] = h_res0[k + 3 * kHidden] = v;
        }
        if (bm_memcpy_s2d_partial(dev, res_buf[0], h_res0, kResDim * 2) != BM_SUCCESS) return false;
      } else {
        if (bm_memcpy_s2d_partial(dev, tok_ids_dev, &tok, 4) != BM_SUCCESS) return false;
        const auto& st = embed_net->stages[0];
        bm_tensor_t in0 = make_t(tok_ids_dev, embed_net->input_dtypes[0], st.input_shapes[0]);
        bm_tensor_t out0 = make_t(res_buf[0], embed_net->output_dtypes[0], st.output_shapes[0]);
        if (!launch(embed_net, &in0, &out0)) return false;
      }
      {
        const auto& st = ple_ids_net->stages[0];
        bm_tensor_t in0 = make_t(ple_win_dev, ple_ids_net->input_dtypes[0], st.input_shapes[0]);
        bm_tensor_t out0 = make_t(ple_ids_out_dev, ple_ids_net->output_dtypes[0], st.output_shapes[0]);
        if (!launch(ple_ids_net, &in0, &out0)) return false;
      }
      if (!launch_ple_quad_stage(0, dec_ple_bf16) || bm_thread_sync(dev) != BM_SUCCESS) return false;
    } else {
      int32_t tok8[8] = {tok, 0, 0, 0, 0, 0, 0, 0};
      int32_t ple_win[8 * 3];
      for (int i = 0; i < 8 * 3; ++i) ple_win[i] = eos_id;
      ple_win[0] = tok;
      ple_win[1] = ple_prev[1];
      ple_win[2] = ple_prev[0];
      if (tok == eos_id) {
        ple_prev[0] = eos_id;
        ple_prev[1] = eos_id;
      } else {
        ple_prev[0] = ple_prev[1];
        ple_prev[1] = tok;
      }
      if (bm_memcpy_s2d_partial(dev, tok_ids_dev, tok8, 8 * 4) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, ple_win_dev, ple_win, 8 * 3 * 4) != BM_SUCCESS) return false;
      {
        const auto& st = embed_net->stages[0];
        bm_tensor_t in0 = make_t(tok_ids_dev, embed_net->input_dtypes[0], st.input_shapes[0]);
        bm_tensor_t out0 = make_t(embed_out_dev, embed_net->output_dtypes[0], st.output_shapes[0]);
        if (!launch(embed_net, &in0, &out0) || bm_thread_sync(dev) != BM_SUCCESS) return false;
      }
      {
        const auto& st = ple_ids_net->stages[0];
        bm_tensor_t in0 = make_t(ple_win_dev, ple_ids_net->input_dtypes[0], st.input_shapes[0]);
        bm_tensor_t out0 = make_t(ple_ids_out_dev, ple_ids_net->output_dtypes[0], st.output_shapes[0]);
        if (!launch(ple_ids_net, &in0, &out0) || bm_thread_sync(dev) != BM_SUCCESS) return false;
      }
      int32_t ids_16x8[16 * 8];
      float f_emb[kHidden], f_lex[kHidden];
      if (bm_memcpy_d2s_partial(dev, ids_16x8, ple_ids_out_dev, 16 * 8 * 4) != BM_SUCCESS) return false;
      if (bm_memcpy_d2s_partial(dev, f_emb, embed_out_dev, kHidden * 4) != BM_SUCCESS) return false;
      if (!launch_ple_after_ids_d2s(ids_16x8) || bm_thread_sync(dev) != BM_SUCCESS) return false;
      if (bm_memcpy_d2s_partial(dev, f_lex, ple_lex_out_dev, kHidden * 4) != BM_SUCCESS) return false;

      const float* row_f = (patch >= 0 && img_embed_opt) ? img_embed_opt : f_emb;
      uint16_t h_res0[kResDim], h_ple0[kHidden];
      for (int k = 0; k < kHidden; ++k) {
        uint16_t v = f32_to_bf16(row_f[k]);
        h_res0[k] = h_res0[k + kHidden] = h_res0[k + 2 * kHidden] = h_res0[k + 3 * kHidden] = v;
        h_ple0[k] = f32_to_bf16(f_lex[k]);
      }
      if (bm_memcpy_s2d_partial(dev, res_buf[0], h_res0, kResDim * 2) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, dec_ple_bf16, h_ple0, kHidden * 2) != BM_SUCCESS) return false;
    }

    const uint16_t bf_zero = f32_to_bf16(0.0f);
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);
    // Pass 1 only extracts mixed_out (computed before attention), so use the smallest window (self-only mask).
    const int pass1_st = 0;
    const int pass1_win = stage_wins[0][pass1_st];
    std::vector<uint16_t> pass1_mask(pass1_win + 1, bf_neg);
    pass1_mask[pass1_win] = bf_zero;

    const int cb_in = conv_bank;
    const int cb_out = 1 - conv_bank;
    const int pb_in = ple_bank;
    const int pb_out = 1 - ple_bank;
    const int grp_idx = pos / kQsaGroup;
    const int grp_row = pos % kQsaGroup;
    const int grp_start = grp_idx * kQsaGroup;
    const int local_grp_start = grp_start - hist_base;
    if (local_grp_start < 0 || size_t(local_grp_start + grp_row + 1) * kRopeDim > cos_hist.size()) {
      return false;
    }

    std::vector<float> h4(4 * kHidden, 0.0f);
    std::vector<float> c4(4 * kRopeDim, 0.0f);
    std::vector<float> s4(4 * kRopeDim, 0.0f);
    for (int r = 0; r <= grp_row; ++r) {
      std::memcpy(c4.data() + r * kRopeDim, cos_hist.data() + size_t(local_grp_start + r) * kRopeDim, kRopeDim * 4);
      std::memcpy(s4.data() + r * kRopeDim, sin_hist.data() + size_t(local_grp_start + r) * kRopeDim, kRopeDim * 4);
    }

    float queries_4x4x128[4 * 4 * 128];
    float comp_key[128];
    int32_t qsa_indices[kQsaSelectOut];
    std::vector<int> selected;
    selected.reserve(kQsaSelectOut);
    std::vector<uint16_t> qsa_mask(max_stage_win + 1, bf_neg);
    if (h_gather_k.size() < size_t(max_stage_win) * kKvRowElems) {
      h_gather_k.resize(size_t(max_stage_win) * kKvRowElems);
      h_gather_v.resize(size_t(max_stage_win) * kKvRowElems);
    }
    uint16_t new_k_row[kKvRowElems];
    uint16_t new_v_row[kKvRowElems];

    for (int s = 0; s < kNumStages; ++s) {
      // Backup r0, r1, r2 of this stage before Pass 1 (since RecGDN updates rec_buf in-place!)
      for (int j = 0; j < kLinearPerStage; ++j) {
        if (bm_memcpy_d2d_byte(dev, rec_backup[j], 0, rec_buf[s * 3 + j], 0, kRecElems * 2) != BM_SUCCESS) {
          return false;
        }
      }
      if (bm_thread_sync(dev) != BM_SUCCESS) return false;
      // Pass 1: run stage_s with minimal window into scratch k_tmp_buf/v_tmp_buf to extract exact mixed_out[pos]
      if (bm_memcpy_s2d_partial(dev, dec_mask_bf16, pass1_mask.data(), (pass1_win + 1) * 2) != BM_SUCCESS) return false;
      if (!launch_stage_kv(s, pass1_st, k_tmp_buf, v_tmp_buf,
                           res_buf[s & 1], res_buf[(s + 1) & 1],
                           dec_cos_bf16, dec_sin_bf16, dec_mask_bf16,
                           mixed_one_buf[s], dec_ple_bf16,
                           cb_in, cb_out, pb_in, pb_out) ||
          bm_thread_sync(dev) != BM_SUCCESS) {
        return false;
      }
      uint16_t cur_mx[kHidden];
      if (bm_memcpy_d2s_partial(dev, cur_mx, mixed_one_buf[s], kHidden * 2) != BM_SUCCESS) return false;
      mixed_hist[s].insert(mixed_hist[s].end(), cur_mx, cur_mx + kHidden);

      // Build 4-row group hidden for qsa_group_{s}
      std::fill(h4.begin(), h4.end(), 0.0f);
      for (int r = 0; r <= grp_row; ++r) {
        const uint16_t* src = mixed_hist[s].data() + size_t(local_grp_start + r) * kHidden;
        for (int k = 0; k < kHidden; ++k) h4[r * kHidden + k] = bf16_to_f32(src[k]);
      }
      if (!run_qsa_group(s, h4.data(), c4.data(), s4.data(), queries_4x4x128, comp_key)) return false;
      if (grp_row + 1 == kQsaGroup) {
        if (grp_idx >= qsa_max_groups) return false;
        if (qsa_compressed[s].size() < size_t(grp_idx + 1) * 128) {
          qsa_compressed[s].resize(size_t(grp_idx + 1) * 128, 0.0f);
        }
        std::memcpy(qsa_compressed[s].data() + size_t(grp_idx) * 128, comp_key, 128 * 4);
      }
      if (!run_qsa_select(s, queries_4x4x128 + grp_row * 4 * 128, pos + 1, qsa_indices)) return false;

      // Compact Gather from Host-RAM 128K KV archive -> device hk_buf[s]/hv_buf[s][0..n_sel-1]
      selected.clear();
      for (int i = 0; i < kQsaSelectOut; ++i) {
        int idx = qsa_indices[i];
        if (idx >= 0 && idx < pos) selected.push_back(idx);
      }
      std::sort(selected.begin(), selected.end());
      selected.erase(std::unique(selected.begin(), selected.end()), selected.end());
      if (static_cast<int>(selected.size()) > max_stage_win) {
        selected.resize(max_stage_win);
      }
      const int n_sel = static_cast<int>(selected.size());
      for (int i = 0; i < n_sel; ++i) {
        const size_t src_off = size_t(selected[i]) * kKvRowElems;
        const size_t dst_off = size_t(i) * kKvRowElems;
        std::memcpy(h_gather_k.data() + dst_off, host_hk[s].data() + src_off, kKvRowBytes);
        std::memcpy(h_gather_v.data() + dst_off, host_hv[s].data() + src_off, kKvRowBytes);
      }
      if (n_sel > 0) {
        const unsigned int gather_bytes = static_cast<unsigned int>(size_t(n_sel) * kKvRowBytes);
        if (bm_memcpy_s2d_partial(dev, hk_buf[s], h_gather_k.data(), gather_bytes) != BM_SUCCESS) return false;
        if (bm_memcpy_s2d_partial(dev, hv_buf[s], h_gather_v.data(), gather_bytes) != BM_SUCCESS) return false;
      }

      const int pass2_st = pick_stage_idx(s, n_sel);
      const int win2 = stage_wins[s][pass2_st];
      qsa_mask.assign(win2 + 1, bf_neg);
      for (int i = 0; i < n_sel; ++i) qsa_mask[i] = bf_zero;
      qsa_mask[win2] = bf_zero;  // self

      // Restore r0, r1, r2 and run Pass 2 with exact compact QSA KV + mask!
      for (int j = 0; j < kLinearPerStage; ++j) {
        if (bm_memcpy_d2d_byte(dev, rec_buf[s * 3 + j], 0, rec_backup[j], 0, kRecElems * 2) != BM_SUCCESS) {
          return false;
        }
      }
      if (bm_thread_sync(dev) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, dec_mask_bf16, qsa_mask.data(), (win2 + 1) * 2) != BM_SUCCESS) return false;
      if (!launch_stage_kv(s, pass2_st, k_tmp_buf, v_tmp_buf,
                           res_buf[s & 1], res_buf[(s + 1) & 1],
                           dec_cos_bf16, dec_sin_bf16, dec_mask_bf16,
                           mixed_one_buf[s], dec_ple_bf16,
                           cb_in, cb_out, pb_in, pb_out) ||
          bm_thread_sync(dev) != BM_SUCCESS) {
        return false;
      }
      // Archive newly generated k_new/v_new into Host-RAM 128K KV archive
      if (bm_memcpy_d2s_partial(dev, new_k_row, k_tmp_buf, kKvRowBytes) != BM_SUCCESS) return false;
      if (bm_memcpy_d2s_partial(dev, new_v_row, v_tmp_buf, kKvRowBytes) != BM_SUCCESS) return false;
      host_hk[s].insert(host_hk[s].end(), new_k_row, new_k_row + kKvRowElems);
      host_hv[s].insert(host_hv[s].end(), new_v_row, new_v_row + kKvRowElems);
    }

    host_kv_len = pos + 1;
    if (grp_row + 1 == kQsaGroup) {
      qsa_groups_done = grp_idx + 1;
      hist_base = qsa_groups_done * kQsaGroup;
      cos_hist.clear();
      sin_hist.clear();
      for (int s = 0; s < kNumStages; ++s) mixed_hist[s].clear();
    }
    conv_bank = cb_out;
    ple_bank = pb_out;
    length += 1;
    host_hist_synced = length;

    if (compute_logits) {
      if (!launch_lm_head(res_buf[kNumStages & 1]) || bm_thread_sync(dev) != BM_SUCCESS) return false;
      return read_logits_and_argmax(out_next, out_logits);
    }
    return true;
  }

  bool append(const int32_t* token_ids, int count,
              const int32_t* patches, const float* image_embeds, int num_image_embeds,
              int* out_next, float* out_logits) {
    if (failed || !token_ids || count < 1 || length + count > capacity) return false;
    // Fast single-token text decode path
    if (count == 1 && (!patches || patches[0] < 0) && length < kQsaExactThreshold) {
      bool ok = decode_one_fast(token_ids[0], out_next, out_logits);
      if (!ok) failed = true;
      return ok;
    }

    int img_cursor = 0;
    int split_causal = std::min(count, std::max(0, kQsaExactThreshold - length));
    if (split_causal > 0) {
      bool want_logits = (split_causal == count);
      if (!prefill_chunk_causal(token_ids, split_causal, patches, image_embeds, num_image_embeds, &img_cursor,
                                want_logits, out_next, out_logits)) {
        failed = true;
        return false;
      }
    }
    for (int i = split_causal; i < count; ++i) {
      int p = patches ? patches[i] : -1;
      const float* ie = (p >= 0 && image_embeds && img_cursor < num_image_embeds)
                            ? (image_embeds + size_t(img_cursor++) * kHidden)
                            : nullptr;
      bool want_logits = (i + 1 == count);
      if (!step_one_qsa(token_ids[i], p, ie, want_logits, out_next, out_logits)) {
        failed = true;
        return false;
      }
    }
    return true;
  }

  bool run_image(const float* pixels_256x1536, float* out_64x2048) {
    if (failed || !pixels_256x1536 || !out_64x2048) return false;
    std::vector<float> norm(256 * 1536);
    std::vector<float> hid_a(256 * 1152), hid_b(256 * 1152);
    std::vector<float> vcos(256 * 72), vsin(256 * 72);
    std::vector<int32_t> rows(256);
    for (int i = 0; i < 256; ++i) rows[i] = i;

    auto launch_host = [&](const bm_net_info_t* net, void** ins, void** outs) -> bool {
      std::vector<bm_shape_t> out_shapes(net->output_num);
      bool ok = bmrt_launch_data(rt, net->name, ins, net->stages[0].input_shapes,
                                 net->input_num, outs, out_shapes.data(), net->output_num, true);
      if (!ok) failed = true;
      return ok;
    };

    {
      void* ins[1] = {const_cast<float*>(pixels_256x1536)};
      void* outs[1] = {norm.data()};
      if (!launch_host(vis_norm_net, ins, outs)) return false;
    }
    {
      void* ins[1] = {norm.data()};
      void* outs[1] = {hid_a.data()};
      if (!launch_host(vis_stem_net, ins, outs)) return false;
    }
    {
      void* ins[1] = {rows.data()};
      void* outs[2] = {vcos.data(), vsin.data()};
      if (!launch_host(vis_pos_net, ins, outs)) return false;
    }
    float* cur_in = hid_a.data();
    float* cur_out = hid_b.data();
    for (int i = 0; i < kVisionDepth; ++i) {
      void* ins[3] = {cur_in, vcos.data(), vsin.data()};
      void* outs[1] = {cur_out};
      if (!launch_host(vis_layer_net[i], ins, outs)) return false;
      std::swap(cur_in, cur_out);
    }
    {
      void* ins[1] = {cur_in};
      void* outs[1] = {out_64x2048};
      if (!launch_host(vis_merger_net, ins, outs)) return false;
    }
    return true;
  }

  // Exact binary snapshot format for KV prefix cache reuse (supports both short <= 2050 and 128K contexts)
  struct SnapHeader {
    uint32_t magic;
    int32_t length;
    int32_t position;
    int32_t ple_prev0;
    int32_t ple_prev1;
    int32_t qsa_groups_done;
    int32_t hist_base;
  };
  static constexpr uint32_t kSnapMagic = 0x51344632u;  // "Q4F2"

  static size_t snapshot_bytes_for(int len, int hbase, int qsa_groups) {
    const size_t tail_len = static_cast<size_t>(len - hbase);
    size_t sz = sizeof(SnapHeader);
    sz += size_t(kNumLinear) * kConvDim * kConvK * 2;
    sz += size_t(kNumLinear) * kRecElems * 2;
    sz += size_t(kResDim) * kPleHistCols * 2;
    sz += size_t(kNumStages) * 2 * size_t(len) * kKvRowBytes;
    sz += size_t(kNumStages) * tail_len * kHidden * 2;
    sz += tail_len * kRopeDim * 4 * 2;
    sz += size_t(kNumStages) * size_t(qsa_groups) * 128 * 4;
    return sz;
  }

  size_t snapshot_bytes() const {
    return snapshot_bytes_for(length, hist_base, qsa_groups_done);
  }

  bool save_snapshot(uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
    if (failed) return false;
    const size_t need = snapshot_bytes();
    if (out_bytes) *out_bytes = need;
    if (!dst || max_bytes < need) return false;
    if (!ensure_host_hist_synced()) return false;
    const int tail_len = length - hist_base;
    if (tail_len < 0) return false;
    uint8_t* p = dst;
    SnapHeader hdr{kSnapMagic, length, position, ple_prev[0], ple_prev[1], qsa_groups_done, hist_base};
    std::memcpy(p, &hdr, sizeof(hdr));
    p += sizeof(hdr);

    for (int i = 0; i < kNumLinear; ++i) {
      size_t b = kConvDim * kConvK * 2;
      if (bm_memcpy_d2s_partial(dev, p, conv_buf[conv_bank][i], static_cast<unsigned int>(b)) != BM_SUCCESS) return false;
      p += b;
    }
    for (int i = 0; i < kNumLinear; ++i) {
      size_t b = kRecElems * 2;
      if (bm_memcpy_d2s_partial(dev, p, rec_buf[i], static_cast<unsigned int>(b)) != BM_SUCCESS) return false;
      p += b;
    }
    {
      size_t b = kResDim * kPleHistCols * 2;
      if (bm_memcpy_d2s_partial(dev, p, ple_hist_buf[ple_bank], static_cast<unsigned int>(b)) != BM_SUCCESS) return false;
      p += b;
    }
    if (length > 0) {
      size_t kv_b = size_t(length) * kKvRowBytes;
      if (host_kv_len == length) {
        for (int s = 0; s < kNumStages; ++s) {
          std::memcpy(p, host_hk[s].data(), kv_b);
          p += kv_b;
          std::memcpy(p, host_hv[s].data(), kv_b);
          p += kv_b;
        }
      } else {
        if (length > max_stage_win) return false;
        for (int s = 0; s < kNumStages; ++s) {
          if (bm_memcpy_d2s_partial(dev, p, hk_buf[s], static_cast<unsigned int>(kv_b)) != BM_SUCCESS) return false;
          p += kv_b;
          if (bm_memcpy_d2s_partial(dev, p, hv_buf[s], static_cast<unsigned int>(kv_b)) != BM_SUCCESS) return false;
          p += kv_b;
        }
      }
      if (tail_len > 0) {
        size_t mx_b = size_t(tail_len) * kHidden * 2;
        for (int s = 0; s < kNumStages; ++s) {
          std::memcpy(p, mixed_hist[s].data(), mx_b);
          p += mx_b;
        }
        size_t cs_b = size_t(tail_len) * kRopeDim * 4;
        std::memcpy(p, cos_hist.data(), cs_b);
        p += cs_b;
        std::memcpy(p, sin_hist.data(), cs_b);
        p += cs_b;
      }
    }
    if (qsa_groups_done > 0) {
      size_t qb = size_t(qsa_groups_done) * 128 * 4;
      for (int s = 0; s < kNumStages; ++s) {
        std::memcpy(p, qsa_compressed[s].data(), qb);
        p += qb;
      }
    }
    return static_cast<size_t>(p - dst) == need;
  }

  bool restore_snapshot(const uint8_t* src, size_t bytes) {
    if (failed || !src || bytes < sizeof(SnapHeader)) return false;
    SnapHeader hdr{};
    std::memcpy(&hdr, src, sizeof(hdr));
    if (hdr.magic != kSnapMagic || hdr.length < 0 || hdr.length > capacity ||
        hdr.position < 0 || hdr.position > capacity ||
        hdr.qsa_groups_done < 0 || hdr.qsa_groups_done > qsa_max_groups ||
        hdr.hist_base < 0 || hdr.hist_base > hdr.length ||
        (hdr.hist_base != 0 && hdr.hist_base != hdr.qsa_groups_done * kQsaGroup)) {
      return false;
    }
    if (bytes != snapshot_bytes_for(hdr.length, hdr.hist_base, hdr.qsa_groups_done)) return false;

    const uint8_t* p = src + sizeof(hdr);
    for (int i = 0; i < kNumLinear; ++i) {
      size_t b = kConvDim * kConvK * 2;
      if (bm_memcpy_s2d_partial(dev, conv_buf[0][i], const_cast<uint8_t*>(p), static_cast<unsigned int>(b)) != BM_SUCCESS) {
        failed = true;
        return false;
      }
      p += b;
    }
    for (int i = 0; i < kNumLinear; ++i) {
      size_t b = kRecElems * 2;
      if (bm_memcpy_s2d_partial(dev, rec_buf[i], const_cast<uint8_t*>(p), static_cast<unsigned int>(b)) != BM_SUCCESS) {
        failed = true;
        return false;
      }
      p += b;
    }
    {
      size_t b = kResDim * kPleHistCols * 2;
      if (bm_memcpy_s2d_partial(dev, ple_hist_buf[0], const_cast<uint8_t*>(p), static_cast<unsigned int>(b)) != BM_SUCCESS) {
        failed = true;
        return false;
      }
      p += b;
    }
    // Zero working device hk/hv (bounded by max_stage_win) and load prefix either on device or in Host-RAM archive
    const size_t kv_dev_bytes = size_t(max_stage_win) * kKvRowBytes;
    std::vector<uint8_t> z(kv_dev_bytes, 0);
    for (int s = 0; s < kNumStages; ++s) {
      if (bm_memcpy_s2d_partial(dev, hk_buf[s], z.data(), static_cast<unsigned int>(kv_dev_bytes)) != BM_SUCCESS) {
        failed = true;
        return false;
      }
      if (bm_memcpy_s2d_partial(dev, hv_buf[s], z.data(), static_cast<unsigned int>(kv_dev_bytes)) != BM_SUCCESS) {
        failed = true;
        return false;
      }
      if (hdr.length > 0) {
        size_t kv_b = size_t(hdr.length) * kKvRowBytes;
        if (hdr.length <= kQsaExactThreshold) {
          host_hk[s].clear();
          host_hv[s].clear();
          if (bm_memcpy_s2d_partial(dev, hk_buf[s], const_cast<uint8_t*>(p), static_cast<unsigned int>(kv_b)) != BM_SUCCESS) {
            failed = true;
            return false;
          }
          p += kv_b;
          if (bm_memcpy_s2d_partial(dev, hv_buf[s], const_cast<uint8_t*>(p), static_cast<unsigned int>(kv_b)) != BM_SUCCESS) {
            failed = true;
            return false;
          }
          p += kv_b;
        } else {
          host_hk[s].resize(size_t(hdr.length) * kKvRowElems);
          std::memcpy(host_hk[s].data(), p, kv_b);
          p += kv_b;
          host_hv[s].resize(size_t(hdr.length) * kKvRowElems);
          std::memcpy(host_hv[s].data(), p, kv_b);
          p += kv_b;
        }
      } else {
        host_hk[s].clear();
        host_hv[s].clear();
      }
    }
    host_kv_len = (hdr.length > kQsaExactThreshold) ? hdr.length : 0;
    length = hdr.length;
    position = hdr.position;
    ple_prev[0] = hdr.ple_prev0;
    ple_prev[1] = hdr.ple_prev1;
    qsa_groups_done = hdr.qsa_groups_done;
    hist_base = hdr.hist_base;
    conv_bank = 0;
    ple_bank = 0;
    host_hist_synced = length;
    const int tail_len = length - hist_base;
    for (int s = 0; s < kNumStages; ++s) {
      mixed_hist[s].resize(size_t(tail_len) * kHidden);
      if (tail_len > 0) {
        size_t mx_b = size_t(tail_len) * kHidden * 2;
        std::memcpy(mixed_hist[s].data(), p, mx_b);
        p += mx_b;
      }
    }
    cos_hist.resize(size_t(tail_len) * kRopeDim);
    sin_hist.resize(size_t(tail_len) * kRopeDim);
    if (tail_len > 0) {
      size_t cs_b = size_t(tail_len) * kRopeDim * 4;
      std::memcpy(cos_hist.data(), p, cs_b);
      p += cs_b;
      std::memcpy(sin_hist.data(), p, cs_b);
      p += cs_b;
    }
    for (int s = 0; s < kNumStages; ++s) {
      qsa_compressed[s].resize(size_t(qsa_groups_done) * 128);
      if (qsa_groups_done > 0) {
        size_t qb = size_t(qsa_groups_done) * 128 * 4;
        std::memcpy(qsa_compressed[s].data(), p, qb);
        p += qb;
      }
    }
    if (!zero_mem(qsa_sel_k_dev, size_t(qsa_max_groups) * 128 * 4)) {
      failed = true;
      return false;
    }
    return true;
  }
};

}  // namespace

extern "C" {

void* cv_q4f_open(const char* path, int dev_id, int eos_id, int capacity) {
  std::unique_ptr<FastEngine> e(new (std::nothrow) FastEngine);
  if (!e || !path || capacity < 64 || capacity > kMaxCapacity) return nullptr;
  e->eos_id = eos_id;
  e->capacity = capacity;
  e->trace = (std::getenv("CV84X6_Q4F_TRACE") != nullptr && std::getenv("CV84X6_Q4F_TRACE")[0] == '1');
  e->sync_each = (std::getenv("CV84X6_Q4F_SYNC_STEP") != nullptr && std::getenv("CV84X6_Q4F_SYNC_STEP")[0] == '1');
  if (bm_dev_request(&e->dev, dev_id) != BM_SUCCESS) return nullptr;
  e->rt = bmrt_create(e->dev);
  if (!e->rt) return nullptr;
  bmrt_set_flags(e->rt, BM_RUNTIME_SHARE_MEM);
  if (!bmrt_load_bmodel(e->rt, path)) return nullptr;

  auto req_net = [&](const std::string& name) -> const bm_net_info_t* {
    const bm_net_info_t* n = bmrt_get_network_info(e->rt, name.c_str());
    if (!n) std::fprintf(stderr, "[q4f] missing net: %s\n", name.c_str());
    return n;
  };

  for (int s = 0; s < kNumStages; ++s) {
    e->stage_net[s] = req_net("qwen4_stage_" + std::to_string(s));
    if (!e->stage_net[s] || e->stage_net[s]->stage_num < 1) return nullptr;
    for (int st = 0; st < e->stage_net[s]->stage_num; ++st) {
      int win = e->stage_net[s]->stages[st].input_shapes[10].dims[1];
      e->stage_wins[s].push_back(win);
    }
    if (e->stage_wins[s].empty()) return nullptr;
    if (s == 0) {
      e->max_stage_win = e->stage_wins[0].back();
    } else if (e->stage_wins[s].back() != e->max_stage_win) {
      return nullptr;
    }
    e->qsa_group_net[s] = req_net("qsa_group_" + std::to_string(s * 4 + 3));
    if (!e->qsa_group_net[s]) return nullptr;
  }
  const int min_required_win = std::min(capacity, kQsaExactThreshold);
  if (e->max_stage_win < min_required_win || e->max_stage_win >= kMaskStrideElems) {
    return nullptr;
  }
  e->lm_head_net = req_net("qwen4_lm_head");
  e->decode_prep_net = req_net("qwen4_decode_prep");
  e->embed_net = req_net("token_embedding");
  e->pos_net = req_net("text_positions");
  e->ple_ids_net = req_net("ple_ids");
  e->qsa_select_net = req_net("qsa_select");
  e->vis_norm_net = req_net("vision_normalize");
  e->vis_pos_net = req_net("vision_positions");
  e->vis_stem_net = req_net("qwen4_vision_stem");
  e->vis_merger_net = req_net("qwen4_vision_merger");
  if (!e->lm_head_net || !e->decode_prep_net || !e->embed_net || !e->pos_net ||
      !e->ple_ids_net || !e->qsa_select_net || !e->vis_norm_net || !e->vis_pos_net ||
      !e->vis_stem_net || !e->vis_merger_net) {
    return nullptr;
  }
  e->qsa_max_groups = e->qsa_select_net->stages[0].input_shapes[1].dims[0];
  if (e->qsa_max_groups <= 0 || e->qsa_max_groups * kQsaGroup < capacity) {
    std::fprintf(stderr, "[q4f] qsa_select groups=%d too small for capacity=%d\n", e->qsa_max_groups, capacity);
    return nullptr;
  }
  e->use_lm_argmax = (e->lm_head_net->output_num >= kLmChunks + 2);
  e->embed_is_bf16_tiled = (e->embed_net->output_dtypes[0] == BM_BFLOAT16 && e->embed_net->stage_num >= 2 &&
                            e->embed_net->stages[0].input_shapes[0].dims[0] == 1 &&
                            e->embed_net->stages[1].input_shapes[0].dims[0] == 8);
  e->decode_prep_is_rope = (e->decode_prep_net->input_num == 1 && e->decode_prep_net->output_num == 4);
  e->ple_ids_two_stage = (e->ple_ids_net->stage_num >= 2 &&
                          e->ple_ids_net->stages[0].input_shapes[0].dims[0] == 1 &&
                          e->ple_ids_net->stages[1].input_shapes[0].dims[0] == 8);

  if (bmrt_get_network_info(e->rt, "ple_quad_0") != nullptr) {
    e->use_ple_quad = true;
    for (int q = 0; q < 4; ++q) {
      e->ple_quad_net[q] = req_net("ple_quad_" + std::to_string(q));
      if (!e->ple_quad_net[q] || e->ple_quad_net[q]->stage_num < 2 ||
          e->ple_quad_net[q]->stages[0].input_shapes[0].dims[1] != 1 ||
          e->ple_quad_net[q]->stages[1].input_shapes[0].dims[1] != 8) {
        return nullptr;
      }
    }
  } else {
    for (int i = 0; i < 16; ++i) {
      char buf[32];
      std::snprintf(buf, sizeof(buf), "ple_head_%02d", i);
      e->ple_head_net[i] = req_net(buf);
      if (!e->ple_head_net[i]) return nullptr;
    }
  }
  for (int i = 0; i < kVisionDepth; ++i) {
    e->vis_layer_net[i] = req_net("qwen4_vision_" + std::to_string(i));
    if (!e->vis_layer_net[i]) return nullptr;
  }

  // Allocate device working buffers
  bool ok = true;
  ok &= e->alloc(&e->res_buf[0], kResDim * 2);
  ok &= e->alloc(&e->res_buf[1], kResDim * 2);
  for (int b = 0; b < 2; ++b) {
    for (int i = 0; i < kNumLinear; ++i) {
      ok &= e->alloc(&e->conv_buf[b][i], kConvDim * kConvK * 2);
    }
    ok &= e->alloc(&e->ple_hist_buf[b], kResDim * kPleHistCols * 2);
  }
  for (int i = 0; i < kNumLinear; ++i) {
    ok &= e->alloc(&e->rec_buf[i], kRecElems * 2);
  }
  for (int j = 0; j < kLinearPerStage; ++j) {
    ok &= e->alloc(&e->rec_backup[j], kRecElems * 2);
  }
  for (int s = 0; s < kNumStages; ++s) {
    ok &= e->alloc(&e->hk_buf[s], size_t(e->max_stage_win) * kKvRowBytes);
    ok &= e->alloc(&e->hv_buf[s], size_t(e->max_stage_win) * kKvRowBytes);
    ok &= e->alloc(&e->mixed_one_buf[s], kHidden * 2);
    if (e->decode_prep_is_rope) {
      ok &= e->alloc(&e->dev_mixed_hist[s], size_t(e->max_stage_win) * kHidden * 2);
    }
  }
  if (e->decode_prep_is_rope) {
    ok &= e->alloc(&e->dev_cos_hist, size_t(e->max_stage_win) * 4096);
    ok &= e->alloc(&e->dev_sin_hist, size_t(e->max_stage_win) * 4096);
  }
  ok &= e->alloc(&e->k_tmp_buf, kKvRowBytes);
  ok &= e->alloc(&e->v_tmp_buf, kKvRowBytes);
  for (int i = 0; i < kLmChunks; ++i) {
    ok &= e->alloc(&e->lm_out_buf[i], kLmChunk * 2);
  }
  ok &= e->alloc(&e->lm_am_val_dev, 64);
  ok &= e->alloc(&e->lm_am_idx_dev, 64);

  // Prefill batch buffers (cap = 256 tokens per sub-chunk; +8 row padding for 8-row batched embed/ple writes)
  e->pf_cap = 256;
  ok &= e->alloc(&e->pf_res_buf, size_t(e->pf_cap + 8) * kResDim * 2);
  ok &= e->alloc(&e->pf_ple_buf, size_t(e->pf_cap + 8) * kHidden * 2);
  ok &= e->alloc(&e->pf_cos_buf, size_t(e->pf_cap) * kRopeStrideElems * 2);
  ok &= e->alloc(&e->pf_sin_buf, size_t(e->pf_cap) * kRopeStrideElems * 2);
  ok &= e->alloc(&e->pf_mask_buf, size_t(e->pf_cap) * kMaskStrideElems * 2);
  ok &= e->alloc(&e->pf_pos_cur_buf, size_t(e->pf_cap) * 4096);
  ok &= e->alloc(&e->pf_pos_cos_f32, size_t(e->pf_cap) * 256);
  ok &= e->alloc(&e->pf_pos_sin_f32, size_t(e->pf_cap) * 256);
  for (int s = 0; s < kNumStages; ++s) {
    ok &= e->alloc(&e->pf_mixed_buf[s], size_t(e->pf_cap) * kHidden * 2);
  }

  // Decode aux buffers
  ok &= e->alloc(&e->tok_ids_dev, 64);
  ok &= e->alloc(&e->embed_out_dev, 8 * kResDim * 2);
  ok &= e->alloc(&e->ple_win_dev, 128);
  ok &= e->alloc(&e->ple_ids_out_dev, 16 * 8 * 4);
  if (e->use_ple_quad) {
    for (int q = 0; q < 3; ++q) ok &= e->alloc(&e->ple_quad_out_dev[q], 8 * 512 * 2);
  } else {
    for (int h = 0; h < 16; ++h) ok &= e->alloc(&e->ple_row_dev[h], 64);
    for (int h = 0; h < 15; ++h) ok &= e->alloc(&e->ple_head_out_dev[h], 8 * 128 * 4);
  }
  ok &= e->alloc(&e->ple_lex_out_dev, 8 * kHidden * 4);
  ok &= e->alloc(&e->pos_i32_dev, 64);
  ok &= e->alloc(&e->pos_cursor_dev, 64);
  ok &= e->alloc(&e->pos_patch_dev, 64);
  ok &= e->alloc(&e->pos_cos_dev, kRopeDim * 4);
  ok &= e->alloc(&e->pos_sin_dev, kRopeDim * 4);
  ok &= e->alloc(&e->pos_ids_dev, 64);
  ok &= e->alloc(&e->pos_next_dev, 64);
  ok &= e->alloc(&e->dec_ple_bf16, kHidden * 2);
  ok &= e->alloc(&e->dec_cos_bf16, kRopeDim * 2);
  ok &= e->alloc(&e->dec_sin_bf16, kRopeDim * 2);
  ok &= e->alloc(&e->dec_mask_bf16, kMaskStrideElems * 2);

  // QSA aux buffers
  ok &= e->alloc(&e->qsa_hidden_dev, 4 * kHidden * 4);
  ok &= e->alloc(&e->qsa_cos_dev, 4 * kRopeDim * 4);
  ok &= e->alloc(&e->qsa_sin_dev, 4 * kRopeDim * 4);
  ok &= e->alloc(&e->qsa_queries_dev, 4 * 4 * 128 * 4);
  ok &= e->alloc(&e->qsa_comp_out_dev, 128 * 4);
  ok &= e->alloc(&e->qsa_sel_q_dev, 4 * 128 * 4);
  ok &= e->alloc(&e->qsa_sel_k_dev, size_t(e->qsa_max_groups) * 128 * 4);
  ok &= e->alloc(&e->qsa_sel_cnt_dev, 64);
  ok &= e->alloc(&e->qsa_sel_idx_dev, kQsaSelectOut * 4);

  if (!ok || !e->reset()) return nullptr;
  // Warm up TPU instruction/kernel caches once at load time so the very first user request has zero cold-kernel penalty.
  {
    int dummy_tok = 0;
    if (!e->decode_one_fast(e->eos_id, &dummy_tok, nullptr) || !e->reset()) {
      return nullptr;
    }
  }
  return e.release();
}

void cv_q4f_close(void* handle) {
  delete static_cast<FastEngine*>(handle);
}

int cv_q4f_net_count(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  return e ? bmrt_get_network_number(e->rt) : 0;
}

const char* cv_q4f_net_name(void* handle, int index) {
  auto* e = static_cast<FastEngine*>(handle);
  return e ? bmrt_get_network_name(e->rt, index) : nullptr;
}

bool cv_q4f_reset(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->reset();
}

int cv_q4f_length(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  return e ? e->length : 0;
}

bool cv_q4f_image(void* handle, const float* pixels_256x1536, float* out_64x2048) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->run_image(pixels_256x1536, out_64x2048);
}

bool cv_q4f_append(void* handle, const int32_t* token_ids, int count,
                   const int32_t* patches, const float* image_embeds, int num_image_embeds,
                   int* out_next_token, float* out_logits_opt) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->append(token_ids, count, patches, image_embeds, num_image_embeds,
                        out_next_token, out_logits_opt);
}

size_t cv_q4f_snapshot_size(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  return e ? e->snapshot_bytes() : 0;
}

bool cv_q4f_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->save_snapshot(dst, max_bytes, out_bytes);
}

bool cv_q4f_snapshot_restore(void* handle, const uint8_t* src, size_t bytes) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->restore_snapshot(src, bytes);
}

}  // extern "C"
