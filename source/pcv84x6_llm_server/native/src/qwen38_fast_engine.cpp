// Qwen3.8-27B. The base forward path uses the Qwen3.5 dense
// graph ABI. The slot layout, verification scratch and C API are isolated so
// loading the 27B model never changes an existing Qwen3.5 session.
#include "cv84x6_embed_table.h"
#include "cv84x6_dense.h"
#include "qwen38_fast_engine.h"
#include "cv84x6_static_vit.h"
#include "cv84x6_vit_guard.h"

#include <bmruntime_interface.h>
#include <bmlib_runtime.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cv84x6 {
namespace q38 {
namespace {

using namespace cv84x6::dense;
struct SessionSlot : dense::Slot<kSnapMagic> {
  IonBuf hidden, draft_k, draft_v;
  int draft_len = 0;
  bool hidden_valid = false;
  static constexpr int kMtpHistMax = 32;
  uint8_t mtp_hist_acc[kMtpHistMax]{};
  uint8_t mtp_hist_k[kMtpHistMax]{};
  int mtp_hist_count = 0;
  int mtp_hist_head = 0;
  int mtp_cooldown = 0;

  void reset_mtp_stats() {
    mtp_hist_count = 0;
    mtp_hist_head = 0;
    mtp_cooldown = 0;
  }

};

class Qwen38FastEngine final : public DenseRuntime<SessionSlot, kSnapMagic> {
 public:
  bool open(const std::string& bmodel_path, int dev_id, int eos_id, int capacity,
            const int* ids, int count, int declared) {
    if (!load_runtime(bmodel_path, dev_id, eos_id, ids, count, declared)) {
      close();
      return false;
    }

    if (!discover_architecture(capacity)) {
      close();
      return false;
    }

    gain_path_ = dirname_of(bmodel_path) + "/mtp_norm.bin";
    if (!load_embedding(bmodel_path, "CV_Q38F_EMBED_MEM", false)) {
      close();
      return false;
    }

    mrope_.init(rot_dim_, 10000000.0, {11, 11, 10});

    // Adaptive MTP-1 gating configuration (overridable via environment variables).
    // Default disables MTP at pos >= 4096 (where k+1 full KV sweeps lose to single-token
    // decode) and pauses MTP for a cooldown window if sliding-window draft acceptance drops
    // below 35%, preserving >=10.3 tok/s short-context speed and non-MTP long-context speed.
    if (const char* v = std::getenv("CV_Q38F_MTP_MAX_POS"); v && *v) {
      mtp_max_pos_ = std::atoi(v);
    }
    if (const char* v = std::getenv("CV_Q38F_MTP_ADAPTIVE"); v && *v) {
      mtp_adaptive_ = (std::atoi(v) != 0);
    }
    if (const char* v = std::getenv("CV_Q38F_MTP_MIN_ACCEPT"); v && *v) {
      const float f = std::strtof(v, nullptr);
      if (std::isfinite(f)) mtp_min_accept_ = std::max(0.0f, std::min(1.0f, f));
    }
    if (const char* v = std::getenv("CV_Q38F_MTP_WINDOW"); v && *v) {
      mtp_window_ = std::max(1, std::min(SessionSlot::kMtpHistMax, std::atoi(v)));
    }
    if (const char* v = std::getenv("CV_Q38F_MTP_COOLDOWN"); v && *v) {
      mtp_cooldown_steps_ = std::max(0, std::min(1024, std::atoi(v)));
    }

    if (!alloc_shared_scratch()) {
      close();
      return false;
    }

    // Create default slot 0
    if (create_slot_locked() != 0) {
      close();
      return false;
    }
    active_slot_ = slots_[0].get();
    return true;
  }

  void close() {
    std::lock_guard<std::mutex> lk(mu_);
    if (bm_) (void)plan_.sync(bm_);
    for (auto& lane : checkpoints_) lane.clear();
    verify_masks_.free();
    conv_tmp_.free();
    draft_next_.free();
    verify_ready_ = false;
    slots_.clear();
    active_slot_ = nullptr;
    free_shared_scratch();
    embed_.close();
    if (bmrt_) {
      try {
        bmrt_destroy(bmrt_);
      } catch (...) {
      }
      bmrt_ = nullptr;
    }
    bm_ = nullptr;
  }

  ~Qwen38FastEngine() { close(); }

  int capacity() const { return capacity_; }
  int max_batch() const { return max_batch_; }

  int create_slot() {
    std::lock_guard<std::mutex> lk(mu_);
    return create_slot_locked();
  }

  bool destroy_slot(int slot_id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (slot_id <= 0) return false;  // slot 0 lives until close()
    auto it = slots_.find(slot_id);
    if (it == slots_.end()) return false;
    if (active_slot_ == it->second.get()) {
      active_slot_ = slots_.count(0) ? slots_[0].get() : nullptr;
      dec_mask_slot_id_ = -1;
    }
    if (dec_mask_slot_id_ == slot_id) dec_mask_slot_id_ = -1;
    if (bm_) (void)plan_.sync(bm_);
    slots_.erase(it);
    return true;
  }

  bool select_slot(int slot_id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = slots_.find(slot_id);
    if (it == slots_.end()) {
      set_err("Unknown session slot id " + std::to_string(slot_id));
      return false;
    }
    if (active_slot_ != it->second.get()) {
      dec_mask_slot_id_ = -1;
      active_slot_ = it->second.get();
    }
    return true;
  }

  bool reset_active() {
    std::lock_guard<std::mutex> lk(mu_);
    if (!active_slot_) return false;
    active_slot_->token_len = 0;
    active_slot_->next_rope_pos = 0;
    active_slot_->packed_pages = 0;
    active_slot_->last_next_token = -1;
    active_slot_->hidden_valid = false;
    active_slot_->draft_len = 0;
    active_slot_->conv_parity = false;
    active_slot_->reset_mtp_stats();
    dec_mask_slot_id_ = -1;
    return zero_slot_states(active_slot_, /*zero_kv_all=*/true);
  }

  bool append(const int32_t* token_ids, int count, const int32_t* pos3_opt,
              int num_images, const int32_t* img_offsets, const int32_t* img_counts,
              const uint16_t* img_embeds_bf16, int* out_next_token, float* out_logits_opt) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fault_ || !active_slot_ || !token_ids || count <= 0) {
      set_err("Invalid append arguments");
      return false;
    }
    if (num_images < 0 || num_images > count || (num_images > 0 && (!img_offsets || !img_counts || !img_embeds_bf16))) {
      set_err("Invalid image arguments");
      return false;
    }
    if (count > capacity_ - active_slot_->token_len) {
      set_err("Context capacity exceeded (" + std::to_string(int64_t(active_slot_->token_len) + count) +
              " > " + std::to_string(capacity_) + ")");
      return false;
    }

    active_slot_->draft_len = 0;
    if (count > 1) active_slot_->reset_mtp_stats();
    // Single-token pure text fast decode path (zero vector allocation!)
    if (count == 1 && num_images == 0 && pos3_opt == nullptr) {
      const int32_t rp = active_slot_->next_rope_pos;
      if (!decode_one_fast(active_slot_, token_ids[0], rp, rp, rp,
                           nullptr, out_next_token, out_logits_opt)) {
        return false;
      }
      active_slot_->next_rope_pos = rp + 1;
      return true;
    }

    // Build image span map: token index in [0, count) -> pointer to BF16 image row
    struct ImgSpan {
      int start;
      int end;
      const uint16_t* base;
    };
    std::vector<ImgSpan> spans;
    spans.reserve(static_cast<size_t>(std::max(0, num_images)));
    size_t img_row_cursor = 0;
    for (int i = 0; i < num_images; ++i) {
      int off = img_offsets[i];
      int cnt = img_counts[i];
      if (off < 0 || cnt < 0 || cnt > count - off) {
        set_err("Image span out of token bounds");
        return false;
      }
      spans.push_back({off, off + cnt, img_embeds_bf16 + img_row_cursor * hidden_size_});
      img_row_cursor += static_cast<size_t>(cnt);
    }
    auto img_row_for = [&](int tok_idx) -> const uint16_t* {
      for (const auto& sp : spans) {
        if (tok_idx >= sp.start && tok_idx < sp.end) {
          return sp.base + static_cast<size_t>(tok_idx - sp.start) * hidden_size_;
        }
      }
      return nullptr;
    };
    auto get_pos3 = [&](int tok_idx, int32_t& pt, int32_t& ph, int32_t& pw) {
      if (pos3_opt) {
        pt = pos3_opt[0 * count + tok_idx];
        ph = pos3_opt[1 * count + tok_idx];
        pw = pos3_opt[2 * count + tok_idx];
      } else {
        int32_t p = active_slot_->token_len + tok_idx;
        pt = ph = pw = p;
      }
    };

    // Reserve once for every GDN/FA chunk and the first decode step.
    const int target = choose_kv_target(active_slot_->token_len + count, capacity_, windows_);
    if (target < 0 || !grow_slot_kv(active_slot_, target)) return false;
    // Plan batched prefill chunks via 1D DP
    std::vector<int> chunks = plan_prefill_chunks_dp(count, pf_lens_);
    // Zero rows are neutral for a cold GDN (zero conv and recurrent
    // history, no projection bias). Never insert them into a warm slot.
    // Compare one rounded-up bucket with the exact DP + scalar tail.
    if (active_slot_->token_len == 0 && count > 1 && !std::getenv("CV_Q38F_NO_PAD")) {
      int exact = 0;
      for (int n : chunks) exact += n;
      int upper = max_pf_len_ + 1;
      for (int n : pf_lens_) if (n >= count) upper = std::min(upper, n);
      const int launches = static_cast<int>(chunks.size()) + count - exact;
      if (upper > count && upper <= max_pf_len_ && upper <= target &&
          upper - count < 200 * (launches - 1) && upper - count <= 32 + count / 4) {
        chunks = {upper};
      }
    }
    int consumed = 0;
    const int base_rope_pos = active_slot_->next_rope_pos;
    for (size_t ci = 0; ci < chunks.size(); ++ci) {
      const int L = chunks[ci];
      const int pad = std::max(0, consumed + L - count);
      const bool is_last_overall = (consumed + L - pad == count);
      if (!prefill_chunk(active_slot_, token_ids + consumed, L, consumed, count,
                         pos3_opt, base_rope_pos + consumed, img_row_for,
                         is_last_overall ? out_next_token : nullptr,
                         is_last_overall ? out_logits_opt : nullptr, 0, nullptr, pad)) {
        return false;
      }
      consumed += L - pad;
    }

    // Remaining 0..3 exact tokens via fast L=1 decode steps
    while (consumed < count) {
      const bool is_last = (consumed + 1 == count);
      int32_t pt = 0, ph = 0, pw = 0;
      if (pos3_opt) {
        get_pos3(consumed, pt, ph, pw);
      } else {
        pt = ph = pw = base_rope_pos + consumed;
      }
      const uint16_t* img_row = img_row_for(consumed);
      int dummy_tok = -1;
      if (!decode_one_fast(active_slot_, token_ids[consumed], pt, ph, pw, img_row,
                           is_last ? out_next_token : &dummy_tok,
                           is_last ? out_logits_opt : nullptr,
                           /*run_lm_head=*/is_last)) {
        return false;
      }
      consumed += 1;
    }
    if (pos3_opt) {
      int32_t max_p = active_slot_->next_rope_pos - 1;
      for (int i = 0; i < 3 * count; ++i) {
        if (pos3_opt[i] > max_p) max_p = pos3_opt[i];
      }
      active_slot_->next_rope_pos = max_p + 1;
    } else {
      active_slot_->next_rope_pos = base_rope_pos + count;
    }
    return true;
  }

  bool step_batch(const int* ids, const int32_t* tokens, int n, int* next, float* logits) {
    std::lock_guard<std::mutex> lk(mu_);
    const int max_n = batch_fa_.info ? max_batch_ : 4;
    if (fault_ || !ids || !tokens || !next || n < 1 || n > max_n) {
      set_err("Invalid decode batch");
      return false;
    }
    SessionSlot* rows[8]{};
    int windows[8]{};
    for (int i = 0; i < n; ++i) {
      const auto it = slots_.find(ids[i]);
      if (it == slots_.end() || std::find(ids, ids + i, ids[i]) != ids + i ||
          tokens[i] < 0 || tokens[i] >= vocab_size_ || it->second->token_len >= capacity_) {
        set_err("Invalid, duplicate, or full decode slot");
        return false;
      }
      rows[i] = it->second.get();
      windows[i] = pick_window(rows[i]->token_len + 1, windows_);
      if (windows[i] < 0) return false;
    }
    for (int i = 0; i < n; ++i) {
      if (!grow_slot_kv(rows[i], windows[i])) return false;
      if (!ensure_kv_packed(rows[i], windows[i])) return false;
    }

    if (n == 1 || !batch_fa_.info) {
      for (int i = 0; i < n; ++i) {
        int pos = rows[i]->next_rope_pos;
        if (!decode_one_fast(rows[i], tokens[i], pos, pos, pos, nullptr, next + i,
                             logits ? logits + i * vocab_size_ : nullptr)) return false;
        rows[i]->draft_len = 0;
        ++rows[i]->next_rope_pos;
      }
      return true;
    }

    const int b = pick_cb_batch(n, batch_widths_);
    if (b < n || b > 8 || batch_nets_[b].empty()) {
      set_err("No compiled decode batch width for n=" + std::to_string(n));
      return false;
    }
    const auto& nets = batch_nets_[b];
    const bool pack_conv = cb_pack_conv_by_b_[b];
    const size_t qbytes = qdim_ * sizeof(uint16_t);
    auto* x = static_cast<uint16_t*>(pf_x_a_.mapped);
    auto* cos = static_cast<uint16_t*>(pf_cos_.mapped);
    auto* sin = static_cast<uint16_t*>(pf_sin_.mapped);

    // Group active slots by exact decode window so multi-slot cb_fa_b{m}
    // consumes contiguous masks and guaranteed identical KV page prefixes.
    struct WinGroup {
      int win = 0;
      int count = 0;
      int idx[8]{};
      size_t mask_off_bytes = 0;
    };
    WinGroup groups[8]{};
    int ngroups = 0;
    for (int i = 0; i < n; ++i) {
      int g = 0;
      for (; g < ngroups; ++g) {
        if (groups[g].win == windows[i]) break;
      }
      if (g == ngroups) {
        groups[ngroups].win = windows[i];
        ++ngroups;
      }
      groups[g].idx[groups[g].count++] = i;
    }
    size_t mask_cursor = 0;
    const uint16_t kNeg = f32_to_bf16(-10000.f);
    for (int g = 0; g < ngroups; ++g) {
      groups[g].mask_off_bytes = mask_cursor;
      const int w = groups[g].win;
      for (int k = 0; k < groups[g].count; ++k) {
        const int i = groups[g].idx[k];
        auto* mask = reinterpret_cast<uint16_t*>(
            static_cast<uint8_t*>(batch_masks_.mapped) + mask_cursor + static_cast<size_t>(k) * w * sizeof(uint16_t));
        std::fill_n(mask, rows[i]->token_len + 1, uint16_t{0});
        std::fill(mask + rows[i]->token_len + 1, mask + w, kNeg);
      }
      mask_cursor += align_4k(static_cast<size_t>(groups[g].count) * static_cast<size_t>(w) * sizeof(uint16_t));
    }

    for (int i = 0; i < n; ++i) {
      embed_.lookup_bf16(tokens[i], x + i * hidden_size_);
      int p = rows[i]->next_rope_pos;
      mrope_.compute_3d_bf16(p, p, p, cos + i * rot_dim_, sin + i * rot_dim_);
    }
    for (int i = n; i < b; ++i) {
      std::fill_n(x + i * hidden_size_, hidden_size_, uint16_t{0});
      std::fill_n(cos + i * rot_dim_, rot_dim_, uint16_t{0});
      std::fill_n(sin + i * rot_dim_, rot_dim_, uint16_t{0});
      std::memset(static_cast<uint8_t*>(pf_fa_out_.mapped) + i * qbytes, 0, qbytes);
    }
    cpu_wc_barrier();

    IonBuf *cur = &pf_x_a_, *dst = &pf_x_b_;
    IonBuf *gate = &pf_fa_gate_, *next_gate = &pf_fa_gate_next_;
    auto launch = [&](const NetRef& net, bm_tensor_t* in, int ni, bm_tensor_t* out, int no) {
      if (plan_.launch(bmrt_, net.name.c_str(), in, ni, out, no, true, false)) return true;
      plan_.sync(bm_);
      set_err("Batch launch failed: " + net.name);
      return false;
    };

    for (int s = 0; s <= num_stages_; ++s) {
      bm_tensor_t in[24]{}, out[16]{};
      int ni = 0, no = 0;
      set_bf16_tensor(in[ni++], cur->view(0, static_cast<size_t>(b) * hidden_size_ * 2), {1, b, hidden_size_});
      set_bf16_tensor(out[no++], dst->view(0, static_cast<size_t>(b) * hidden_size_ * 2), {1, b, hidden_size_});
      if (s) {
        set_bf16_tensor(in[ni++], pf_fa_out_.view(0, static_cast<size_t>(b) * qbytes), {1, b, qdim_});
        set_bf16_tensor(in[ni++], gate->view(0, static_cast<size_t>(b) * qbytes), {1, b, qdim_});
      }
      if (s == num_stages_) {
        if (!launch(nets[s], in, ni, out, no)) return false;
        std::swap(cur, dst);
        break;
      }
      set_bf16_tensor(in[ni++], pf_cos_.view(0, static_cast<size_t>(b) * rot_dim_ * 2), {1, b, 1, rot_dim_});
      set_bf16_tensor(in[ni++], pf_sin_.view(0, static_cast<size_t>(b) * rot_dim_ * 2), {1, b, 1, rot_dim_});
      set_bf16_tensor(out[no++], pf_fa_q_.view(0, static_cast<size_t>(b) * qbytes), {1, b, num_q_heads_, attn_head_dim_});
      set_bf16_tensor(out[no++], next_gate->view(0, static_cast<size_t>(b) * qbytes), {1, b, qdim_});

      if (!cb_packed_rec_) {
        // Legacy 190-net volume ABI (unpacked rec_0..2, direct per-slot k/v).
        for (int i = 0; i < b; ++i) {
          auto* r = rows[i];
          auto conv = [&](bool write) {
            if (!r) return pad_.view(write ? conv_stage_bytes_ : 0, conv_stage_bytes_);
            return (r->conv_parity != write ? r->conv_b : r->conv_a)[s].view();
          };
          set_bf16_tensor(in[ni++], conv(false), {3, conv_kernel_, conv_dim_});
          set_bf16_tensor(out[no++], conv(true), {3, conv_kernel_, conv_dim_});
          for (int j = 0; j < 3; ++j) {
            auto mem = r ? rec_view(r, s * 3 + j)
                         : pad_.view(2 * conv_stage_bytes_ + j * rec_layer_bytes_, rec_layer_bytes_);
            set_bf16_tensor(in[ni++], mem, {1, num_v_heads_, head_v_dim_, head_v_dim_});
          }
          for (int v = 0; v < 2; ++v) {
            auto mem = r ? (v ? r->hv : r->hk)[s].view(r->token_len * kv_row_bytes_, kv_row_bytes_)
                         : pad_.view(2 * conv_stage_bytes_ + 3 * rec_layer_bytes_ + v * kv_row_bytes_, kv_row_bytes_);
            set_bf16_tensor(out[no++], mem, {1, 1, num_kv_heads_, attn_head_dim_});
          }
        }
        if (!launch(nets[s], in, ni, out, no)) return false;
      } else {
        // Upgraded volume ABI: packed rec [3, 48, 128, 128] (0 tag-2 overflow),
        // packed k_all/v_all [1, b, 4, 256], and optional packed conv [b, 3, 4, 10240] for b>=6.
        set_bf16_tensor(out[no++], batch_k_.view(0, static_cast<size_t>(b) * kv_row_bytes_), {1, b, num_kv_heads_, attn_head_dim_});
        set_bf16_tensor(out[no++], batch_v_.view(0, static_cast<size_t>(b) * kv_row_bytes_), {1, b, num_kv_heads_, attn_head_dim_});
        if (pack_conv) {
          if (plan_.sync(bm_) != BM_SUCCESS) return false;
          for (int i = 0; i < b; ++i) {
            auto* r = rows[i];
            auto src_c = r ? (r->conv_parity ? r->conv_b : r->conv_a)[s].view() : pad_.view(0, conv_stage_bytes_);
            if (!copy(batch_conv_in_.view(static_cast<size_t>(i) * conv_stage_bytes_, conv_stage_bytes_), src_c, conv_stage_bytes_)) {
              plan_.sync(bm_);
              return false;
            }
          }
          if (plan_.sync(bm_) != BM_SUCCESS) return false;
          set_bf16_tensor(in[ni++], batch_conv_in_.view(0, static_cast<size_t>(b) * conv_stage_bytes_), {b, 3, conv_kernel_, conv_dim_});
          set_bf16_tensor(out[no++], batch_conv_out_.view(0, static_cast<size_t>(b) * conv_stage_bytes_), {b, 3, conv_kernel_, conv_dim_});
        } else {
          for (int i = 0; i < b; ++i) {
            auto* r = rows[i];
            auto conv = [&](bool write) {
              if (!r) return pad_.view(write ? conv_stage_bytes_ : 0, conv_stage_bytes_);
              return (r->conv_parity != write ? r->conv_b : r->conv_a)[s].view();
            };
            set_bf16_tensor(in[ni++], conv(false), {3, conv_kernel_, conv_dim_});
            set_bf16_tensor(out[no++], conv(true), {3, conv_kernel_, conv_dim_});
          }
        }
        for (int i = 0; i < b; ++i) {
          auto* r = rows[i];
          auto rec_m = r ? r->rec_stage[s].view() : pad_.view(2 * conv_stage_bytes_, 3 * rec_layer_bytes_);
          set_bf16_tensor(in[ni++], rec_m, {3, num_v_heads_, head_v_dim_, head_v_dim_});
        }
        if (!launch(nets[s], in, ni, out, no)) return false;
        if (plan_.sync(bm_) != BM_SUCCESS) return false;
        if (pack_conv) {
          for (int i = 0; i < n; ++i) {
            auto dst_c = (rows[i]->conv_parity ? rows[i]->conv_a : rows[i]->conv_b)[s].view();
            if (!copy(dst_c, batch_conv_out_.view(static_cast<size_t>(i) * conv_stage_bytes_, conv_stage_bytes_), conv_stage_bytes_)) {
              plan_.sync(bm_);
              return false;
            }
          }
        }
        for (int i = 0; i < n; ++i) {
          const size_t dst_off = static_cast<size_t>(rows[i]->token_len) * kv_row_bytes_;
          if (!copy(rows[i]->hk[s].view(dst_off, kv_row_bytes_), batch_k_.view(static_cast<size_t>(i) * kv_row_bytes_, kv_row_bytes_), kv_row_bytes_) ||
              !copy(rows[i]->hv[s].view(dst_off, kv_row_bytes_), batch_v_.view(static_cast<size_t>(i) * kv_row_bytes_, kv_row_bytes_), kv_row_bytes_)) {
            plan_.sync(bm_);
            return false;
          }
        }
        if (plan_.sync(bm_) != BM_SUCCESS) return false;
      }

      std::swap(cur, dst);
      std::swap(gate, next_gate);

      // Launch FA grouped by exact window (packed cb_fa_b{m} when m >= 2).
      for (int g = 0; g < ngroups; ++g) {
        const auto& grp = groups[g];
        const int w = grp.win;
        const int m = grp.count;
        const size_t kv_bytes = static_cast<size_t>(w) * kv_row_bytes_;
        if (m >= 2 && batch_fa_by_b_[m].info != nullptr) {
          const bool direct = (ngroups == 1);
          bm_device_mem_t q_mem = direct ? pf_fa_q_.view(0, static_cast<size_t>(m) * qbytes)
                                         : batch_fa_q_tmp_.view(0, static_cast<size_t>(m) * qbytes);
          bm_device_mem_t o_mem = direct ? pf_fa_out_.view(0, static_cast<size_t>(m) * qbytes)
                                         : batch_fa_out_tmp_.view(0, static_cast<size_t>(m) * qbytes);
          if (!direct) {
            if (plan_.sync(bm_) != BM_SUCCESS) return false;
            for (int k = 0; k < m; ++k) {
              if (!copy(batch_fa_q_tmp_.view(static_cast<size_t>(k) * qbytes, qbytes),
                        pf_fa_q_.view(static_cast<size_t>(grp.idx[k]) * qbytes, qbytes), qbytes)) {
                plan_.sync(bm_);
                return false;
              }
            }
            if (plan_.sync(bm_) != BM_SUCCESS) return false;
          }
          bm_tensor_t args[18]{}, fa{};
          int ai = 0;
          set_bf16_tensor(args[ai++], q_mem, {1, m, num_q_heads_, attn_head_dim_});
          set_bf16_tensor(args[ai++], batch_masks_.view(grp.mask_off_bytes, static_cast<size_t>(m) * w * 2), {1, m, 1, w});
          for (int k = 0; k < m; ++k) {
            set_bf16_tensor(args[ai++], rows[grp.idx[k]]->hk[s].view(0, kv_bytes), {1, w, num_kv_heads_, attn_head_dim_});
            set_bf16_tensor(args[ai++], rows[grp.idx[k]]->hv[s].view(0, kv_bytes), {1, w, num_kv_heads_, attn_head_dim_});
          }
          set_bf16_tensor(fa, o_mem, {1, m, qdim_});
          if (!launch(batch_fa_by_b_[m], args, ai, &fa, 1)) return false;
          if (!direct) {
            if (plan_.sync(bm_) != BM_SUCCESS) return false;
            for (int k = 0; k < m; ++k) {
              if (!copy(pf_fa_out_.view(static_cast<size_t>(grp.idx[k]) * qbytes, qbytes),
                        batch_fa_out_tmp_.view(static_cast<size_t>(k) * qbytes, qbytes), qbytes)) {
                plan_.sync(bm_);
                return false;
              }
            }
            if (plan_.sync(bm_) != BM_SUCCESS) return false;
          }
        } else {
          for (int k = 0; k < m; ++k) {
            const int i = grp.idx[k];
            bm_tensor_t args[4]{}, fa{};
            set_bf16_tensor(args[0], pf_fa_q_.view(static_cast<size_t>(i) * qbytes, qbytes), {1, 1, num_q_heads_, attn_head_dim_});
            set_bf16_tensor(args[1], rows[i]->hk[s].view(0, kv_bytes), {1, w, num_kv_heads_, attn_head_dim_});
            set_bf16_tensor(args[2], rows[i]->hv[s].view(0, kv_bytes), {1, w, num_kv_heads_, attn_head_dim_});
            set_bf16_tensor(args[3], batch_masks_.view(grp.mask_off_bytes + static_cast<size_t>(k) * w * 2, static_cast<size_t>(w) * 2), {1, 1, 1, w});
            set_bf16_tensor(fa, pf_fa_out_.view(static_cast<size_t>(i) * qbytes, qbytes), {1, 1, qdim_});
            if (!launch(batch_fa_, args, 4, &fa, 1)) return false;
          }
        }
      }
    }
    if (!run_lm_head(cur->view(0, static_cast<size_t>(b) * hidden_size_ * 2), next, logits, b, n)) return false;
    for (int i = 0; i < n; ++i) {
      const size_t bytes = hidden_size_ * sizeof(uint16_t);
      if (!copy(rows[i]->hidden.view(), cur->view(i * bytes, bytes), bytes)) {
        plan_.sync(bm_);
        return false;
      }
    }
    if (plan_.sync(bm_) != BM_SUCCESS) {
      set_err("Failed to commit batch hidden states");
      return false;
    }
    for (int i = 0; i < n; ++i) {
      rows[i]->hidden_valid = true;
      rows[i]->draft_len = 0;
      ++rows[i]->token_len;
      ++rows[i]->next_rope_pos;
      rows[i]->conv_parity = !rows[i]->conv_parity;
      rows[i]->last_next_token = next[i];
    }
    return true;
  }

  bool snapshot_save(uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
    return save(dst, max_bytes, out_bytes, [this] {
      if (!ensure_kv_unpacked(active_slot_)) return false;
      if (plan_.sync(bm_) != BM_SUCCESS) {
        set_err("bm_thread_sync failed before snapshot_save");
        return false;
      }
      return true;
    });
  }

  bool snapshot_restore(const uint8_t* src, size_t bytes) {
    auto grow = [this](SessionSlot* slot, int n) { return grow_slot_kv(slot, n); };
    return restore(src, bytes, grow, [this] {
      active_slot_->hidden_valid = false;
      active_slot_->draft_len = 0;
      active_slot_->reset_mtp_stats();
    });
  }

  int speculate(int seed, int k, int* predictions) {
    std::lock_guard<std::mutex> lk(mu_);
    auto* s = active_slot_;
    if (!s || !predictions || seed < 0 || seed >= vocab_size_ || k < 1 || k > 3 ||
        s->token_len >= capacity_ || fault_) {
      set_err("Invalid speculative batch or failed engine");
      return -1;
    }
    // A restored prefix contains the next token, but no draft hidden state.
    // A single ordinary step both primes it and handles short capacity tails,
    // long-context cutoff (pos >= mtp_max_pos_), and low-acceptance cooldown.
    const int pos = s->token_len, rp = s->next_rope_pos;
    auto fallback_decode_one = [&]() -> int {
      s->draft_len = 0;
      if (!decode_one_fast(s, seed, rp, rp, rp, nullptr, predictions, nullptr)) {
        fault_ = true;
        return -1;
      }
      ++s->next_rope_pos;
      return 1;
    };
    if (!s->hidden_valid || capacity_ - pos < 4) {
      return fallback_decode_one();
    }
    // Avoid mixed KV-page prefix boundaries only on the rare step that crosses
    // a packed-page boundary (windows <= 8448 all have prefix == 0).
    if (kv_pack_.info) {
      const int w0 = pick_window(pos + 1, windows_);
      const int w1 = pick_window(pos + k + 1, windows_);
      if (kv_prefix_pages(w0, windows_, kv_page_rows_) !=
          kv_prefix_pages(w1, windows_, kv_page_rows_)) {
        return fallback_decode_one();
      }
    }
    if (mtp_max_pos_ >= 0 && pos >= mtp_max_pos_) {
      return fallback_decode_one();
    }
    if (mtp_adaptive_ && s->mtp_cooldown > 0) {
      --s->mtp_cooldown;
      if (s->mtp_cooldown == 0) s->reset_mtp_stats();
      return fallback_decode_one();
    }
    if (!init_verify() || !grow_slot_kv(s, pick_window(pos + 4, windows_))) return -1;
    int ids[4] = {seed, 0, 0, 0};
    if (s->draft_len + k > draft_window_) s->draft_len = 0;
    for (int j = 0; j < k; ++j) {
      if (!draft_one(s, ids[j], j, &ids[j + 1])) {
        fault_ = true;
        return -1;
      }
    }
    // The weight-bearing projections use a single static four-row bucket.
    // Only the live B=2,3,4 rows participate in the ordered recurrence and FA.
    const int live = k + 1;
    if (!prefill_chunk(s, ids, 4, 0, 4, nullptr, rp, [](int) -> const uint16_t* {
          return nullptr;
        }, nullptr, nullptr, live, predictions)) {
      fault_ = true;
      return -1;
    }
    const int keep = verified_rows(ids, predictions, live);
    if (!commit_verified(s, pos, rp, keep, predictions[keep - 1])) {
      fault_ = true;
      return -1;
    }
    // Retain only the draft KV for the seed. Later guesses used estimated
    // hidden states and must never replace target KV.
    ++s->draft_len;
    if (mtp_adaptive_) {
      const int w = mtp_window_;
      const int idx = s->mtp_hist_head % w;
      s->mtp_hist_acc[idx] = static_cast<uint8_t>(keep - 1);
      s->mtp_hist_k[idx] = static_cast<uint8_t>(k);
      s->mtp_hist_head = (s->mtp_hist_head + 1) % w;
      if (s->mtp_hist_count < w) ++s->mtp_hist_count;
      if (s->mtp_hist_count >= w) {
        int sum_acc = 0, sum_k = 0;
        for (int i = 0; i < w; ++i) {
          sum_acc += s->mtp_hist_acc[i];
          sum_k += s->mtp_hist_k[i];
        }
        if (sum_k > 0 && static_cast<float>(sum_acc) < mtp_min_accept_ * static_cast<float>(sum_k)) {
          if (mtp_cooldown_steps_ > 0) {
            s->mtp_cooldown = mtp_cooldown_steps_;
            s->draft_len = 0;
          }
        }
      }
    }
    return keep;
  }

 private:
  bool copy(const bm_device_mem_t& dst, const bm_device_mem_t& src, size_t bytes) {
    if (bytes > dst.size || bytes > src.size ||
        bm_memcpy_d2d_byte(bm_, dst, 0, src, 0, bytes) != BM_SUCCESS) {
      set_err("Device state copy failed");
      return false;
    }
    return true;
  }

  bool init_verify() {
    if (verify_ready_) return true;
    if (conv_kernel_ != 4 || num_v_heads_ != 48 || num_k_heads_ != 16 ||
        num_q_heads_ != 24 || num_kv_heads_ != 4 || head_v_dim_ != 128 ||
        attn_head_dim_ != 256 || hidden_size_ != 5120 || rot_dim_ != 64 ||
        !net_map_.count("qwen38_mtp_pre") || !net_map_.count("qwen38_mtp_post") ||
        !net_map_.count("qwen38_verify_rec") || max_pf_len_ < 4) {
      set_err("Unsupported MTP architecture");
      return false;
    }
    std::ifstream gain(gain_path_, std::ios::binary);
    if (!gain.read(reinterpret_cast<char*>(seed_gain_.data()), sizeof(seed_gain_)) ||
        gain.peek() != EOF || !std::all_of(seed_gain_.begin(), seed_gain_.end(),
                                         [](float x) { return std::isfinite(x); })) {
      set_err("Missing or invalid mtp_norm.bin");
      return false;
    }
    draft_window_ = pick_window(256, windows_);
    if (draft_window_ < 0) draft_window_ = windows_.front();
    for (auto& lane : checkpoints_) {
      lane.resize(num_stages_);
      for (auto& state : lane) if (!state.alloc(bm_, 3u * rec_layer_bytes_)) return false;
    }
    // Even a W64 mask must use an aligned base for every FA invocation.
    mask_stride_ = align_4k(windows_.back() * sizeof(uint16_t));
    if (!draft_next_.alloc(bm_, hidden_size_ * 2) ||
        !verify_masks_.alloc(bm_, 4 * mask_stride_, true, false) ||
        !conv_tmp_.alloc(bm_, conv_stage_bytes_)) return false;
    verify_ready_ = true;
    return true;
  }

  bool fa_row(bm_device_mem_t q, bm_device_mem_t k, bm_device_mem_t v,
              bm_device_mem_t mask, bm_device_mem_t out, int win) {
    bm_tensor_t ins[4]{}, outs[1]{};
    set_bf16_tensor(ins[0], q, {1, 1, 24, 256});
    set_bf16_tensor(ins[1], k, {1, win, 4, 256});
    set_bf16_tensor(ins[2], v, {1, win, 4, 256});
    set_bf16_tensor(ins[3], mask, {1, 1, 1, win});
    set_bf16_tensor(outs[0], out, {1, 1, 6144});
    return plan_.launch(bmrt_, pf_fa_.name.c_str(), ins, 4, outs, 1, true, false);
  }

  bool draft_one(SessionSlot* s, int token, int j, int* next) {
    const int t = s->draft_len + j;
    const size_t extent = draft_window_ * kv_row_bytes_;
    if (!s->draft_k.allocated || !s->draft_v.allocated) {
      if (!s->draft_k.alloc(bm_, extent) || !s->draft_v.alloc(bm_, extent)) return false;
    }
    if (!t && (!device_zero(bm_, s->draft_k.view()) || !device_zero(bm_, s->draft_v.view()) ||
               plan_.sync(bm_) != BM_SUCCESS)) return false;
    if (!j) {
      // The LM head includes final RMSNorm. Recover the same normalized
      // target state from the saved residual for the first MTP call only.
      // Later calls already receive the normalized MTP output.
      std::array<uint16_t, 5120> row;
      if (bm_memcpy_d2s_partial(bm_, row.data(), s->hidden.mem, sizeof(row)) != BM_SUCCESS) {
        set_err("Failed to read MTP seed");
        return false;
      }
      float ss = 0.f;
      for (auto b : row) {
        const float x = bf16_to_f32(b);
        ss += x * x;
      }
      const float inv = 1.f / std::sqrt(ss / row.size() + 1.e-6f);
      for (size_t i = 0; i < row.size(); ++i) {
        row[i] = f32_to_bf16(bf16_to_f32(row[i]) * inv * seed_gain_[i]);
      }
      if (bm_memcpy_s2d_partial(bm_, draft_next_.mem, row.data(), sizeof(row)) != BM_SUCCESS) {
        set_err("Failed to upload MTP seed");
        return false;
      }
    }
    embed_.lookup_bf16(token, static_cast<uint16_t*>(dec_x_a_.mapped));
    mrope_.compute_1d_bf16(s->next_rope_pos + j, static_cast<uint16_t*>(dec_cos_.mapped),
                           static_cast<uint16_t*>(dec_sin_.mapped));
    dec_mask_slot_id_ = -1;
    prepare_decode_mask(-2, t, draft_window_);
    bm_tensor_t ins[4]{}, outs[5]{};
    set_bf16_tensor(ins[0], dec_x_a_.view(), {1, 1, 5120});
    set_bf16_tensor(ins[1], draft_next_.view(), {1, 1, 5120});
    set_bf16_tensor(ins[2], dec_cos_.view(), {1, 1, 1, 64});
    set_bf16_tensor(ins[3], dec_sin_.view(), {1, 1, 1, 64});
    set_bf16_tensor(outs[0], dec_x_b_.view(), {1, 1, 5120});
    set_bf16_tensor(outs[1], pf_fa_q_.view(0, 12288), {1, 1, 24, 256});
    set_bf16_tensor(outs[2], s->draft_k.view(t * kv_row_bytes_, kv_row_bytes_), {1, 1, 4, 256});
    set_bf16_tensor(outs[3], s->draft_v.view(t * kv_row_bytes_, kv_row_bytes_), {1, 1, 4, 256});
    set_bf16_tensor(outs[4], pf_fa_gate_.view(0, 12288), {1, 1, 6144});
    if (!plan_.launch(bmrt_, "qwen38_mtp_pre", ins, 4, outs, 5, true, false) ||
        !fa_row(outs[1].device_mem, s->draft_k.view(), s->draft_v.view(),
                dec_mask_.view(0, draft_window_ * 2), pf_fa_out_.view(0, 12288), draft_window_)) {
      set_err("Draft input projection/attention failed");
      return false;
    }
    ins[0] = outs[0];
    set_bf16_tensor(ins[1], pf_fa_out_.view(0, 12288), {1, 1, 6144});
    ins[2] = outs[4];
    set_bf16_tensor(outs[0], dec_x_a_.view(), {1, 1, 5120});
    set_bf16_tensor(outs[1], draft_next_.view(), {1, 1, 5120});
    if (!plan_.launch(bmrt_, "qwen38_mtp_post", ins, 3, outs, 2, true, false)) {
      set_err("Draft output projection failed");
      return false;
    }
    return run_lm_head(dec_x_a_.view(), next, nullptr);
  }

  bool verify_recurrent(SessionSlot* s, int lin, int live) {
    if (live >= 2 && live <= 4 && verify_rec_by_b_[live].info != nullptr) {
      bm_tensor_t ins[6]{}, outs[4]{};
      const size_t qk_b = static_cast<size_t>(live) * num_k_heads_ * head_v_dim_ * 2;
      const size_t v_b = static_cast<size_t>(live) * num_v_heads_ * head_v_dim_ * 2;
      const size_t gb_b = static_cast<size_t>(live) * num_v_heads_ * 2;
      set_bf16_tensor(ins[0], pf_gdn_q_.view(0, qk_b), {1, live, num_k_heads_, head_v_dim_});
      set_bf16_tensor(ins[1], pf_gdn_k_.view(0, qk_b), {1, live, num_k_heads_, head_v_dim_});
      set_bf16_tensor(ins[2], pf_gdn_v_.view(0, v_b), {1, live, num_v_heads_, head_v_dim_});
      set_bf16_tensor(ins[3], pf_gdn_g_.view(0, gb_b), {1, live, num_v_heads_});
      set_bf16_tensor(ins[4], pf_gdn_beta_.view(0, gb_b), {1, live, num_v_heads_});
      set_bf16_tensor(ins[5], rec_view(s, lin), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(outs[0], pf_gdn_core_.view(0, v_b), {1, live, num_v_heads_, head_v_dim_});
      for (int r = 1; r < live; ++r) {
        set_bf16_tensor(outs[r], ckpt_view(r - 1, lin), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      }
      if (!plan_.launch(bmrt_, verify_rec_by_b_[live].name.c_str(), ins, 6, outs, live, true, false)) {
        set_err("Batched verifier recurrence failed: " + verify_rec_by_b_[live].name);
        return false;
      }
      return true;
    }
    for (int row = 0; row < live; ++row) {
      bm_device_mem_t state = row ? ckpt_view(row - 1, lin) : rec_view(s, lin);
      if (row) {
        bm_device_mem_t prev = row == 1 ? rec_view(s, lin) : ckpt_view(row - 2, lin);
        if (plan_.sync(bm_) != BM_SUCCESS) return false;
        for (auto* buf : {&pf_gdn_g_, &pf_gdn_beta_}) {
          auto* data = static_cast<unsigned char*>(buf->mapped);
          std::memcpy(data, data + row * 96, 96);
        }
        cpu_wc_barrier();
        if (!copy(state, prev, rec_layer_bytes_) ||
            plan_.sync(bm_) != BM_SUCCESS) return false;
      }
      bm_tensor_t ins[6]{}, outs[1]{};
      set_bf16_tensor(ins[0], pf_gdn_q_.view(row * 4096, 4096), {1, 2048});
      set_bf16_tensor(ins[1], pf_gdn_k_.view(row * 4096, 4096), {1, 2048});
      set_bf16_tensor(ins[2], pf_gdn_v_.view(row * 12288, 12288), {1, 6144});
      set_bf16_tensor(ins[3], pf_gdn_g_.view(0, 96), {1, 1, 48});
      set_bf16_tensor(ins[4], pf_gdn_beta_.view(0, 96), {1, 1, 48});
      set_bf16_tensor(ins[5], state, {1, 48, 128, 128});
      set_bf16_tensor(outs[0], pf_gdn_core_.view(row * 12288, 12288), {1, 1, 48, 128});
      if (!plan_.launch(bmrt_, "qwen38_verify_rec", ins, 6, outs, 1, true, false)) {
        set_err("Verifier recurrence failed");
        return false;
      }
    }
    return true;
  }

  bool commit_verified(SessionSlot* s, int pos, int rp, int keep, int next) {
    if (keep > 1) std::swap(s->rec_stage, checkpoints_[keep - 2]);
    if (keep < 4) {
      const size_t row = conv_dim_ * sizeof(uint16_t);
      auto& old = s->conv_parity ? s->conv_b : s->conv_a;
      auto& fresh = s->conv_parity ? s->conv_a : s->conv_b;
      for (int i = 0; i < num_stages_; ++i) {
        for (int j = 0; j < 3; ++j) {
          const size_t off = j * 4 * row, left = (4 - keep) * row;
          if (!copy(conv_tmp_.view(off), old[i].view(off + keep * row), left) ||
              !copy(conv_tmp_.view(off + left), fresh[i].view(off), keep * row)) return false;
        }
        if (plan_.sync(bm_) != BM_SUCCESS) {
          set_err("Failed to retire MTP convolution history copies");
          return false;
        }
        std::swap(fresh[i], conv_tmp_);
      }
      if (!zero_kv_tail(s, pos + keep, pos + 4)) return false;
    }
    size_t row = hidden_size_ * sizeof(uint16_t);
    if (!copy(s->hidden.view(), verify_output_->view((keep - 1) * row, row), row) ||
        plan_.sync(bm_) != BM_SUCCESS) return false;
    s->token_len = pos + keep;
    s->next_rope_pos = rp + keep;
    s->last_next_token = next;
    s->conv_parity = !s->conv_parity;
    dec_mask_slot_id_ = -1;
    return true;
  }

  int create_slot_locked() {
    return create_dense_slot(
        [&](SessionSlot& s) { return s.hidden.alloc(bm_, hidden_size_ * 2); },
        [&](SessionSlot* s) {
          return grow_slot_kv(s, windows_.front()) && zero_slot_states(s, /*zero_kv_all=*/false);
        });
  }

  bool discover_architecture(int req_capacity) {
    if (!discover_dense(req_capacity)) return false;

    batch_widths_.clear();
    cb_packed_rec_ = false;
    cb_pack_conv_by_b_.fill(false);
    max_batch_ = 1;
    if (net_map_.count("qwen38_cb_fa")) {
      if (!find_req("qwen38_cb_fa", batch_fa_) || max_pf_len_ < 4) return false;
      for (int b = 2; b <= 8; ++b) {
        const auto suffix = "_b" + std::to_string(b);
        if (!net_map_.count("qwen38_cb_0" + suffix)) continue;
        auto& nets = batch_nets_[b];
        nets.resize(num_stages_ + 2);
        for (int s = 0; s <= num_stages_; ++s)
          if (!find_req("qwen38_cb_" + std::to_string(s) + suffix, nets[s])) return false;
        if (!find_req("qwen38_cb_lm" + suffix, nets.back()) ||
            !valid_lm_head(nets.back().info, b, hidden_size_, logits_chunk_) ||
            nets.back().info->output_dtypes[shards_] != lm_am_val_dtype_ ||
            nets.back().info->output_dtypes[shards_ + 1] != lm_am_idx_dtype_) return false;
        // Detect packed rec [3, 48, 128, 128] and packed conv [b, 3, 4, 10240] from stage 0 inputs.
        const auto& st0 = nets[0].info->stages[0];
        bool has_packed_conv = false;
        bool has_packed_rec = false;
        for (int idx = 0; idx < nets[0].info->input_num; ++idx) {
          const auto& sh = st0.input_shapes[idx];
          if (sh.num_dims == 4 && sh.dims[0] == b && sh.dims[1] == 3 && sh.dims[2] == conv_kernel_) {
            has_packed_conv = true;
          }
          if (sh.num_dims == 4 && sh.dims[0] == 3 && sh.dims[1] == num_v_heads_ && sh.dims[2] == head_v_dim_) {
            has_packed_rec = true;
          }
        }
        if (batch_widths_.empty()) {
          cb_packed_rec_ = has_packed_rec;
        } else if (cb_packed_rec_ != has_packed_rec) {
          set_err("Mixed packed/unpacked rec ABI across CB widths");
          return false;
        }
        cb_pack_conv_by_b_[b] = has_packed_conv;
        batch_widths_.push_back(b);

        auto it_fa = net_map_.find("qwen38_cb_fa" + suffix);
        if (it_fa != net_map_.end() && it_fa->second) {
          batch_fa_by_b_[b] = {"qwen38_cb_fa" + suffix, it_fa->second};
        }
      }
      if (!batch_widths_.empty()) max_batch_ = batch_widths_.back();
    }

    // Optional multi-row MTP verify recurrence (qwen38_verify_rec_b{2,3,4})
    for (int live = 2; live <= 4; ++live) {
      std::string nm = "qwen38_verify_rec_b" + std::to_string(live);
      auto it = net_map_.find(nm);
      if (it != net_map_.end() && it->second) {
        verify_rec_by_b_[live] = {nm, it->second};
      }
    }

    // Optional 2048-row KV page pack/unpack (qwen38_kv_pack, qwen38_kv_unpack)
    kv_page_rows_ = 0;
    kv_page_counts_.clear();
    if (net_map_.count("qwen38_kv_pack") && net_map_.count("qwen38_kv_unpack")) {
      if (!find_req("qwen38_kv_pack", kv_pack_) || !find_req("qwen38_kv_unpack", kv_unpack_)) return false;
      kv_page_rows_ = kv_pack_.info->stages[0].input_shapes[0].dims[1];
      for (int i = 0; i < kv_pack_.info->stage_num; ++i) {
        kv_page_counts_.push_back(kv_pack_.info->stages[i].input_shapes[0].dims[0]);
      }
      std::sort(kv_page_counts_.begin(), kv_page_counts_.end(), std::greater<int>());
      kv_page_counts_.erase(std::unique(kv_page_counts_.begin(), kv_page_counts_.end()), kv_page_counts_.end());
    }

    // Compute exact per-unit byte sizes
    rec_layer_bytes_ = static_cast<size_t>(num_v_heads_) * head_v_dim_ * head_v_dim_ * sizeof(uint16_t);
    conv_stage_bytes_ = 3u * static_cast<size_t>(conv_kernel_) * conv_dim_ * sizeof(uint16_t);
    kv_row_bytes_ = static_cast<size_t>(num_kv_heads_) * attn_head_dim_ * sizeof(uint16_t);
    return true;
  }

  bool alloc_shared_scratch() {
    const size_t h_b = static_cast<size_t>(hidden_size_) * sizeof(uint16_t);
    const size_t max_l = static_cast<size_t>(std::max(1, max_pf_len_));
    const size_t rot_b = static_cast<size_t>(rot_dim_) * sizeof(uint16_t);

    // Decode / shared CPU->TPU WC-mapped inputs
    if (!dec_x_a_.alloc(bm_, h_b, true, false) ||
        !dec_x_b_.alloc(bm_, h_b, false, false) ||
        !dec_qg_.alloc(bm_, static_cast<size_t>(2 * qdim_) * sizeof(uint16_t), false, false) ||
        !dec_cos_.alloc(bm_, rot_b, true, false) ||
        !dec_sin_.alloc(bm_, rot_b, true, false) ||
        !dec_mask_.alloc(bm_, static_cast<size_t>(windows_.back()) * sizeof(uint16_t), true, false)) {
      return false;
    }

    const size_t rows = static_cast<size_t>(std::max(1, max_batch_));
    if (batch_fa_.info) {
      const size_t mask_bytes = rows * align_4k(static_cast<size_t>(windows_.back()) * sizeof(uint16_t));
      bool need_pack_conv = false;
      for (int b : batch_widths_) need_pack_conv |= cb_pack_conv_by_b_[b];
      if (!batch_masks_.alloc(bm_, mask_bytes, true) ||
          !pf_fa_gate_next_.alloc(bm_, rows * qdim_ * sizeof(uint16_t)) ||
          !pad_.alloc(bm_, 2 * conv_stage_bytes_ + 3 * rec_layer_bytes_ + 2 * kv_row_bytes_) ||
          !device_zero(bm_, pad_.mem) ||
          (cb_packed_rec_ &&
           (!batch_k_.alloc(bm_, rows * kv_row_bytes_) ||
            !batch_v_.alloc(bm_, rows * kv_row_bytes_) ||
            !batch_fa_q_tmp_.alloc(bm_, rows * qdim_ * sizeof(uint16_t)) ||
            !batch_fa_out_tmp_.alloc(bm_, rows * qdim_ * sizeof(uint16_t)))) ||
          (need_pack_conv &&
           (!batch_conv_in_.alloc(bm_, rows * conv_stage_bytes_) ||
            !batch_conv_out_.alloc(bm_, rows * conv_stage_bytes_))) ||
          plan_.sync(bm_) != BM_SUCCESS) {
        return false;
      }
    }

    // Cached logit slabs and local ArgMax pairs
    for (int i = 0; i < shards_; ++i) {
      if (!lm_logits_[i].alloc(bm_, rows * static_cast<size_t>(logits_chunk_) * sizeof(uint16_t), true, true)) {
        return false;
      }
    }
    if (!lm_am_vals_.alloc(bm_, rows * shards_ * dtype_bytes(lm_am_val_dtype_), true, true) ||
        !lm_am_idxs_.alloc(bm_, rows * shards_ * dtype_bytes(lm_am_idx_dtype_), true, true)) {
      return false;
    }

    // Batched Prefill scratch (reused across all layers & sessions)
    if (max_pf_len_ > 0) {
      const size_t kdim = static_cast<size_t>(num_k_heads_) * head_v_dim_;
      const size_t vdim = static_cast<size_t>(num_v_heads_) * head_v_dim_;
      if (!pf_x_a_.alloc(bm_, max_l * h_b, true, false) ||
          !pf_x_b_.alloc(bm_, max_l * h_b, false, false) ||
          !pf_cos_.alloc(bm_, max_l * rot_b, true, false) ||
          !pf_sin_.alloc(bm_, max_l * rot_b, true, false) ||
          !pf_gdn_q_.alloc(bm_, max_l * kdim * sizeof(uint16_t), false, false) ||
          !pf_gdn_k_.alloc(bm_, max_l * kdim * sizeof(uint16_t), false, false) ||
          !pf_gdn_v_.alloc(bm_, max_l * vdim * sizeof(uint16_t), false, false) ||
          !pf_gdn_g_.alloc(bm_, max_l * num_v_heads_ * sizeof(uint16_t), true, false) ||
          !pf_gdn_beta_.alloc(bm_, max_l * num_v_heads_ * sizeof(uint16_t), true, false) ||
          !pf_gdn_z_.alloc(bm_, max_l * vdim * sizeof(uint16_t), false, false) ||
          !pf_gdn_core_.alloc(bm_, max_l * vdim * sizeof(uint16_t), false, false) ||
          !pf_rec_tmp_.alloc(bm_, rec_layer_bytes_, false, false) ||
          !pf_fa_q_.alloc(bm_, max_l * qdim_ * sizeof(uint16_t), false, false) ||
          !pf_fa_gate_.alloc(bm_, max_l * qdim_ * sizeof(uint16_t), false, false) ||
          !pf_fa_out_.alloc(bm_, max_l * qdim_ * sizeof(uint16_t), batch_fa_.info != nullptr, false)) {
        return false;
      }
      if (max_pf_mask_bytes_ > 0 && !pf_mask_.alloc(bm_, max_pf_mask_bytes_, true, false)) {
        return false;
      }
      if (!upload_gdn_constants()) return false;
    }
    return alloc_vision_scratch();
  }

  void free_shared_scratch() {
    dec_x_a_.free();
    dec_x_b_.free();
    dec_qg_.free();
    dec_cos_.free();
    dec_sin_.free();
    dec_mask_.free();
    batch_masks_.free();
    pad_.free();
    pf_fa_gate_next_.free();
    batch_k_.free();
    batch_v_.free();
    batch_conv_in_.free();
    batch_conv_out_.free();
    batch_fa_q_tmp_.free();
    batch_fa_out_tmp_.free();
    for (auto& slab : lm_logits_) slab.free();
    lm_am_vals_.free();
    lm_am_idxs_.free();
    pf_x_a_.free();
    pf_x_b_.free();
    pf_cos_.free();
    pf_sin_.free();
    pf_gdn_q_.free();
    pf_gdn_k_.free();
    pf_gdn_v_.free();
    pf_gdn_g_.free();
    pf_gdn_beta_.free();
    pf_gdn_z_.free();
    pf_gdn_core_.free();
    pf_rec_tmp_.free();
    pf_fa_q_.free();
    pf_fa_gate_.free();
    pf_fa_out_.free();
    pf_mask_.free();
    gdn_dev_consts_.clear();
    vit_in_px_.free();
    vit_in_pid_.free();
    vit_in_pidx_.free();
    vit_in_pw_.free();
    vit_in_mask_.free();
    vit_out_.free();
  }

  bool zero_slot_states(SessionSlot* slot, bool zero_kv_all) {
    int pending = 0;
    for (int s = 0; s < num_stages_; ++s) {
      if (!device_zero(bm_, slot->rec_stage[s].view())) {
        set_err("Zeroing rec state failed");
        return false;
      }
      if (++pending >= 8) {
        if (plan_.sync(bm_) != BM_SUCCESS) return false;
        pending = 0;
      }
    }
    for (int s = 0; s < num_stages_; ++s) {
      if (!device_zero(bm_, slot->conv_a[s].view()) ||
          !device_zero(bm_, slot->conv_b[s].view())) {
        set_err("Zeroing conv state failed");
        return false;
      }
      pending += 2;
      if (pending >= 8) {
        if (plan_.sync(bm_) != BM_SUCCESS) return false;
        pending = 0;
      }
    }
    if (pending > 0 && plan_.sync(bm_) != BM_SUCCESS) return false;
    if (zero_kv_all && slot->kv_cap > 0) {
      return zero_kv_tail(slot, 0, slot->kv_cap);
    }
    return true;
  }

  bool grow_slot_kv(SessionSlot* slot, int new_cap) {
    if (new_cap <= slot->kv_cap) return true;
    const size_t new_bytes = static_cast<size_t>(new_cap) * kv_row_bytes_;
    const int keep_rows = slot->token_len;
    const size_t keep_bytes = static_cast<size_t>(keep_rows) * kv_row_bytes_;

    // At 98K -> 128K, allocating two full sets costs >14 GiB before
    // weights. Replace one FA layer at a time. On error the advertised
    // capacity remains the old lower bound, and all live rows are intact.
    if (plan_.sync(bm_) != BM_SUCCESS) return false;
    for (int f = 0; f < num_fa_; ++f) {
      IonBuf key, value;
      auto& old_k = slot->hk[f];
      auto& old_v = slot->hv[f];
      const bool reuse = old_k.logical_bytes >= new_bytes && old_v.logical_bytes >= new_bytes;
      if (!reuse) {
        if (!key.alloc(bm_, new_bytes) || !value.alloc(bm_, new_bytes)) return false;
        if (keep_bytes && (!copy(key.view(), old_k.view(), keep_bytes) ||
                           !copy(value.view(), old_v.view(), keep_bytes))) {
          plan_.sync(bm_);
          return false;
        }
      }
      const size_t tail = new_bytes - keep_bytes;
      const bool cleared = device_zero(bm_, (reuse ? old_k : key).view(keep_bytes, tail)) &&
                           device_zero(bm_, (reuse ? old_v : value).view(keep_bytes, tail));
      if (plan_.sync(bm_) != BM_SUCCESS || !cleared) {
        set_err("Failed to clear KV tail during growth");
        return false;
      }
      if (!reuse) {
        old_k = std::move(key);
        old_v = std::move(value);
      }
    }
    slot->kv_cap = new_cap;
    return true;
  }

  bool run_lm_head(const bm_device_mem_t& hidden, int* next, float* logits,
                   int batch = 1, int active = 1) {
    const NetRef& lm = batch == 1 ? lm_head_ : batch_nets_[batch].back();
    return project(lm, hidden, next, logits, batch, active);
  }

  bool decode_one_fast(SessionSlot* slot, int32_t token_id,
                       int32_t pt, int32_t ph, int32_t pw,
                       const uint16_t* img_row_bf16,
                       int* out_next_token, float* out_logits_opt,
                       bool run_lm = true) {
    const int pos = slot->token_len;
    const int win = pick_window(pos + 1, windows_);
    if (win < 0) {
      set_err("Decode position exceeds compiled KV windows");
      return false;
    }
    if (slot->kv_cap < win) {
      if (!grow_slot_kv(slot, win)) return false;
      dec_mask_slot_id_ = -1;
    }
    if (!ensure_kv_packed(slot, win)) return false;

    // 1. CPU W8 embedding unpack (or splice image token) + CPU M-RoPE into WC-mapped ION
    auto* x_dst = static_cast<uint16_t*>(dec_x_a_.mapped);
    if (img_row_bf16) {
      std::memcpy(x_dst, img_row_bf16, static_cast<size_t>(hidden_size_) * sizeof(uint16_t));
    } else {
      embed_.lookup_bf16(token_id, x_dst);
    }
    mrope_.compute_3d_bf16(pt, ph, pw, static_cast<uint16_t*>(dec_cos_.mapped),
                           static_cast<uint16_t*>(dec_sin_.mapped));
    prepare_decode_mask(slot->id, pos, win);
    // prepare_decode_mask already executes cpu_wc_barrier()

    auto& conv_in = slot->conv_parity ? slot->conv_b : slot->conv_a;
    auto& conv_out = slot->conv_parity ? slot->conv_a : slot->conv_b;
    const size_t kv_off = static_cast<size_t>(pos) * kv_row_bytes_;

    // 2. Launch qwen35_shift_head (L0..L2 GDN + L3_PreFA -> writes k3/v3 directly into hk[0][pos])
    {
      bm_tensor_t ins[7]{};
      bm_tensor_t outs[5]{};
      set_bf16_tensor(ins[0], dec_x_a_.view(), {1, 1, hidden_size_});
      set_bf16_tensor(ins[1], conv_in[0].view(), {3, conv_kernel_, conv_dim_});
      set_bf16_tensor(ins[2], rec_view(slot, 0), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[3], rec_view(slot, 1), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[4], rec_view(slot, 2), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[5], dec_cos_.view(), {1, 1, 1, rot_dim_});
      set_bf16_tensor(ins[6], dec_sin_.view(), {1, 1, 1, rot_dim_});

      set_bf16_tensor(outs[0], dec_x_b_.view(), {1, 1, hidden_size_});
      set_bf16_tensor(outs[1], conv_out[0].view(), {3, conv_kernel_, conv_dim_});
      set_bf16_tensor(outs[2], dec_qg_.view(), {1, 1, 2 * qdim_});
      set_bf16_tensor(outs[3], slot->hk[0].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(outs[4], slot->hv[0].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});

      if (!plan_.launch(bmrt_, shift_head_.name.c_str(), ins, 7, outs, 5, true, false)) {
        set_err("bmrt_launch_tensor_ex failed for qwen35_shift_head");
        return false;
      }
    }

    // 3. Launch qwen35_shift_stage_{0..S-2} (Zero-Concat FA mk=win + 3 GDN + next PreFA)
    IonBuf* cur_x = &dec_x_b_;
    IonBuf* nxt_x = &dec_x_a_;
    const size_t win_kv_bytes = static_cast<size_t>(win) * kv_row_bytes_;
    const size_t win_mask_bytes = static_cast<size_t>(win) * sizeof(uint16_t);
    for (int s = 0; s < num_stages_ - 1; ++s) {
      const int rec_base = (s + 1) * 3;
      bm_tensor_t ins[11]{};
      bm_tensor_t outs[5]{};
      set_bf16_tensor(ins[0], cur_x->view(), {1, 1, hidden_size_});
      set_bf16_tensor(ins[1], dec_qg_.view(), {1, 1, 2 * qdim_});
      set_bf16_tensor(ins[2], slot->hk[s].view(0, win_kv_bytes), {1, win, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(ins[3], slot->hv[s].view(0, win_kv_bytes), {1, win, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(ins[4], dec_mask_.view(0, win_mask_bytes), {1, 1, 1, win});
      set_bf16_tensor(ins[5], conv_in[s + 1].view(), {3, conv_kernel_, conv_dim_});
      set_bf16_tensor(ins[6], rec_view(slot, rec_base + 0), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[7], rec_view(slot, rec_base + 1), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[8], rec_view(slot, rec_base + 2), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[9], dec_cos_.view(), {1, 1, 1, rot_dim_});
      set_bf16_tensor(ins[10], dec_sin_.view(), {1, 1, 1, rot_dim_});

      set_bf16_tensor(outs[0], nxt_x->view(), {1, 1, hidden_size_});
      set_bf16_tensor(outs[1], conv_out[s + 1].view(), {3, conv_kernel_, conv_dim_});
      set_bf16_tensor(outs[2], dec_qg_.view(), {1, 1, 2 * qdim_});
      set_bf16_tensor(outs[3], slot->hk[s + 1].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(outs[4], slot->hv[s + 1].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});

      if (!plan_.launch(bmrt_, shift_stages_[s].name.c_str(), ins, 11, outs, 5, true, false)) {
        set_err("bmrt_launch_tensor_ex failed for " + shift_stages_[s].name);
        return false;
      }
      std::swap(cur_x, nxt_x);
    }

    // 4. Launch qwen35_shift_tail (L63_FA_Post, Zero-Concat mk=win)
    {
      bm_tensor_t ins[5]{};
      bm_tensor_t outs[1]{};
      set_bf16_tensor(ins[0], cur_x->view(), {1, 1, hidden_size_});
      set_bf16_tensor(ins[1], dec_qg_.view(), {1, 1, 2 * qdim_});
      set_bf16_tensor(ins[2], slot->hk[num_fa_ - 1].view(0, win_kv_bytes), {1, win, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(ins[3], slot->hv[num_fa_ - 1].view(0, win_kv_bytes), {1, win, num_kv_heads_, attn_head_dim_});
      set_bf16_tensor(ins[4], dec_mask_.view(0, win_mask_bytes), {1, 1, 1, win});
      set_bf16_tensor(outs[0], nxt_x->view(), {1, 1, hidden_size_});

      if (!plan_.launch(bmrt_, shift_tail_.name.c_str(), ins, 5, outs, 1, true, false)) {
        set_err("bmrt_launch_tensor_ex failed for qwen35_shift_tail");
        return false;
      }
      std::swap(cur_x, nxt_x);
    }

    slot->token_len = pos + 1;
    slot->conv_parity = !slot->conv_parity;

    if (run_lm) {
      int next_tok = 0;
      if (!run_lm_head(cur_x->view(), &next_tok, out_logits_opt) ||
          !copy(slot->hidden.view(), cur_x->view(), hidden_size_ * 2)) return false;
      slot->hidden_valid = true;
      slot->last_next_token = next_tok;
      if (out_next_token) *out_next_token = next_tok;
    } else {
      if (plan_.sync(bm_) != BM_SUCCESS) {
        set_err("bm_thread_sync failed after intermediate decode step");
        return false;
      }
    }
    return true;
  }

  template <typename ImgRowFn>
  bool prefill_chunk(SessionSlot* slot, const int32_t* chunk_ids, int L,
                     int tok_base_in_call, int total_call_count,
                     const int32_t* pos3_opt, int abs_pos_base,
                     ImgRowFn&& img_row_for,
                     int* out_next_token, float* out_logits_opt,
                     int live = 0, int* predictions = nullptr, int pad = 0) {
    const int kv_len = slot->token_len;
    const int new_total = kv_len + L;
    const int win = pick_window(new_total, windows_);
    if (win < 0) {
      set_err("Prefill chunk exceeds compiled KV windows");
      return false;
    }
    if (slot->kv_cap < win) {
      if (!grow_slot_kv(slot, win)) return false;
    }
    if (!live) {
      if (!ensure_kv_unpacked(slot)) return false;
    } else if (kv_pack_.info) {
      if (!ensure_kv_packed(slot, win)) return false;
    }

    // 1. Fill embeddings [1, L, H] + M-RoPE cos/sin [1, L, 1, rot_dim] in WC-mapped ION
    auto* x_dst = static_cast<uint16_t*>(pf_x_a_.mapped);
    auto* cos_dst = static_cast<uint16_t*>(pf_cos_.mapped);
    auto* sin_dst = static_cast<uint16_t*>(pf_sin_.mapped);
    for (int i = 0; i < L; ++i) {
      const int row = i - pad;
      if (row < 0) {
        std::fill_n(x_dst + static_cast<size_t>(i) * hidden_size_, hidden_size_, uint16_t{0});
        mrope_.compute_3d_bf16(0, 0, 0, cos_dst + i * rot_dim_, sin_dst + i * rot_dim_);
        continue;
      }
      const uint16_t* img_r = img_row_for(tok_base_in_call + row);
      if (img_r) {
        std::memcpy(x_dst + static_cast<size_t>(i) * hidden_size_, img_r,
                    static_cast<size_t>(hidden_size_) * sizeof(uint16_t));
      } else {
        embed_.lookup_bf16(chunk_ids[row], x_dst + static_cast<size_t>(i) * hidden_size_);
      }
      int32_t pt, ph, pw;
      if (pos3_opt) {
        pt = pos3_opt[0 * total_call_count + tok_base_in_call + row];
        ph = pos3_opt[1 * total_call_count + tok_base_in_call + row];
        pw = pos3_opt[2 * total_call_count + tok_base_in_call + row];
      } else {
        pt = ph = pw = abs_pos_base + row;
      }
      mrope_.compute_3d_bf16(pt, ph, pw,
                             cos_dst + static_cast<size_t>(i) * rot_dim_,
                             sin_dst + static_cast<size_t>(i) * rot_dim_);
    }
    cpu_wc_barrier();

    // Determine FA strategy once for all 16 FA layers in this chunk:
    // Fast path: exact causal (L, kv_len + L) in qwen35_pf_fa_causal (0 mask bandwidth!)
    const bool use_fa_causal = (!pad && pf_fa_causal_.info != nullptr &&
                                fa_causal_set_.count({L, new_total}) > 0);
    int fa_mk = win;
    int fa_tile_mq = L;
    bool verify_packed_fa = false;
    if (live) {
      verify_packed_fa = (live >= 2 && live <= 4 && batch_fa_by_b_[live].info != nullptr &&
                          pick_window(kv_len + 1, windows_) == pick_window(kv_len + live, windows_));
      auto* masks = static_cast<uint16_t*>(verify_masks_.mapped);
      const size_t stride_elems = verify_packed_fa ? static_cast<size_t>(win) : (mask_stride_ / sizeof(uint16_t));
      const uint16_t kNeg = f32_to_bf16(-10000.0f);
      for (int r = 0; r < live; ++r) {
        auto* m = masks + static_cast<size_t>(r) * stride_elems;
        std::fill_n(m, kv_len + r + 1, uint16_t{0});
        std::fill(m + kv_len + r + 1, m + win, kNeg);
      }
      cpu_wc_barrier();
    } else if (!use_fa_causal) {
      if (!pick_pf_fa_tile(kv_len, L, win, fa_mask_mqs_by_mk_, fa_mk, fa_tile_mq)) {
        set_err("No qwen35_pf_fa bucket for L=" + std::to_string(L) + " win=" + std::to_string(win));
        return false;
      }
      // Fill mask ONCE before the 64-layer loop (for n_tiles > 1 with pad == 0,
      // subsequent tiles update only the changed diagonal columns).
      if (fa_tile_mq == L || pad == 0) {
        fill_pf_causal_mask(kv_len, fa_tile_mq, fa_mk, pad);
      }
    }

    auto& conv_in = slot->conv_parity ? slot->conv_b : slot->conv_a;
    auto& conv_out = slot->conv_parity ? slot->conv_a : slot->conv_b;
    const size_t single_conv_b = static_cast<size_t>(conv_kernel_) * conv_dim_ * sizeof(uint16_t);
    const size_t x_chunk_b = static_cast<size_t>(L) * hidden_size_ * sizeof(uint16_t);
    const size_t cos_chunk_b = static_cast<size_t>(L) * rot_dim_ * sizeof(uint16_t);
    const size_t k_chunk_b = static_cast<size_t>(L) * num_k_heads_ * head_v_dim_ * sizeof(uint16_t);
    const size_t v_chunk_b = static_cast<size_t>(L) * num_v_heads_ * head_v_dim_ * sizeof(uint16_t);
    const size_t g_chunk_b = static_cast<size_t>(L) * num_v_heads_ * sizeof(uint16_t);
    const size_t q_fa_chunk_b = static_cast<size_t>(L) * qdim_ * sizeof(uint16_t);
    const size_t kv_chunk_b = static_cast<size_t>(L) * kv_row_bytes_;

    IonBuf* cur_x = &pf_x_a_;
    IonBuf* nxt_x = &pf_x_b_;

    // 2. Run all 64 layers in static Batched Prefill
    for (int lid = 0; lid < num_layers_; ++lid) {
      // A 2048-row layer submits up to six large kernels. Bound outstanding
      // mailbox work while retaining overlap within each layer.
      if (L >= 256 && lid && plan_.sync(bm_) != BM_SUCCESS) {
        set_err("Failed to synchronize prefill before layer " + std::to_string(lid));
        return false;
      }
      const int stage_idx = lid / 4;
      const int offset = lid % 4;
      if (offset < 3) {
        // --- Linear-Attention (GDN) Layer ---
        const int lin_idx = stage_idx * 3 + offset;
        const size_t conv_off = static_cast<size_t>(offset) * single_conv_b;
        bm_device_mem_t c_in_view = conv_in[stage_idx].view(conv_off, single_conv_b);
        bm_device_mem_t c_out_view = conv_out[stage_idx].view(conv_off, single_conv_b);

        // 2a. pf_L{lid}_pre -> writes conv_out directly into ping-pong conv_out[stage_idx][offset]
        {
          bm_tensor_t ins[2]{};
          bm_tensor_t outs[7]{};
          set_bf16_tensor(ins[0], cur_x->view(0, x_chunk_b), {1, L, hidden_size_});
          set_bf16_tensor(ins[1], c_in_view, {1, conv_kernel_, conv_dim_});

          set_bf16_tensor(outs[0], pf_gdn_q_.view(0, k_chunk_b), {1, L, num_k_heads_, head_v_dim_});
          set_bf16_tensor(outs[1], pf_gdn_k_.view(0, k_chunk_b), {1, L, num_k_heads_, head_v_dim_});
          set_bf16_tensor(outs[2], pf_gdn_v_.view(0, v_chunk_b), {1, L, num_v_heads_, head_v_dim_});
          set_bf16_tensor(outs[3], pf_gdn_g_.view(0, g_chunk_b), {1, L, num_v_heads_});
          set_bf16_tensor(outs[4], pf_gdn_beta_.view(0, g_chunk_b), {1, L, num_v_heads_});
          set_bf16_tensor(outs[5], pf_gdn_z_.view(0, v_chunk_b), {1, L, num_v_heads_ * head_v_dim_});
          set_bf16_tensor(outs[6], c_out_view, {1, conv_kernel_, conv_dim_});

          if (!plan_.launch(bmrt_, pf_pre_[lid].name.c_str(), ins, 2, outs, 7, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for " + pf_pre_[lid].name);
            return false;
          }
        }

        // 2b. Shared weight-free static qwen35_pf_gdn (L=2048 via 4 x L=512)
        if (live) {
          if (!verify_recurrent(slot, lin_idx, live)) return false;
        } else {
          const int gdn_max = gdn_lens_.back();
          const int step_l = (gdn_chunk_by_len_.count(L) > 0) ? L : gdn_max;
          if (L % step_l != 0 || gdn_chunk_by_len_.count(step_l) == 0) {
            set_err("Unsupported GDN prefill L=" + std::to_string(L));
            return false;
          }
          const int C = gdn_chunk_by_len_[step_l];
          const auto& gc = *gdn_dev_consts_.at(C);
          const int halves = L / step_l;
          const size_t k_sb = static_cast<size_t>(step_l) * num_k_heads_ * head_v_dim_ * sizeof(uint16_t);
          const size_t v_sb = static_cast<size_t>(step_l) * num_v_heads_ * head_v_dim_ * sizeof(uint16_t);
          const size_t g_sb = static_cast<size_t>(step_l) * num_v_heads_ * sizeof(uint16_t);

          for (int h = 0; h < halves; ++h) {
            // Ping-pong rec between slot rec slice and pf_rec_tmp_ (avoid input==output aliasing!)
            bm_device_mem_t r_in = (h % 2 == 0) ? rec_view(slot, lin_idx) : pf_rec_tmp_.view();
            bm_device_mem_t r_out = (h % 2 == 0) ? pf_rec_tmp_.view() : rec_view(slot, lin_idx);
            bm_tensor_t ins[10]{};
            bm_tensor_t outs[2]{};
            set_bf16_tensor(ins[0], pf_gdn_q_.view(h * k_sb, k_sb), {1, step_l, num_k_heads_, head_v_dim_});
            set_bf16_tensor(ins[1], pf_gdn_k_.view(h * k_sb, k_sb), {1, step_l, num_k_heads_, head_v_dim_});
            set_bf16_tensor(ins[2], pf_gdn_v_.view(h * v_sb, v_sb), {1, step_l, num_v_heads_, head_v_dim_});
            set_bf16_tensor(ins[3], pf_gdn_g_.view(h * g_sb, g_sb), {1, step_l, num_v_heads_});
            set_bf16_tensor(ins[4], pf_gdn_beta_.view(h * g_sb, g_sb), {1, step_l, num_v_heads_});
            set_bf16_tensor(ins[5], r_in, {1, num_v_heads_, head_v_dim_, head_v_dim_});
            set_bf16_tensor(ins[6], gc.tril_t.view(), {C, C});
            set_bf16_tensor(ins[7], gc.tril_inc.view(), {1, 1, C, C});
            set_bf16_tensor(ins[8], gc.block_masks.view(), {gc.stop_step, 1, C, C});
            set_bf16_tensor(ins[9], gc.eye.view(), {1, 1, C, C});

            set_bf16_tensor(outs[0], pf_gdn_core_.view(h * v_sb, v_sb), {1, step_l, num_v_heads_, head_v_dim_});
            set_bf16_tensor(outs[1], r_out, {1, num_v_heads_, head_v_dim_, head_v_dim_});

            if (!plan_.launch(bmrt_, pf_gdn_.name.c_str(), ins, 10, outs, 2, true, false)) {
              set_err("bmrt_launch_tensor_ex failed for qwen35_pf_gdn");
              return false;
            }
          }
          if (halves % 2 == 1) {
            if (plan_.sync(bm_) != BM_SUCCESS ||
                !copy(rec_view(slot, lin_idx), pf_rec_tmp_.view(), rec_layer_bytes_) ||
                plan_.sync(bm_) != BM_SUCCESS) {
              set_err("Failed to commit GDN recurrent state after prefill");
              return false;
            }
          }
        }

        // 2c. pf_L{lid}_post (linear_norm * z_silu -> out_proj -> +res -> Dense SwiGLU MLP)
        {
          bm_tensor_t ins[3]{};
          bm_tensor_t outs[1]{};
          set_bf16_tensor(ins[0], cur_x->view(0, x_chunk_b), {1, L, hidden_size_});
          set_bf16_tensor(ins[1], pf_gdn_core_.view(0, v_chunk_b), {1, L, num_v_heads_, head_v_dim_});
          set_bf16_tensor(ins[2], pf_gdn_z_.view(0, v_chunk_b), {1, L, num_v_heads_ * head_v_dim_});
          set_bf16_tensor(outs[0], nxt_x->view(0, x_chunk_b), {1, L, hidden_size_});

          if (!plan_.launch(bmrt_, pf_post_[lid].name.c_str(), ins, 3, outs, 1, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for " + pf_post_[lid].name);
            return false;
          }
        }
        std::swap(cur_x, nxt_x);
      } else {
        // --- Full-Attention (FA) Layer ---
        const int fa_idx = stage_idx;
        const size_t kv_write_off = static_cast<size_t>(kv_len) * kv_row_bytes_;

        // 2a. pf_L{lid}_pre -> writes k_new, v_new directly into slot->hk/hv[fa_idx][kv_len..]
        {
          bm_tensor_t ins[3]{};
          bm_tensor_t outs[4]{};
          set_bf16_tensor(ins[0], cur_x->view(0, x_chunk_b), {1, L, hidden_size_});
          set_bf16_tensor(ins[1], pf_cos_.view(0, cos_chunk_b), {1, L, 1, rot_dim_});
          set_bf16_tensor(ins[2], pf_sin_.view(0, cos_chunk_b), {1, L, 1, rot_dim_});

          set_bf16_tensor(outs[0], pf_fa_q_.view(0, q_fa_chunk_b), {1, L, num_q_heads_, attn_head_dim_});
          set_bf16_tensor(outs[1], slot->hk[fa_idx].view(kv_write_off, kv_chunk_b), {1, L, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(outs[2], slot->hv[fa_idx].view(kv_write_off, kv_chunk_b), {1, L, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(outs[3], pf_fa_gate_.view(0, q_fa_chunk_b), {1, L, qdim_});

          if (!plan_.launch(bmrt_, pf_pre_[lid].name.c_str(), ins, 3, outs, 4, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for " + pf_pre_[lid].name);
            return false;
          }
        }

        // 2b. Shared static FA (zero-mask causal fast path OR tiled explicit mask)
        if (live) {
          if (verify_packed_fa) {
            const size_t kv_bytes = static_cast<size_t>(win) * kv_row_bytes_;
            bm_tensor_t args[10]{}, fa{};
            int ai = 0;
            set_bf16_tensor(args[ai++], pf_fa_q_.view(0, static_cast<size_t>(live) * 12288), {1, live, num_q_heads_, attn_head_dim_});
            set_bf16_tensor(args[ai++], verify_masks_.view(0, static_cast<size_t>(live) * win * 2), {1, live, 1, win});
            for (int r = 0; r < live; ++r) {
              set_bf16_tensor(args[ai++], slot->hk[fa_idx].view(0, kv_bytes), {1, win, num_kv_heads_, attn_head_dim_});
              set_bf16_tensor(args[ai++], slot->hv[fa_idx].view(0, kv_bytes), {1, win, num_kv_heads_, attn_head_dim_});
            }
            set_bf16_tensor(fa, pf_fa_out_.view(0, static_cast<size_t>(live) * 12288), {1, live, qdim_});
            if (!plan_.launch(bmrt_, batch_fa_by_b_[live].name.c_str(), args, ai, &fa, 1, true, false)) {
              set_err("bmrt_launch_tensor_ex failed for verify " + batch_fa_by_b_[live].name);
              return false;
            }
          } else {
            for (int r = 0; r < live; ++r) {
              const int w = pick_window(kv_len + r + 1, windows_);
              if (kv_pack_.info && batch_fa_.info) {
                bm_tensor_t args[4]{}, fa{};
                set_bf16_tensor(args[0], pf_fa_q_.view(r * 12288, 12288), {1, 1, 24, 256});
                set_bf16_tensor(args[1], slot->hk[fa_idx].view(0, w * kv_row_bytes_), {1, w, 4, 256});
                set_bf16_tensor(args[2], slot->hv[fa_idx].view(0, w * kv_row_bytes_), {1, w, 4, 256});
                set_bf16_tensor(args[3], verify_masks_.view(r * mask_stride_, w * 2), {1, 1, 1, w});
                set_bf16_tensor(fa, pf_fa_out_.view(r * 12288, 12288), {1, 1, 6144});
                if (!plan_.launch(bmrt_, batch_fa_.name.c_str(), args, 4, &fa, 1, true, false)) return false;
              } else {
                if (!fa_row(pf_fa_q_.view(r * 12288, 12288),
                            slot->hk[fa_idx].view(0, w * kv_row_bytes_),
                            slot->hv[fa_idx].view(0, w * kv_row_bytes_),
                            verify_masks_.view(r * mask_stride_, w * 2),
                            pf_fa_out_.view(r * 12288, 12288), w)) return false;
              }
            }
          }
        } else if (use_fa_causal) {
          const size_t total_kv_b = static_cast<size_t>(new_total) * kv_row_bytes_;
          bm_tensor_t ins[3]{};
          bm_tensor_t outs[1]{};
          set_bf16_tensor(ins[0], pf_fa_q_.view(0, q_fa_chunk_b), {1, L, num_q_heads_, attn_head_dim_});
          set_bf16_tensor(ins[1], slot->hk[fa_idx].view(0, total_kv_b), {1, new_total, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(ins[2], slot->hv[fa_idx].view(0, total_kv_b), {1, new_total, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(outs[0], pf_fa_out_.view(0, q_fa_chunk_b), {1, L, qdim_});

          if (!plan_.launch(bmrt_, pf_fa_causal_.name.c_str(), ins, 3, outs, 1, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for qwen35_pf_fa_causal");
            return false;
          }
        } else {
          const size_t mk_kv_b = static_cast<size_t>(fa_mk) * kv_row_bytes_;
          const size_t tile_q_b = static_cast<size_t>(fa_tile_mq) * qdim_ * sizeof(uint16_t);
          const size_t tile_mask_b = static_cast<size_t>(fa_tile_mq) * static_cast<size_t>(fa_mk) * sizeof(uint16_t);
          const int n_tiles = L / fa_tile_mq;
          if (n_tiles > 1 && pad == 0 && fa_idx > 0) {
            // Reset only the L changed columns [kv_len, kv_len + L) back to tile 0.
            reset_pf_causal_mask_window(kv_len, L, fa_tile_mq, fa_mk);
          }
          for (int t = 0; t < n_tiles; ++t) {
            if (n_tiles > 1) {
              if (t > 0) {
                if (plan_.sync(bm_) != BM_SUCCESS) {
                  set_err("bm_thread_sync failed between FA mask tiles");
                  return false;
                }
                if (pad == 0) {
                  advance_pf_causal_mask_tile(kv_len, t, fa_tile_mq, fa_mk);
                } else {
                  fill_pf_causal_mask(kv_len + t * fa_tile_mq, fa_tile_mq, fa_mk, pad);
                }
              } else if (pad != 0) {
                fill_pf_causal_mask(kv_len, fa_tile_mq, fa_mk, pad);
              }
            }
            bm_tensor_t ins[4]{};
            bm_tensor_t outs[1]{};
            set_bf16_tensor(ins[0], pf_fa_q_.view(t * tile_q_b, tile_q_b), {1, fa_tile_mq, num_q_heads_, attn_head_dim_});
            set_bf16_tensor(ins[1], slot->hk[fa_idx].view(0, mk_kv_b), {1, fa_mk, num_kv_heads_, attn_head_dim_});
            set_bf16_tensor(ins[2], slot->hv[fa_idx].view(0, mk_kv_b), {1, fa_mk, num_kv_heads_, attn_head_dim_});
            set_bf16_tensor(ins[3], pf_mask_.view(0, tile_mask_b), {1, 1, fa_tile_mq, fa_mk});
            set_bf16_tensor(outs[0], pf_fa_out_.view(t * tile_q_b, tile_q_b), {1, fa_tile_mq, qdim_});

            if (!plan_.launch(bmrt_, pf_fa_.name.c_str(), ins, 4, outs, 1, true, false)) {
              set_err("bmrt_launch_tensor_ex failed for qwen35_pf_fa");
              return false;
            }
          }
          if (n_tiles > 1 && plan_.sync(bm_) != BM_SUCCESS) {
            set_err("bm_thread_sync failed after tiled qwen35_pf_fa");
            return false;
          }
        }

        // 2c. pf_L{lid}_post (Sigmoid(gate) * fa -> o_proj -> +res -> Dense SwiGLU MLP)
        {
          bm_tensor_t ins[3]{};
          bm_tensor_t outs[1]{};
          set_bf16_tensor(ins[0], cur_x->view(0, x_chunk_b), {1, L, hidden_size_});
          set_bf16_tensor(ins[1], pf_fa_out_.view(0, q_fa_chunk_b), {1, L, qdim_});
          set_bf16_tensor(ins[2], pf_fa_gate_.view(0, q_fa_chunk_b), {1, L, qdim_});
          set_bf16_tensor(outs[0], nxt_x->view(0, x_chunk_b), {1, L, hidden_size_});

          if (!plan_.launch(bmrt_, pf_post_[lid].name.c_str(), ins, 3, outs, 1, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for " + pf_post_[lid].name);
            return false;
          }
        }
        std::swap(cur_x, nxt_x);
      }
    }

    if (live) {
      verify_output_ = cur_x;
      const size_t row = hidden_size_ * sizeof(uint16_t);
      const int lm_b = cb_packed_rec_ ? pick_cb_batch(live, batch_widths_) : -1;
      if (lm_b >= live && lm_b <= L && !batch_nets_[lm_b].empty()) {
        if (!run_lm_head(cur_x->view(0, static_cast<size_t>(lm_b) * row), predictions, nullptr, lm_b, live)) {
          return false;
        }
      } else {
        for (int r = 0; r < live; ++r) {
          if (!run_lm_head(cur_x->view(r * row, row), predictions + r, nullptr)) return false;
          if (r + 1 < live && predictions[r] != chunk_ids[r + 1]) break;
        }
      }
      return true;
    }
    if (pad) {
      // Compact K/V with non-overlapping copies via a dead GDN buffer.
      // Position IDs were computed without padding. Erase stale rows too.
      if (plan_.sync(bm_) != BM_SUCCESS) return false;
      const size_t bytes = (L - pad) * kv_row_bytes_;
      auto tmp = pf_gdn_v_.view(0, bytes);
      for (int i = 0; i < num_fa_; ++i) {
        for (auto* buf : {&slot->hk[i], &slot->hv[i]}) {
          if (!copy(tmp, buf->view(pad * kv_row_bytes_, bytes), bytes) ||
              plan_.sync(bm_) != BM_SUCCESS ||
              !copy(buf->view(0, bytes), tmp, bytes) ||
              plan_.sync(bm_) != BM_SUCCESS) return false;
        }
      }
      if (!zero_kv_tail(slot, L - pad, L)) return false;
    }
    slot->token_len = new_total - pad;
    slot->conv_parity = !slot->conv_parity;
    dec_mask_slot_id_ = -1;

    if (out_next_token || out_logits_opt) {
      const size_t last_row_off = static_cast<size_t>(L - 1) * hidden_size_ * sizeof(uint16_t);
      const size_t row_b = static_cast<size_t>(hidden_size_) * sizeof(uint16_t);
      int next_tok = 0;
      if (!run_lm_head(cur_x->view(last_row_off, row_b), &next_tok, out_logits_opt) ||
          !copy(slot->hidden.view(), cur_x->view(last_row_off, row_b), row_b)) return false;
      slot->hidden_valid = true;
      slot->last_next_token = next_tok;
      if (out_next_token) *out_next_token = next_tok;
    } else {
      if (plan_.sync(bm_) != BM_SUCCESS) {
        set_err("bm_thread_sync failed after prefill chunk");
        return false;
      }
    }
    return true;
  }

  void fill_pf_causal_mask(int history_len, int mq, int mk, int pad) {
    auto* dst = static_cast<uint16_t*>(pf_mask_.mapped);
    const uint16_t kNeg = f32_to_bf16(-10000.0f);
    for (int i = 0; i < mq; ++i) {
      uint16_t* row = dst + static_cast<size_t>(i) * mk;
      const int valid = std::min(mk, history_len + i + 1);
      if (valid > 0) std::memset(row, 0, static_cast<size_t>(valid) * sizeof(uint16_t));
      if (pad && valid > pad) std::fill_n(row, pad, kNeg);
      for (int j = valid; j < mk; ++j) row[j] = kNeg;
    }
    cpu_wc_barrier();
  }

  // Reset only the L chunk columns [history_len, history_len + L) back to tile 0.
  void reset_pf_causal_mask_window(int history_len, int L, int mq, int mk) {
    auto* dst = static_cast<uint16_t*>(pf_mask_.mapped);
    const uint16_t kNeg = f32_to_bf16(-10000.0f);
    const int end_col = std::min(mk, history_len + L);
    for (int i = 0; i < mq; ++i) {
      uint16_t* row = dst + static_cast<size_t>(i) * mk;
      const int valid = std::min(end_col, history_len + i + 1);
      if (valid > history_len) {
        std::memset(row + history_len, 0, static_cast<size_t>(valid - history_len) * sizeof(uint16_t));
      }
      for (int j = valid; j < end_col; ++j) row[j] = kNeg;
    }
    cpu_wc_barrier();
  }

  // Advance incremental mask from tile (t - 1) to tile t: only mq entries per row flip to 0.
  void advance_pf_causal_mask_tile(int history_len, int t, int mq, int mk) {
    auto* dst = static_cast<uint16_t*>(pf_mask_.mapped);
    for (int i = 0; i < mq; ++i) {
      const int prev_valid = std::min(mk, history_len + (t - 1) * mq + i + 1);
      const int cur_valid = std::min(mk, history_len + t * mq + i + 1);
      if (cur_valid > prev_valid) {
        uint16_t* row = dst + static_cast<size_t>(i) * mk;
        std::memset(row + prev_valid, 0, static_cast<size_t>(cur_valid - prev_valid) * sizeof(uint16_t));
      }
    }
    cpu_wc_barrier();
  }

  bm_device_mem_t rec_view(SessionSlot* s, int lin) const {
    return s->rec_stage[lin / 3].view(static_cast<size_t>(lin % 3) * rec_layer_bytes_, rec_layer_bytes_);
  }

  bm_device_mem_t ckpt_view(int k, int lin) const {
    return checkpoints_[k][lin / 3].view(static_cast<size_t>(lin % 3) * rec_layer_bytes_, rec_layer_bytes_);
  }

  bool run_kv_convert(SessionSlot* s, bool pack, int from_page, int num_pages) {
    if (num_pages <= 0) return true;
    const NetRef& net = pack ? kv_pack_ : kv_unpack_;
    if (!net.info || kv_page_rows_ <= 0) return true;
    const size_t page_bytes = static_cast<size_t>(kv_page_rows_) * kv_row_bytes_;
    int p = from_page;
    int rem = num_pages;
    while (rem > 0) {
      int chunk = 1;
      for (int c : kv_page_counts_) {
        if (c <= rem) {
          chunk = c;
          break;
        }
      }
      const size_t off_b = static_cast<size_t>(p) * page_bytes;
      const size_t len_b = static_cast<size_t>(chunk) * page_bytes;
      // Launch 4 independent K/V slabs per call across the selected cores (in-place).
      for (int f = 0; f < num_fa_; f += 2) {
        bm_tensor_t ins[4]{}, outs[4]{};
        bm_device_mem_t views[4] = {
            s->hk[f].view(off_b, len_b),
            s->hv[f].view(off_b, len_b),
            s->hk[f + 1].view(off_b, len_b),
            s->hv[f + 1].view(off_b, len_b),
        };
        for (int c = 0; c < 4; ++c) {
          set_bf16_tensor(ins[c], views[c], {chunk, kv_page_rows_, static_cast<int>(kv_row_bytes_ / 2)});
          set_bf16_tensor(outs[c], views[c], {chunk, kv_page_rows_, static_cast<int>(kv_row_bytes_ / 2)});
        }
        if (!plan_.launch(bmrt_, net.name.c_str(), ins, 4, outs, 4, true, false)) {
          set_err("bmrt_launch_tensor_ex failed for " + net.name);
          return false;
        }
      }
      p += chunk;
      rem -= chunk;
    }
    return true;
  }

  bool ensure_kv_packed(SessionSlot* s, int win) {
    if (!kv_pack_.info || kv_page_rows_ <= 0) return true;
    int need = kv_prefix_pages(win, windows_, kv_page_rows_);
    need = std::min(need, s->token_len / kv_page_rows_);
    if (s->packed_pages < need) {
      if (!run_kv_convert(s, /*pack=*/true, s->packed_pages, need - s->packed_pages)) return false;
      s->packed_pages = need;
    }
    return true;
  }

  bool ensure_kv_unpacked(SessionSlot* s) {
    if (!kv_unpack_.info || s->packed_pages <= 0) return true;
    if (!run_kv_convert(s, /*pack=*/false, 0, s->packed_pages)) return false;
    s->packed_pages = 0;
    return true;
  }

  std::string gain_path_;
  std::array<float, 5120> seed_gain_{};
  bool verify_ready_ = false;
  int draft_window_ = 0;
  std::array<std::vector<IonBuf>, 3> checkpoints_;
  IonBuf verify_masks_, conv_tmp_, draft_next_;
  size_t mask_stride_ = 0;
  IonBuf* verify_output_ = nullptr;

  std::array<std::vector<NetRef>, 9> batch_nets_;
  std::array<NetRef, 9> batch_fa_by_b_;
  std::array<NetRef, 5> verify_rec_by_b_;
  NetRef kv_pack_, kv_unpack_;
  std::vector<int> batch_widths_;
  std::array<bool, 9> cb_pack_conv_by_b_{};
  bool cb_packed_rec_ = false;
  int max_batch_ = 1;
  int kv_page_rows_ = 0;
  std::vector<int> kv_page_counts_;
  IonBuf batch_masks_, pad_, pf_fa_gate_next_;
  IonBuf batch_k_, batch_v_, batch_conv_in_, batch_conv_out_;
  IonBuf batch_fa_q_tmp_, batch_fa_out_tmp_;

  MRopeTable mrope_;

  // Shared Decode scratch
  IonBuf dec_x_a_;
  IonBuf dec_x_b_;
  IonBuf dec_qg_;
  IonBuf dec_cos_;
  IonBuf dec_sin_;

  // Shared Prefill scratch
  IonBuf pf_x_a_;
  IonBuf pf_x_b_;
  IonBuf pf_cos_;
  IonBuf pf_sin_;
  IonBuf pf_gdn_q_;
  IonBuf pf_gdn_k_;
  IonBuf pf_gdn_v_;
  IonBuf pf_gdn_g_;
  IonBuf pf_gdn_beta_;
  IonBuf pf_gdn_z_;
  IonBuf pf_gdn_core_;
  IonBuf pf_rec_tmp_;
  IonBuf pf_fa_q_;
  IonBuf pf_fa_gate_;
  IonBuf pf_fa_out_;
  IonBuf pf_mask_;

  // Adaptive MTP-1 gating parameters (defaults calibrated for CV84X6 Qwen3.8-27B).
  int mtp_max_pos_ = 4096;
  bool mtp_adaptive_ = true;
  float mtp_min_accept_ = 0.35f;
  int mtp_window_ = 8;
  int mtp_cooldown_steps_ = 16;

};

}  // namespace
}  // namespace q38
}  // namespace cv84x6

extern "C" {

void* cv_q38f_open(const char* bmodel_path, int dev_id, int eos_id, int capacity) {
  return cv_q38f_open_with_cores(bmodel_path, dev_id, eos_id, capacity, nullptr, 0, 0);
}

void* cv_q38f_open_with_cores(const char* bmodel_path, int dev_id, int eos_id,
                              int capacity, const int* ids, int count, int declared) {
  if (!bmodel_path || !*bmodel_path) {
    cv84x6::q38::Qwen38FastEngine::set_err("Empty bmodel_path");
    return nullptr;
  }
  auto eng = std::make_unique<cv84x6::q38::Qwen38FastEngine>();
  if (!eng->open(bmodel_path, dev_id, eos_id, capacity, ids, count, declared)) {
    return nullptr;
  }
  return eng.release();
}

int cv_q38f_speculate(void* handle, int seed, int k, int* predictions) {
  if (!handle) return -1;
  return static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->speculate(seed, k, predictions);
}

void cv_q38f_close(void* handle) {
  delete static_cast<cv84x6::q38::Qwen38FastEngine*>(handle);
}

const char* cv_q38f_last_error(void) { return cv84x6::q38::Qwen38FastEngine::error(); }

int cv_q38f_net_count(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->net_count() : 0;
}

const char* cv_q38f_net_name(void* handle, int index) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->net_name(index) : nullptr;
}

int cv_q38f_hidden_size(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->hidden_size() : 0;
}

int cv_q38f_vocab_size(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->vocab_size() : 0;
}

int cv_q38f_capacity(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->capacity() : 0;
}

int cv_q38f_max_batch(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->max_batch() : 0;
}

int cv_q38f_has_vision(void* handle) {
  return (handle && static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->has_vision()) ? 1 : 0;
}

int cv_q38f_vit_max_patches(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->vit_max_patches() : 0;
}

int cv_q38f_session_create(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->create_slot() : -1;
}

bool cv_q38f_session_destroy(void* handle, int slot_id) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->destroy_slot(slot_id) : false;
}

bool cv_q38f_session_select(void* handle, int slot_id) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->select_slot(slot_id) : false;
}

bool cv_q38f_reset(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->reset_active() : false;
}

int cv_q38f_length(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->active_length() : 0;
}

size_t cv_q38f_session_state_bytes(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->session_state_bytes() : 0;
}

size_t cv_q38f_kv_bytes_per_token(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->kv_bytes_per_token() : 0;
}

size_t cv_q38f_linear_state_bytes(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->linear_state_bytes() : 0;
}

bool cv_q38f_vit(void* handle, int num_patches,
                 const float* pixels, const int32_t* pos_ids,
                 const int32_t* pos_idx, const float* pos_weight,
                 uint16_t* out_bf16) {
  if (!handle) return false;
  return static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->run_vit(
      num_patches, pixels, pos_ids, pos_idx, pos_weight, out_bf16);
}

bool cv_q38f_append(void* handle,
                    const int32_t* token_ids, int count,
                    const int32_t* pos3_opt,
                    int num_images, const int32_t* img_offsets,
                    const int32_t* img_counts, const uint16_t* img_embeds_bf16,
                    int* out_next_token, float* out_logits_opt) {
  if (!handle) return false;
  return static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->append(
      token_ids, count, pos3_opt, num_images, img_offsets, img_counts, img_embeds_bf16,
      out_next_token, out_logits_opt);
}

bool cv_q38f_step_batch(void* handle, const int* slots, const int32_t* tokens,
                        int count, int* next, float* logits) {
  return handle && static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->step_batch(
      slots, tokens, count, next, logits);
}

size_t cv_q38f_snapshot_size(void* handle) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->snapshot_size() : 0;
}

bool cv_q38f_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->snapshot_save(dst, max_bytes, out_bytes) : false;
}

bool cv_q38f_snapshot_restore(void* handle, const uint8_t* src, size_t bytes) {
  return handle ? static_cast<cv84x6::q38::Qwen38FastEngine*>(handle)->snapshot_restore(src, bytes) : false;
}

}  // extern "C"
