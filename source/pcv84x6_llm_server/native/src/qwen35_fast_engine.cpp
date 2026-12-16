// Standalone Qwen3.5 Dense (9B / 4B) 128K static fused inference engine.
//
// Features:
//  - Auto-discovers hidden_size (4096 for 9B, 2560 for 4B), vocab_size (248320),
//    num_layers (32), static KV window ladder (256..131072 with +256 headroom),
//    prefill buckets (4..2048), GDN Schur-Apply buckets (4..1024, C=32),
//    causal & explicit-mask FA buckets, and static multi-bucket or legacy dynamic BF16 ViT.
//  - Half-layer shifted static Decode (`qwen35_shift_head`,
//    `qwen35_shift_stage_{0..6}`, `qwen35_shift_tail`) +
//    `qwen35_lm_head` with per-core TPU ArgMax readback (and optional full logits).
//  - CPU BF16/W8 embeddings (MAP_SHARED default for BF16, optional host/ION).
//  - Zero-copy ION mmap I/O (WC + dsb for CPU->TPU inputs, Cached + invalidate
//    for TPU->CPU outputs) & pure device ping-pong buffers between stages.
//  - Lazy-growing ION-resident KV buckets with sliding hardware tail-row zeroing
//    (`bm_memset_device_ext`), immune to 384 MiB 0x7FC0 ION NaN poisoning.
//  - O10 multi-slot ION SessionSlots (<0.05 ms pointer swap, 0 B leak on destroy)
//    and Host-RAM binary Snapshot/Restore for Prefix Cache.

#include "cv84x6_embed_table.h"
#include "cv84x6_dense.h"
#include "qwen35_fast_engine.h"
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
namespace q35 {
namespace {

using namespace cv84x6::dense;
using SessionSlot = dense::Slot<kSnapMagic>;

class Qwen35FastEngine final : public DenseRuntime<SessionSlot, kSnapMagic> {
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

    if (!load_embedding(bmodel_path, "CV_Q35F_EMBED_MEM", true)) {
      close();
      return false;
    }

    mrope_.init(rot_dim_, 10000000.0, {11, 11, 10});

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

  ~Qwen35FastEngine() { close(); }

  int capacity() const { return capacity_; }
  bool supports_batch() const { return !cb_widths_.empty(); }
  int max_batch() const { return cb_widths_.empty() ? 1 : cb_widths_.back(); }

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
    invalidate_batch_mask_cache();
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
    active_slot_->conv_parity = false;
    dec_mask_slot_id_ = -1;
    invalidate_batch_mask_cache();
    pf_fa_masks_ = {};
    return zero_slot_states(active_slot_, /*zero_kv_all=*/true);
  }

  bool append(const int32_t* token_ids, int count, const int32_t* pos3_opt,
              int num_images, const int32_t* img_offsets, const int32_t* img_counts,
              const uint16_t* img_embeds_bf16, int* out_next_token, float* out_logits_opt) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fault_ || !active_slot_ || !token_ids || count <= 0) {
      set_err(fault_ ? "Engine latched in hardware fault state; reload required" : "Invalid append arguments");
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

    // Plan batched prefill chunks via 1D DP
    std::vector<int> chunks = plan_prefill_chunks_dp(count, pf_lens_);
    if (!chunks.empty()) {
      if (active_slot_->packed_pages > 0 && !set_kv_pages(active_slot_, 0)) return false;
      const int target_kv = select_kv_capacity(active_slot_->kv_cap, active_slot_->token_len + count, windows_);
      if (target_kv > active_slot_->kv_cap && !grow_slot_kv(active_slot_, target_kv)) return false;
    }
    int consumed = 0;
    const int base_rope_pos = active_slot_->next_rope_pos;
    for (size_t ci = 0; ci < chunks.size(); ++ci) {
      const int L = chunks[ci];
      const bool is_last_overall = (consumed + L == count);
      if (!prefill_chunk(active_slot_, token_ids + consumed, L, consumed, count,
                         pos3_opt, base_rope_pos + consumed, img_row_for,
                         is_last_overall ? out_next_token : nullptr,
                         is_last_overall ? out_logits_opt : nullptr)) {
        return false;
      }
      consumed += L;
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
    const int limit = max_batch();
    if (fault_ || !ids || !tokens || !next || n < 1 || n > std::max(4, limit)) {
      set_err(fault_ ? "Engine latched in hardware fault state; reload required" : "Invalid decode batch");
      return false;
    }
    SessionSlot* rows[kMaxDecodeBatch]{};
    int windows[kMaxDecodeBatch]{};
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
      const int want_p = has_kv_pages_ ? packed_kv_pages(windows[i], windows_) : 0;
      if (rows[i]->packed_pages != want_p && !set_kv_pages(rows[i], want_p)) return false;
    }

    if (n == 1 || cb_widths_.empty() || n > limit) {
      for (int i = 0; i < n; ++i) {
        int pos = rows[i]->next_rope_pos;
        if (!decode_one_fast(rows[i], tokens[i], pos, pos, pos, nullptr, next + i,
                             logits ? logits + static_cast<size_t>(i) * vocab_size_ : nullptr)) return false;
        ++rows[i]->next_rope_pos;
      }
      return true;
    }

    if (has_segment_cb_) {
      return step_batch_segmented(rows, tokens, windows, n, next, logits);
    }

    const int b = n == 2 ? 2 : 4;
    const auto& nets = batch_nets_[b / 2 - 1];
    const size_t qbytes = qdim_ * sizeof(uint16_t);
    auto* x = static_cast<uint16_t*>(pf_x_a_.mapped);
    auto* cos = static_cast<uint16_t*>(pf_cos_.mapped);
    auto* sin = static_cast<uint16_t*>(pf_sin_.mapped);
    for (int i = 0; i < n; ++i) {
      embed_.lookup_bf16(tokens[i], x + i * hidden_size_);
      int p = rows[i]->next_rope_pos;
      mrope_.compute_3d_bf16(p, p, p, cos + i * rot_dim_, sin + i * rot_dim_);
      auto* mask = static_cast<uint16_t*>(batch_masks_.mapped) + static_cast<size_t>(i) * windows_.back();
      std::fill_n(mask, rows[i]->token_len + 1, 0);
      std::fill(mask + rows[i]->token_len + 1, mask + windows[i], f32_to_bf16(-10000.f));
    }
    if (n < b) {
      std::fill_n(x + n * hidden_size_, hidden_size_, 0);
      std::fill_n(cos + n * rot_dim_, rot_dim_, 0);
      std::fill_n(sin + n * rot_dim_, rot_dim_, 0);
      std::memset(static_cast<uint8_t*>(pf_fa_out_buf().mapped) + n * qbytes, 0, qbytes);
    }
    cpu_wc_barrier();
    IonBuf *cur = &pf_x_a_, *dst = &pf_x_b_;
    IonBuf *gate = &pf_fa_gate_buf(), *next_gate = &pf_fa_gate_next_;
    auto launch = [&](const NetRef& net, bm_tensor_t* in, int ni, bm_tensor_t* out, int no) {
      if (plan_.launch(bmrt_, net.name.c_str(), in, ni, out, no, true, false)) return true;
      plan_.sync(bm_);
      set_err("Batch launch failed: " + net.name);
      return false;
    };
    for (int s = 0; s <= num_stages_; ++s) {
      bm_tensor_t in[21]{}, out[15]{};
      int ni = 0, no = 0;
      set_bf16_tensor(in[ni++], cur->view(), {1, b, hidden_size_});
      set_bf16_tensor(out[no++], dst->view(), {1, b, hidden_size_});
      if (s) {
        set_bf16_tensor(in[ni++], pf_fa_out_buf().view(), {1, b, qdim_});
        set_bf16_tensor(in[ni++], gate->view(), {1, b, qdim_});
      }
      if (s == num_stages_) {
        if (!launch(nets[s], in, ni, out, no)) return false;
        std::swap(cur, dst);
        break;
      }
      set_bf16_tensor(in[ni++], pf_cos_.view(), {1, b, 1, rot_dim_});
      set_bf16_tensor(in[ni++], pf_sin_.view(), {1, b, 1, rot_dim_});
      set_bf16_tensor(out[no++], pf_fa_q_buf().view(), {1, b, num_q_heads_, attn_head_dim_});
      set_bf16_tensor(out[no++], next_gate->view(), {1, b, qdim_});
      for (int i = 0; i < b; ++i) {
        auto* r = rows[i];
        auto conv = [&](bool write) {
          if (!r) return pad_.view(write ? conv_stage_bytes_ : 0, conv_stage_bytes_);
          return (r->conv_parity != write ? r->conv_b : r->conv_a)[s].view();
        };
        set_bf16_tensor(in[ni++], conv(false), {3, conv_kernel_, conv_dim_});
        set_bf16_tensor(out[no++], conv(true), {3, conv_kernel_, conv_dim_});
        for (int j = 0; j < 3; ++j) {
          auto mem = r ? rec_layer_view(r, s * 3 + j)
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
      std::swap(cur, dst);
      std::swap(gate, next_gate);
      for (int i = 0; i < n; ++i) {
        const int w = windows[i];
        const size_t bytes = w * kv_row_bytes_;
        bm_tensor_t args[4]{}, fa{};
        set_bf16_tensor(args[0], pf_fa_q_buf().view(i * qbytes, qbytes), {1, 1, num_q_heads_, attn_head_dim_});
        set_bf16_tensor(args[1], rows[i]->hk[s].view(0, bytes), {1, w, num_kv_heads_, attn_head_dim_});
        set_bf16_tensor(args[2], rows[i]->hv[s].view(0, bytes), {1, w, num_kv_heads_, attn_head_dim_});
        set_bf16_tensor(args[3], batch_masks_.view(static_cast<size_t>(i) * windows_.back() * 2, w * 2), {1, 1, 1, w});
        set_bf16_tensor(fa, pf_fa_out_buf().view(i * qbytes, qbytes), {1, 1, qdim_});
        if (!launch(batch_fa_, args, 4, &fa, 1)) return false;
      }
    }
    if (!run_lm_head(cur->view(), next, logits, b, n)) return false;
    for (int i = 0; i < n; ++i) {
      ++rows[i]->token_len;
      ++rows[i]->next_rope_pos;
      rows[i]->conv_parity = !rows[i]->conv_parity;
      rows[i]->last_next_token = next[i];
    }
    return true;
  }

  bool snapshot_save(uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
    return save(dst, max_bytes, out_bytes, [this] {
      if (plan_.sync(bm_) != BM_SUCCESS) {
        set_err("bm_thread_sync failed before snapshot_save");
        return false;
      }
      return !active_slot_->packed_pages || set_kv_pages(active_slot_, 0);
    });
  }

  bool snapshot_restore(const uint8_t* src, size_t bytes) {
    auto grow = [this](SessionSlot* slot, int n) { return grow_slot_kv(slot, n); };
    return restore(src, bytes, grow, [this] {
      invalidate_batch_mask_cache();
    });
  }

 private:
  bm_device_mem_t rec_layer_view(const SessionSlot* slot, int lin_idx) const {
    const int stage = lin_idx / 3;
    const int off = lin_idx % 3;
    return slot->rec_stage[stage].view(static_cast<size_t>(off) * rec_layer_bytes_, rec_layer_bytes_);
  }

  IonBuf& pf_fa_q_buf() { return pf_gdn_v_; }
  IonBuf& pf_fa_gate_buf() { return pf_gdn_z_; }
  IonBuf& pf_fa_out_buf() { return pf_gdn_core_; }

  void invalidate_batch_mask_cache() {
    batch_mask_valid_ = false;
    batch_mask_n_ = 0;
  }

  int create_slot_locked() {
    return create_dense_slot(
        [](SessionSlot&) { return true; },
        [&](SessionSlot* s) {
          return grow_slot_kv(s, windows_.front()) && zero_slot_states(s, /*zero_kv_all=*/false);
        });
  }

  bool discover_architecture(int req_capacity) {
    if (!discover_dense(req_capacity, &fa_mask_stages_)) return false;

    // Optional in-place 2048-row KV page pack/unpack graphs
    has_kv_pages_ = false;
    kv_pack_ = {};
    kv_unpack_ = {};
    if (net_map_.count("qwen35_kv_pack") || net_map_.count("qwen35_kv_unpack")) {
      if (!find_req("qwen35_kv_pack", kv_pack_) || !find_req("qwen35_kv_unpack", kv_unpack_)) return false;
      for (const auto* net : {kv_pack_.info, kv_unpack_.info}) {
        if (net->stage_num != 5 || net->input_num != 4 || net->output_num != 4) {
          set_err("Invalid qwen35 KV pack/unpack stage count");
          return false;
        }
        for (int s = 0; s < 5; ++s) {
          const int pages = 1 << s;
          for (int j = 0; j < 4; ++j) {
            const auto& ish = net->stages[s].input_shapes[j];
            const auto& osh = net->stages[s].output_shapes[j];
            if (net->input_dtypes[j] != BM_BFLOAT16 || net->output_dtypes[j] != BM_BFLOAT16 ||
                ish.num_dims != 3 || osh.num_dims != 3 ||
                ish.dims[0] != pages || ish.dims[1] != kKvPageRows || ish.dims[2] != 1024 ||
                osh.dims[0] != pages || osh.dims[1] != kKvPageRows || osh.dims[2] != 1024) {
              set_err("Invalid qwen35 KV pack/unpack tensor layout");
              return false;
            }
          }
        }
      }
      has_kv_pages_ = true;
    }

    // Continuous batching discovery: upgraded segmented B=2..8 OR legacy B=2/4
    cb_widths_.clear();
    has_segment_cb_ = false;
    batch_fa_ = {};
    cb_fa_packed_.fill({});
    for (auto& v : cb_seg_) v.clear();
    for (auto& v : cb_pre_) v.clear();
    cb_tail_.fill({});
    cb_lm_.fill({});
    if (net_map_.count("qwen35_cb_fa")) {
      if (!find_req("qwen35_cb_fa", batch_fa_) || max_pf_len_ < 4) return false;
      if (net_map_.count("qwen35_cb_segment_0_b2")) {
        has_segment_cb_ = true;
        for (int b = 2; b <= kMaxDecodeBatch; ++b) {
          const std::string sfx = "_b" + std::to_string(b);
          if (!net_map_.count("qwen35_cb_segment_0" + sfx)) continue;
          cb_seg_[b].resize(num_stages_);
          for (int s = 0; s < num_stages_; ++s) {
            if (!find_req("qwen35_cb_segment_" + std::to_string(s) + sfx, cb_seg_[b][s])) return false;
          }
          if (b > 4) {
            cb_pre_[b].resize(num_stages_);
            for (int s = 0; s < num_stages_; ++s) {
              if (!find_req("qwen35_cb_pre_" + std::to_string(s) + sfx, cb_pre_[b][s])) return false;
            }
          }
          if (!find_req("qwen35_cb_" + std::to_string(num_stages_) + sfx, cb_tail_[b])) return false;
          if (!find_req("qwen35_cb_lm" + sfx, cb_lm_[b]) ||
              !valid_lm_head(cb_lm_[b].info, b, hidden_size_, logits_chunk_) ||
              cb_lm_[b].info->output_dtypes[shards_] != lm_am_val_dtype_ ||
              cb_lm_[b].info->output_dtypes[shards_ + 1] != lm_am_idx_dtype_) {
            return false;
          }
          auto it_pfa = net_map_.find("qwen35_cb_fa" + sfx);
          if (it_pfa != net_map_.end() && it_pfa->second) {
            cb_fa_packed_[b] = {"qwen35_cb_fa" + sfx, it_pfa->second};
          }
          cb_widths_.push_back(b);
        }
      } else {
        for (int b : {2, 4}) {
          auto& nets = batch_nets_[b / 2 - 1];
          nets.resize(num_stages_ + 2);
          const auto suffix = "_b" + std::to_string(b);
          for (int s = 0; s <= num_stages_; ++s)
            if (!find_req("qwen35_cb_" + std::to_string(s) + suffix, nets[s])) return false;
          if (!find_req("qwen35_cb_lm" + suffix, nets.back()) ||
              !valid_lm_head(nets.back().info, b, hidden_size_, logits_chunk_) ||
              nets.back().info->output_dtypes[shards_] != lm_am_val_dtype_ ||
              nets.back().info->output_dtypes[shards_ + 1] != lm_am_idx_dtype_) return false;
          cb_lm_[b] = nets.back();
          cb_widths_.push_back(b);
        }
      }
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

    const size_t rows = static_cast<size_t>(max_batch());
    if (batch_fa_.info) {
      const size_t mask_stride = align_4k(static_cast<size_t>(windows_.back()) * sizeof(uint16_t));
      if (!batch_masks_.alloc(bm_, rows * mask_stride, true, false)) {
        return false;
      }
      if (!has_segment_cb_) {
        if (!pf_fa_gate_next_.alloc(bm_, rows * qdim_ * sizeof(uint16_t)) ||
            !pad_.alloc(bm_, 2 * conv_stage_bytes_ + 3 * rec_layer_bytes_ + 2 * kv_row_bytes_) ||
            !device_zero(bm_, pad_.mem) || plan_.sync(bm_) != BM_SUCCESS) {
          return false;
        }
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

    // Batched Prefill scratch (reused across all layers & sessions; FA buffers alias GDN buffers -> -48 MiB ION!)
    if (max_pf_len_ > 0) {
      const size_t kdim = static_cast<size_t>(num_k_heads_) * head_v_dim_;
      const size_t vdim = static_cast<size_t>(num_v_heads_) * head_v_dim_;
      const size_t shared_fa_b = std::max(max_l * vdim, max_l * static_cast<size_t>(qdim_)) * sizeof(uint16_t);
      const size_t x_buf_b = std::max(max_l * h_b, rows * (static_cast<size_t>(hidden_size_) + 2u * qdim_) * sizeof(uint16_t));
      if (!pf_x_a_.alloc(bm_, x_buf_b, true, false) ||
          !pf_x_b_.alloc(bm_, x_buf_b, false, false) ||
          !pf_cos_.alloc(bm_, max_l * rot_b, true, false) ||
          !pf_sin_.alloc(bm_, max_l * rot_b, true, false) ||
          !pf_gdn_q_.alloc(bm_, max_l * kdim * sizeof(uint16_t), false, false) ||
          !pf_gdn_k_.alloc(bm_, max_l * kdim * sizeof(uint16_t), false, false) ||
          !pf_gdn_v_.alloc(bm_, shared_fa_b, false, false) ||
          !pf_gdn_g_.alloc(bm_, max_l * num_v_heads_ * sizeof(uint16_t), false, false) ||
          !pf_gdn_beta_.alloc(bm_, max_l * num_v_heads_ * sizeof(uint16_t), false, false) ||
          !pf_gdn_z_.alloc(bm_, shared_fa_b, false, false) ||
          !pf_gdn_core_.alloc(bm_, shared_fa_b, batch_fa_.info != nullptr && !has_segment_cb_, false) ||
          !pf_rec_tmp_.alloc(bm_, rec_layer_bytes_, false, false)) {
        return false;
      }
      if (max_pf_mask_bytes_ > 0) {
        pf_mask_stride_ = align_4k(max_pf_mask_bytes_);
        if (!pf_mask_.alloc(bm_, pf_mask_stride_ * pf_fa_masks_.size(), true, false)) {
          return false;
        }
        pf_fa_masks_ = {};
        pf_mask_in_flight_ = false;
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
    pf_mask_.free();
    pf_mask_stride_ = 0;
    pf_fa_masks_ = {};
    pf_mask_in_flight_ = false;
    invalidate_batch_mask_cache();
    gdn_dev_consts_.clear();
    vit_in_px_.free();
    vit_in_pid_.free();
    vit_in_pidx_.free();
    vit_in_pw_.free();
    vit_in_mask_.free();
    vit_out_.free();
  }

  bool set_kv_pages(SessionSlot* slot, int want) {
    if (!has_kv_pages_ || want == slot->packed_pages) return true;
    const size_t page_bytes = static_cast<size_t>(kKvPageRows) * kv_row_bytes_;
    const int end = std::max(want, slot->packed_pages);
    const NetRef& net = (want > slot->packed_pages) ? kv_pack_ : kv_unpack_;
    if (!net.info || want < 0 || end > slot->token_len / kKvPageRows || end > slot->kv_cap / kKvPageRows) {
      set_err("Invalid Qwen3.5 KV page transition");
      return false;
    }
    if (plan_.sync(bm_) != BM_SUCCESS) {
      set_err("bm_thread_sync failed before KV paging");
      return false;
    }
    for (int lo = std::min(want, slot->packed_pages); lo < end;) {
      int st = 4;
      while ((1 << st) > end - lo) --st;
      const int pages = 1 << st;
      const size_t chunk_bytes = static_cast<size_t>(pages) * page_bytes;
      for (int f = 0; f < num_fa_; f += 2) {
        bm_tensor_t ins[4]{}, outs[4]{};
        for (int j = 0; j < 4; ++j) {
          const int fa = f + (j / 2);
          auto mem = ((j % 2) ? slot->hv[fa] : slot->hk[fa]).view(static_cast<size_t>(lo) * page_bytes, chunk_bytes);
          set_bf16_tensor(ins[j], mem, {pages, kKvPageRows, 1024});
          set_bf16_tensor(outs[j], mem, {pages, kKvPageRows, 1024});
        }
        if (!plan_.launch(bmrt_, net.name.c_str(), ins, 4, outs, 4, true, false)) {
          fault_ = true;
          set_err("bmrt_launch_tensor_ex failed for " + net.name);
          return false;
        }
      }
      lo += pages;
    }
    if (plan_.sync(bm_) != BM_SUCCESS) {
      fault_ = true;
      set_err("bm_thread_sync failed after KV paging");
      return false;
    }
    slot->packed_pages = want;
    return true;
  }

  bool zero_slot_states(SessionSlot* slot, bool zero_kv_all) {
    int pending = 0;
    for (int s = 0; s < num_stages_; ++s) {
      if (!device_zero(bm_, slot->rec_stage[s].view()) ||
          !device_zero(bm_, slot->conv_a[s].view()) ||
          !device_zero(bm_, slot->conv_b[s].view())) {
        set_err("Zeroing GDN/conv state failed");
        return false;
      }
      pending += 3;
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

    std::vector<IonBuf> new_hk(num_fa_), new_hv(num_fa_);
    for (int f = 0; f < num_fa_; ++f) {
      if (!new_hk[f].alloc(bm_, new_bytes) || !new_hv[f].alloc(bm_, new_bytes)) {
        return false;
      }
    }
    if (keep_rows > 0) {
      if (plan_.sync(bm_) != BM_SUCCESS) return false;
      for (int f = 0; f < num_fa_; ++f) {
        if (bm_memcpy_d2d_byte(bm_, new_hk[f].mem, 0, slot->hk[f].mem, 0, keep_bytes) != BM_SUCCESS ||
            bm_memcpy_d2d_byte(bm_, new_hv[f].mem, 0, slot->hv[f].mem, 0, keep_bytes) != BM_SUCCESS) {
          set_err("bm_memcpy_d2d_byte failed growing KV");
          return false;
        }
        if (((f + 1) % 4) == 0 || f + 1 == num_fa_) {
          if (plan_.sync(bm_) != BM_SUCCESS) return false;
        }
      }
    }
    // Zero newly allocated tail [keep_rows .. new_cap) so poisoned ION bytes never reach FA!
    const size_t tail_off = keep_bytes;
    const size_t tail_len = new_bytes - keep_bytes;
    if (tail_len > 0) {
      for (int f = 0; f < num_fa_; ++f) {
        if (!device_zero(bm_, new_hk[f].view(tail_off, tail_len)) ||
            !device_zero(bm_, new_hv[f].view(tail_off, tail_len))) {
          set_err("Zeroing newly grown KV tail failed");
          return false;
        }
        if (((f + 1) % 4) == 0 || f + 1 == num_fa_) {
          if (plan_.sync(bm_) != BM_SUCCESS) return false;
        }
      }
    }
    slot->hk = std::move(new_hk);
    slot->hv = std::move(new_hv);
    slot->kv_cap = new_cap;
    return true;
  }

  bool run_lm_head(const bm_device_mem_t& hidden, int* next, float* logits,
                   int batch = 1, int active = 1) {
    const NetRef& lm = batch == 1 ? lm_head_ : cb_lm_[batch];
    return project(lm, hidden, next, logits, batch, active);
  }

  bool step_batch_segmented(SessionSlot* const* rows, const int32_t* tokens, const int* windows,
                            int n, int* next, float* logits) {
    // Stably sort internal execution rows by decode window so every window group is 100% contiguous.
    int perm[kMaxDecodeBatch]{};
    for (int i = 0; i < n; ++i) perm[i] = i;
    std::stable_sort(perm, perm + n, [&](int a, int b) { return windows[a] < windows[b]; });

    SessionSlot* srows[kMaxDecodeBatch]{};
    int swins[kMaxDecodeBatch]{};
    for (int p = 0; p < n; ++p) {
      srows[p] = rows[perm[p]];
      swins[p] = windows[perm[p]];
    }
    const auto groups = group_batch_windows(swins, n);

    // Prepare embeddings and M-RoPE in WC-mapped ION (sorted row order).
    auto* x = static_cast<uint16_t*>(pf_x_a_.mapped);
    auto* cos = static_cast<uint16_t*>(pf_cos_.mapped);
    auto* sin = static_cast<uint16_t*>(pf_sin_.mapped);
    for (int p = 0; p < n; ++p) {
      embed_.lookup_bf16(tokens[perm[p]], x + static_cast<size_t>(p) * hidden_size_);
      const int rp = srows[p]->next_rope_pos;
      mrope_.compute_3d_bf16(rp, rp, rp, cos + static_cast<size_t>(p) * rot_dim_,
                             sin + static_cast<size_t>(p) * rot_dim_);
    }

    // Prepare per-group decode masks with 4096-byte aligned base addresses for every
    // independently tagged FA mask (avoids CV84X6 mixed 64/256-window unaligned-mask stall)
    // and O(n) incremental update on steady-state steps.
    const size_t mask_stride = align_4k(static_cast<size_t>(windows_.back()) * sizeof(uint16_t));
    size_t row_mask_off[kMaxDecodeBatch]{};
    {
      for (size_t gi = 0; gi < groups.size(); ++gi) {
        const auto& g = groups[gi];
        const int row0 = g.indices[0];
        const bool packed = (g.count >= 2 && cb_fa_packed_[g.count].info != nullptr);
        const size_t group_base = static_cast<size_t>(row0) * mask_stride;
        for (int j = 0; j < g.count; ++j) {
          row_mask_off[row0 + j] = packed
                                       ? (group_base + static_cast<size_t>(j) * static_cast<size_t>(g.win) * sizeof(uint16_t))
                                       : (static_cast<size_t>(row0 + j) * mask_stride);
        }
      }
      bool can_inc = batch_mask_valid_ && (batch_mask_n_ == n);
      for (int p = 0; can_inc && p < n; ++p) {
        if (batch_mask_slot_ids_[p] != srows[p]->id ||
            batch_mask_wins_[p] != swins[p] ||
            batch_mask_valids_[p] != srows[p]->token_len ||
            batch_mask_offs_[p] != row_mask_off[p]) {
          can_inc = false;
        }
      }
      auto* mbase = static_cast<uint16_t*>(batch_masks_.mapped);
      const uint16_t kNeg = f32_to_bf16(-10000.0f);
      if (can_inc) {
        for (int p = 0; p < n; ++p) {
          uint16_t* row = mbase + row_mask_off[p] / sizeof(uint16_t);
          row[srows[p]->token_len] = 0u;
          batch_mask_valids_[p] = srows[p]->token_len + 1;
        }
      } else {
        for (int p = 0; p < n; ++p) {
          uint16_t* row = mbase + row_mask_off[p] / sizeof(uint16_t);
          const int valid = srows[p]->token_len + 1;
          std::fill_n(row, valid, uint16_t{0});
          std::fill(row + valid, row + swins[p], kNeg);
          batch_mask_slot_ids_[p] = srows[p]->id;
          batch_mask_wins_[p] = swins[p];
          batch_mask_valids_[p] = valid;
          batch_mask_offs_[p] = row_mask_off[p];
        }
        batch_mask_n_ = n;
        batch_mask_valid_ = true;
      }
    }
    cpu_wc_barrier();

    const int rows_h = hidden_size_ / 512;
    const size_t x_b = static_cast<size_t>(n) * hidden_size_ * sizeof(uint16_t);
    const size_t q_b = static_cast<size_t>(n) * qdim_ * sizeof(uint16_t);
    const size_t qbytes = static_cast<size_t>(qdim_) * sizeof(uint16_t);
    const size_t fa_off = x_b;
    const size_t gate_off = x_b + q_b;
    const size_t xfg_b = x_b + 2u * q_b;
    const size_t cos_b = static_cast<size_t>(n) * rot_dim_ * sizeof(uint16_t);
    const bool merged = (n <= 4);

    IonBuf* cur = &pf_x_a_;
    IonBuf* nxt = &pf_x_b_;
    auto launch = [&](const NetRef& net, bm_tensor_t* in, int ni, bm_tensor_t* out, int no) {
      if (plan_.launch(bmrt_, net.name.c_str(), in, ni, out, no, true, false)) return true;
      plan_.sync(bm_);
      invalidate_batch_mask_cache();
      set_err("Batch launch failed: " + net.name);
      return false;
    };

    for (int s = 0; s < num_stages_; ++s) {
      bm_tensor_t in[20]{}, out[20]{};
      int ni = 0, no = 0;
      if (s == 0) {
        set_bf16_tensor(in[ni++], cur->view(0, x_b), {1, n, hidden_size_});
      } else {
        set_bf16_tensor(in[ni++], cur->view(0, xfg_b), {1, (rows_h + 16) * n, 512});
      }
      set_bf16_tensor(out[no++], nxt->view(0, x_b), {1, n, hidden_size_});

      for (int p = 0; p < n; ++p) {
        auto* r = srows[p];
        auto& cin = r->conv_parity ? r->conv_b : r->conv_a;
        auto& cout = r->conv_parity ? r->conv_a : r->conv_b;
        set_bf16_tensor(in[ni++], cin[s].view(), {3, conv_kernel_, conv_dim_});
        set_bf16_tensor(in[ni++], r->rec_stage[s].view(), {3, num_v_heads_, head_v_dim_, head_v_dim_});
        set_bf16_tensor(out[no++], cout[s].view(), {3, conv_kernel_, conv_dim_});
      }
      if (merged) {
        set_bf16_tensor(in[ni++], pf_cos_.view(0, cos_b), {1, n, 1, rot_dim_});
        set_bf16_tensor(in[ni++], pf_sin_.view(0, cos_b), {1, n, 1, rot_dim_});
        set_bf16_tensor(out[no++], pf_fa_q_buf().view(0, q_b), {1, n, num_q_heads_, attn_head_dim_});
        set_bf16_tensor(out[no++], nxt->view(gate_off, q_b), {1, n, qdim_});
        for (int p = 0; p < n; ++p) {
          auto* r = srows[p];
          const size_t kv_off = static_cast<size_t>(r->token_len) * kv_row_bytes_;
          set_bf16_tensor(out[no++], r->hk[s].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(out[no++], r->hv[s].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});
        }
      }
      if (!launch(cb_seg_[n][s], in, ni, out, no)) return false;

      if (!merged) {
        bm_tensor_t pin[3]{}, pout[2 + 2 * kMaxDecodeBatch]{};
        int pno = 0;
        set_bf16_tensor(pin[0], nxt->view(0, x_b), {1, n, hidden_size_});
        set_bf16_tensor(pin[1], pf_cos_.view(0, cos_b), {1, n, 1, rot_dim_});
        set_bf16_tensor(pin[2], pf_sin_.view(0, cos_b), {1, n, 1, rot_dim_});
        set_bf16_tensor(pout[pno++], pf_fa_q_buf().view(0, q_b), {1, n, num_q_heads_, attn_head_dim_});
        set_bf16_tensor(pout[pno++], nxt->view(gate_off, q_b), {1, n, qdim_});
        for (int p = 0; p < n; ++p) {
          auto* r = srows[p];
          const size_t kv_off = static_cast<size_t>(r->token_len) * kv_row_bytes_;
          set_bf16_tensor(pout[pno++], r->hk[s].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(pout[pno++], r->hv[s].view(kv_off, kv_row_bytes_), {1, 1, num_kv_heads_, attn_head_dim_});
        }
        if (!launch(cb_pre_[n][s], pin, 3, pout, pno)) return false;
      }

      // Launch 1 packed qwen35_cb_fa_b{k} per contiguous window group (1 launch/layer when homogeneous!).
      for (size_t gi = 0; gi < groups.size(); ++gi) {
        const auto& g = groups[gi];
        const int row0 = g.indices[0];
        const int k = g.count;
        const int w = g.win;
        const size_t w_kv_b = static_cast<size_t>(w) * kv_row_bytes_;
        const size_t w_m_b = static_cast<size_t>(w) * sizeof(uint16_t);
        if (k >= 2 && cb_fa_packed_[k].info) {
          bm_tensor_t fin[2 + 2 * kMaxDecodeBatch]{}, fout{};
          set_bf16_tensor(fin[0], pf_fa_q_buf().view(row0 * qbytes, k * qbytes), {1, k, num_q_heads_, attn_head_dim_});
          set_bf16_tensor(fin[1], batch_masks_.view(row_mask_off[row0], k * w_m_b), {1, k, 1, w});
          for (int j = 0; j < k; ++j) {
            auto* r = srows[row0 + j];
            set_bf16_tensor(fin[2 + 2 * j], r->hk[s].view(0, w_kv_b), {1, w, num_kv_heads_, attn_head_dim_});
            set_bf16_tensor(fin[3 + 2 * j], r->hv[s].view(0, w_kv_b), {1, w, num_kv_heads_, attn_head_dim_});
          }
          set_bf16_tensor(fout, nxt->view(fa_off + row0 * qbytes, k * qbytes), {1, k, qdim_});
          if (!launch(cb_fa_packed_[k], fin, 2 + 2 * k, &fout, 1)) return false;
        } else {
          for (int j = 0; j < k; ++j) {
            const int p = row0 + j;
            bm_tensor_t args[4]{}, fa{};
            set_bf16_tensor(args[0], pf_fa_q_buf().view(p * qbytes, qbytes), {1, 1, num_q_heads_, attn_head_dim_});
            set_bf16_tensor(args[1], srows[p]->hk[s].view(0, w_kv_b), {1, w, num_kv_heads_, attn_head_dim_});
            set_bf16_tensor(args[2], srows[p]->hv[s].view(0, w_kv_b), {1, w, num_kv_heads_, attn_head_dim_});
            set_bf16_tensor(args[3], batch_masks_.view(row_mask_off[p], w_m_b), {1, 1, 1, w});
            set_bf16_tensor(fa, nxt->view(fa_off + p * qbytes, qbytes), {1, 1, qdim_});
            if (!launch(batch_fa_, args, 4, &fa, 1)) return false;
          }
        }
      }
      std::swap(cur, nxt);
    }

    // Tail post stage qwen35_cb_8_b{n}
    {
      bm_tensor_t tin[3]{}, tout{};
      set_bf16_tensor(tin[0], cur->view(0, x_b), {1, n, hidden_size_});
      set_bf16_tensor(tin[1], cur->view(fa_off, q_b), {1, n, qdim_});
      set_bf16_tensor(tin[2], cur->view(gate_off, q_b), {1, n, qdim_});
      set_bf16_tensor(tout, nxt->view(0, x_b), {1, n, hidden_size_});
      if (!launch(cb_tail_[n], tin, 3, &tout, 1)) return false;
      std::swap(cur, nxt);
    }

    int raw_next[kMaxDecodeBatch]{};
    std::vector<float> raw_logits;
    if (logits) raw_logits.resize(static_cast<size_t>(n) * vocab_size_);
    if (!run_lm_head(cur->view(0, x_b), raw_next, logits ? raw_logits.data() : nullptr, n, n)) {
      invalidate_batch_mask_cache();
      return false;
    }
    for (int p = 0; p < n; ++p) {
      const int orig = perm[p];
      next[orig] = raw_next[p];
      if (logits) {
        std::memcpy(logits + static_cast<size_t>(orig) * vocab_size_,
                    raw_logits.data() + static_cast<size_t>(p) * vocab_size_,
                    static_cast<size_t>(vocab_size_) * sizeof(float));
      }
      ++srows[p]->token_len;
      ++srows[p]->next_rope_pos;
      srows[p]->conv_parity = !srows[p]->conv_parity;
      srows[p]->last_next_token = raw_next[p];
    }
    return true;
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
    const int want_pages = has_kv_pages_ ? packed_kv_pages(win, windows_) : 0;
    if (slot->packed_pages != want_pages && !set_kv_pages(slot, want_pages)) return false;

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
      set_bf16_tensor(ins[2], rec_layer_view(slot, 0), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[3], rec_layer_view(slot, 1), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[4], rec_layer_view(slot, 2), {1, num_v_heads_, head_v_dim_, head_v_dim_});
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
      set_bf16_tensor(ins[6], rec_layer_view(slot, rec_base + 0), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[7], rec_layer_view(slot, rec_base + 1), {1, num_v_heads_, head_v_dim_, head_v_dim_});
      set_bf16_tensor(ins[8], rec_layer_view(slot, rec_base + 2), {1, num_v_heads_, head_v_dim_, head_v_dim_});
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

    // 4. Launch qwen35_shift_tail (L31_FA_Post, Zero-Concat mk=win)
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
      if (!run_lm_head(cur_x->view(), &next_tok, out_logits_opt)) return false;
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
                     int* out_next_token, float* out_logits_opt) {
    const int kv_len = slot->token_len;
    const int new_total = kv_len + L;
    if (slot->packed_pages > 0 && !set_kv_pages(slot, 0)) return false;

    // Determine FA strategy once for all 8 FA layers in this chunk:
    // Fast path: exact causal (L, kv_len + L) in qwen35_pf_fa_causal (0 mask bandwidth!)
    const bool use_fa_causal = (pf_fa_causal_.info != nullptr &&
                                fa_causal_set_.count({L, new_total}) > 0);
    struct FaSlice {
      int off = 0;
      int mq = 0;
      int mk = 0;
      int valid = 0;
    };
    std::vector<FaSlice> fa_slices;
    int need_kv = new_total;
    if (!use_fa_causal) {
      int off = 0;
      while (off < L) {
        const int rem = L - off;
        const int st = select_prefill_fa(fa_mask_stages_, rem, max_pf_len_ - off, new_total);
        if (st < 0) {
          set_err("No qwen35_pf_fa bucket fits rem=" + std::to_string(rem) + " mk>=" + std::to_string(new_total));
          return false;
        }
        const int mq = fa_mask_stages_[st].mq;
        const int mk = fa_mask_stages_[st].mk;
        const int valid = std::min(mq, rem);
        fa_slices.push_back(FaSlice{off, mq, mk, valid});
        need_kv = std::max(need_kv, mk);
        off += valid;
      }
    }
    const int win = pick_window(need_kv, windows_);
    if (win < 0) {
      set_err("Prefill chunk exceeds compiled KV windows");
      return false;
    }
    if (slot->kv_cap < std::max(win, need_kv)) {
      if (!grow_slot_kv(slot, std::max(win, need_kv))) return false;
    }

    // 1. Fill embeddings [1, L, H] + M-RoPE cos/sin [1, L, 1, rot_dim] in WC-mapped ION
    auto* x_dst = static_cast<uint16_t*>(pf_x_a_.mapped);
    auto* cos_dst = static_cast<uint16_t*>(pf_cos_.mapped);
    auto* sin_dst = static_cast<uint16_t*>(pf_sin_.mapped);
    for (int i = 0; i < L; ++i) {
      const uint16_t* img_r = img_row_for(tok_base_in_call + i);
      if (img_r) {
        std::memcpy(x_dst + static_cast<size_t>(i) * hidden_size_, img_r,
                    static_cast<size_t>(hidden_size_) * sizeof(uint16_t));
      } else {
        embed_.lookup_bf16(chunk_ids[i], x_dst + static_cast<size_t>(i) * hidden_size_);
      }
      int32_t pt, ph, pw;
      if (pos3_opt) {
        pt = pos3_opt[0 * total_call_count + tok_base_in_call + i];
        ph = pos3_opt[1 * total_call_count + tok_base_in_call + i];
        pw = pos3_opt[2 * total_call_count + tok_base_in_call + i];
      } else {
        pt = ph = pw = abs_pos_base + i;
      }
      mrope_.compute_3d_bf16(pt, ph, pw,
                             cos_dst + static_cast<size_t>(i) * rot_dim_,
                             sin_dst + static_cast<size_t>(i) * rot_dim_);
    }
    cpu_wc_barrier();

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

    // 2. Run all 32 layers in static Batched Prefill
    for (int lid = 0; lid < num_layers_; ++lid) {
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

        // 2b. Shared weight-free static qwen35_pf_gdn (direct L=64..2048 on upgraded volumes)
        {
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
          const bm_device_mem_t rec_mem = rec_layer_view(slot, lin_idx);
          const bool in_place = (halves == 1 && has_kv_pages_ && step_l >= 64);

          for (int h = 0; h < halves; ++h) {
            bm_device_mem_t r_in = in_place ? rec_mem : ((h % 2 == 0) ? rec_mem : pf_rec_tmp_.view());
            bm_device_mem_t r_out = in_place ? rec_mem : ((h % 2 == 0) ? pf_rec_tmp_.view() : rec_mem);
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
          if (!in_place && (halves % 2 == 1)) {
            if (plan_.sync(bm_) != BM_SUCCESS ||
                bm_memcpy_d2d_byte(bm_, slot->rec_stage[stage_idx].mem,
                                   static_cast<size_t>(offset) * rec_layer_bytes_,
                                   pf_rec_tmp_.mem, 0, rec_layer_bytes_) != BM_SUCCESS) {
              set_err("Copying updated GDN state back to stage bank failed");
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

          set_bf16_tensor(outs[0], pf_fa_q_buf().view(0, q_fa_chunk_b), {1, L, num_q_heads_, attn_head_dim_});
          set_bf16_tensor(outs[1], slot->hk[fa_idx].view(kv_write_off, kv_chunk_b), {1, L, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(outs[2], slot->hv[fa_idx].view(kv_write_off, kv_chunk_b), {1, L, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(outs[3], pf_fa_gate_buf().view(0, q_fa_chunk_b), {1, L, qdim_});

          if (!plan_.launch(bmrt_, pf_pre_[lid].name.c_str(), ins, 3, outs, 4, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for " + pf_pre_[lid].name);
            return false;
          }
        }

        // 2b. Shared static FA (zero-mask causal fast path OR 4-slot incremental PrefillMask ring)
        if (use_fa_causal) {
          const size_t total_kv_b = static_cast<size_t>(new_total) * kv_row_bytes_;
          bm_tensor_t ins[3]{};
          bm_tensor_t outs[1]{};
          set_bf16_tensor(ins[0], pf_fa_q_buf().view(0, q_fa_chunk_b), {1, L, num_q_heads_, attn_head_dim_});
          set_bf16_tensor(ins[1], slot->hk[fa_idx].view(0, total_kv_b), {1, new_total, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(ins[2], slot->hv[fa_idx].view(0, total_kv_b), {1, new_total, num_kv_heads_, attn_head_dim_});
          set_bf16_tensor(outs[0], pf_fa_out_buf().view(0, q_fa_chunk_b), {1, L, qdim_});

          if (!plan_.launch(bmrt_, pf_fa_causal_.name.c_str(), ins, 3, outs, 1, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for qwen35_pf_fa_causal");
            return false;
          }
        } else {
          const uint16_t kNeg = f32_to_bf16(-10000.0f);
          for (size_t begin = 0; begin < fa_slices.size(); begin += pf_fa_masks_.size()) {
            const size_t count = std::min(pf_fa_masks_.size(), fa_slices.size() - begin);
            bool need_mut = false;
            for (size_t sl_i = 0; sl_i < count; ++sl_i) {
              const auto& sl = fa_slices[begin + sl_i];
              const auto& m = pf_fa_masks_[sl_i];
              if (m.rows != sl.mq || m.cols != sl.mk || m.first != kv_len + sl.off || m.valid != sl.valid) {
                need_mut = true;
                break;
              }
            }
            if (need_mut && pf_mask_in_flight_) {
              if (plan_.sync(bm_) != BM_SUCCESS) {
                set_err("bm_thread_sync failed before updating PrefillMask ring");
                return false;
              }
              pf_mask_in_flight_ = false;
            }
            if (need_mut) {
              bool changed = false;
              for (size_t sl_i = 0; sl_i < count; ++sl_i) {
                const auto& sl = fa_slices[begin + sl_i];
                auto* dst = reinterpret_cast<uint16_t*>(
                    static_cast<uint8_t*>(pf_mask_.mapped) + sl_i * pf_mask_stride_);
                changed |= pf_fa_masks_[sl_i].update(dst, sl.mq, sl.mk, kv_len + sl.off, sl.valid, kNeg);
              }
              if (changed) cpu_wc_barrier();
            }
            for (size_t sl_i = 0; sl_i < count; ++sl_i) {
              const auto& sl = fa_slices[begin + sl_i];
              const size_t q_off_b = static_cast<size_t>(sl.off) * qdim_ * sizeof(uint16_t);
              const size_t tile_q_b = static_cast<size_t>(sl.mq) * qdim_ * sizeof(uint16_t);
              const size_t mk_kv_b = static_cast<size_t>(sl.mk) * kv_row_bytes_;
              const size_t tile_mask_b = static_cast<size_t>(sl.mq) * static_cast<size_t>(sl.mk) * sizeof(uint16_t);
              bm_tensor_t ins[4]{};
              bm_tensor_t outs[1]{};
              set_bf16_tensor(ins[0], pf_fa_q_buf().view(q_off_b, tile_q_b), {1, sl.mq, num_q_heads_, attn_head_dim_});
              set_bf16_tensor(ins[1], slot->hk[fa_idx].view(0, mk_kv_b), {1, sl.mk, num_kv_heads_, attn_head_dim_});
              set_bf16_tensor(ins[2], slot->hv[fa_idx].view(0, mk_kv_b), {1, sl.mk, num_kv_heads_, attn_head_dim_});
              set_bf16_tensor(ins[3], pf_mask_.view(sl_i * pf_mask_stride_, tile_mask_b), {1, 1, sl.mq, sl.mk});
              set_bf16_tensor(outs[0], pf_fa_out_buf().view(q_off_b, tile_q_b), {1, sl.mq, qdim_});

              if (!plan_.launch(bmrt_, pf_fa_.name.c_str(), ins, 4, outs, 1, true, false)) {
                set_err("bmrt_launch_tensor_ex failed for qwen35_pf_fa");
                return false;
              }
            }
            pf_mask_in_flight_ = true;
          }
        }

        // 2c. pf_L{lid}_post (Sigmoid(gate) * fa -> o_proj -> +res -> Dense SwiGLU MLP)
        {
          bm_tensor_t ins[3]{};
          bm_tensor_t outs[1]{};
          set_bf16_tensor(ins[0], cur_x->view(0, x_chunk_b), {1, L, hidden_size_});
          set_bf16_tensor(ins[1], pf_fa_out_buf().view(0, q_fa_chunk_b), {1, L, qdim_});
          set_bf16_tensor(ins[2], pf_fa_gate_buf().view(0, q_fa_chunk_b), {1, L, qdim_});
          set_bf16_tensor(outs[0], nxt_x->view(0, x_chunk_b), {1, L, hidden_size_});

          if (!plan_.launch(bmrt_, pf_post_[lid].name.c_str(), ins, 3, outs, 1, true, false)) {
            set_err("bmrt_launch_tensor_ex failed for " + pf_post_[lid].name);
            return false;
          }
        }
        std::swap(cur_x, nxt_x);
      }
    }

    slot->token_len = new_total;
    slot->conv_parity = !slot->conv_parity;
    dec_mask_slot_id_ = -1;

    if (out_next_token || out_logits_opt) {
      const size_t last_row_off = static_cast<size_t>(L - 1) * hidden_size_ * sizeof(uint16_t);
      const size_t row_b = static_cast<size_t>(hidden_size_) * sizeof(uint16_t);
      int next_tok = 0;
      if (!run_lm_head(cur_x->view(last_row_off, row_b), &next_tok, out_logits_opt)) return false;
      pf_mask_in_flight_ = false;
      slot->last_next_token = next_tok;
      if (out_next_token) *out_next_token = next_tok;
    } else {
      if (plan_.sync(bm_) != BM_SUCCESS) {
        set_err("bm_thread_sync failed after prefill chunk");
        return false;
      }
      pf_mask_in_flight_ = false;
    }
    return true;
  }

  NetRef kv_pack_, kv_unpack_;
  bool has_kv_pages_ = false;
  bool has_segment_cb_ = false;
  std::vector<int> cb_widths_;
  std::array<std::vector<NetRef>, 2> batch_nets_;
  std::array<NetRef, kMaxDecodeBatch + 1> cb_fa_packed_{};
  std::array<std::vector<NetRef>, kMaxDecodeBatch + 1> cb_seg_{};
  std::array<std::vector<NetRef>, kMaxDecodeBatch + 1> cb_pre_{};
  std::array<NetRef, kMaxDecodeBatch + 1> cb_tail_{};
  std::array<NetRef, kMaxDecodeBatch + 1> cb_lm_{};
  IonBuf batch_masks_, pad_, pf_fa_gate_next_;
  bool batch_mask_valid_ = false;
  int batch_mask_n_ = 0;
  std::array<int, kMaxDecodeBatch> batch_mask_slot_ids_{};
  std::array<int, kMaxDecodeBatch> batch_mask_wins_{};
  std::array<int, kMaxDecodeBatch> batch_mask_valids_{};
  std::array<size_t, kMaxDecodeBatch> batch_mask_offs_{};
  std::vector<FaMaskStage> fa_mask_stages_;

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
  IonBuf pf_mask_;
  size_t pf_mask_stride_ = 0;
  std::array<PrefillMask, 4> pf_fa_masks_{};
  bool pf_mask_in_flight_ = false;

};

}  // namespace
}  // namespace q35
}  // namespace cv84x6

extern "C" {

void* cv_q35f_open(const char* bmodel_path, int dev_id, int eos_id, int capacity) {
  return cv_q35f_open_with_cores(bmodel_path, dev_id, eos_id, capacity, nullptr, 0, 0);
}

void* cv_q35f_open_with_cores(const char* bmodel_path, int dev_id, int eos_id,
                              int capacity, const int* ids, int count, int declared) {
  if (!bmodel_path || !*bmodel_path) {
    cv84x6::q35::Qwen35FastEngine::set_err("Empty bmodel_path");
    return nullptr;
  }
  auto eng = std::make_unique<cv84x6::q35::Qwen35FastEngine>();
  if (!eng->open(bmodel_path, dev_id, eos_id, capacity, ids, count, declared)) {
    return nullptr;
  }
  return eng.release();
}

void cv_q35f_close(void* handle) {
  delete static_cast<cv84x6::q35::Qwen35FastEngine*>(handle);
}

const char* cv_q35f_last_error(void) { return cv84x6::q35::Qwen35FastEngine::error(); }

int cv_q35f_net_count(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->net_count() : 0;
}

const char* cv_q35f_net_name(void* handle, int index) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->net_name(index) : nullptr;
}

int cv_q35f_hidden_size(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->hidden_size() : 0;
}

int cv_q35f_vocab_size(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->vocab_size() : 0;
}

int cv_q35f_capacity(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->capacity() : 0;
}

int cv_q35f_has_vision(void* handle) {
  return (handle && static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->has_vision()) ? 1 : 0;
}

int cv_q35f_vit_max_patches(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->vit_max_patches() : 0;
}

int cv_q35f_session_create(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->create_slot() : -1;
}

bool cv_q35f_session_destroy(void* handle, int slot_id) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->destroy_slot(slot_id) : false;
}

bool cv_q35f_session_select(void* handle, int slot_id) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->select_slot(slot_id) : false;
}

bool cv_q35f_reset(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->reset_active() : false;
}

int cv_q35f_length(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->active_length() : 0;
}

size_t cv_q35f_session_state_bytes(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->session_state_bytes() : 0;
}

size_t cv_q35f_kv_bytes_per_token(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->kv_bytes_per_token() : 0;
}

size_t cv_q35f_linear_state_bytes(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->linear_state_bytes() : 0;
}

bool cv_q35f_vit(void* handle, int num_patches,
                 const float* pixels, const int32_t* pos_ids,
                 const int32_t* pos_idx, const float* pos_weight,
                 uint16_t* out_bf16) {
  if (!handle) return false;
  return static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->run_vit(
      num_patches, pixels, pos_ids, pos_idx, pos_weight, out_bf16);
}

bool cv_q35f_append(void* handle,
                    const int32_t* token_ids, int count,
                    const int32_t* pos3_opt,
                    int num_images, const int32_t* img_offsets,
                    const int32_t* img_counts, const uint16_t* img_embeds_bf16,
                    int* out_next_token, float* out_logits_opt) {
  if (!handle) return false;
  return static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->append(
      token_ids, count, pos3_opt, num_images, img_offsets, img_counts, img_embeds_bf16,
      out_next_token, out_logits_opt);
}

bool cv_q35f_step_batch(void* handle, const int* slots, const int32_t* tokens,
                        int count, int* next, float* logits) {
  return handle && static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->step_batch(
      slots, tokens, count, next, logits);
}

bool cv_q35f_supports_batch(void* handle) {
  return handle && static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->supports_batch();
}

int cv_q35f_max_batch(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->max_batch() : 1;
}

size_t cv_q35f_snapshot_size(void* handle) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->snapshot_size() : 0;
}

bool cv_q35f_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->snapshot_save(dst, max_bytes, out_bytes) : false;
}

bool cv_q35f_snapshot_restore(void* handle, const uint8_t* src, size_t bytes) {
  return handle ? static_cast<cv84x6::q35::Qwen35FastEngine*>(handle)->snapshot_restore(src, bytes) : false;
}

}  // extern "C"
