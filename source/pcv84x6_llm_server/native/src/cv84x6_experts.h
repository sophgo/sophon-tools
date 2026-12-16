#pragma once

#include "cv84x6_moe.h"
#include "cv84x6_expert_plan.h"
#include "cv84x6_expert_routing.h"
#include "cv84x6_shifted_sessions.h"
#include "cv84x6_waves.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace cv84x6 {

inline bm_tensor_t make_t(bm_device_mem_t mem, bm_data_type_t dtype, const bm_shape_t& shape) {
  bm_tensor_t t{};
  bmrt_tensor_with_device(&t, mem, dtype, shape);
  t.st_mode = BM_STORE_1N;
  return t;
}

inline void expert_write_barrier() {
#if defined(__aarch64__)
  asm volatile("dsb sy" ::: "memory");
#else
  std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

inline uint64_t read_ion_npu_free_bytes() {
  FILE* f = std::fopen("/sys/kernel/debug/ion/cvi_npu_heap_dump/summary", "r");
  if (!f) return 0;
  char line[512];
  uint64_t free_bytes = 0;
  while (std::fgets(line, sizeof(line), f)) {
    unsigned long long sz = 0, used = 0;
    if (std::sscanf(line, "[%*d] npu heap size:%llu bytes, used:%llu bytes", &sz, &used) == 2 ||
        std::sscanf(line, "[%*d] npu heap size: %llu bytes, used: %llu bytes", &sz, &used) == 2) {
      free_bytes = (sz > used) ? static_cast<uint64_t>(sz - used) : 0ull;
      break;
    }
  }
  std::fclose(f);
  return free_bytes;
}

// Group-128 A16W4 banks. Direct views require no scale allocation. Legacy
// graphs read interleaved zero points and scales, resident in ION when
// possible, otherwise staged one layer at a time through uncached memory.
// The containing engine owns and releases all device allocations.
template <int Layers>
struct ExpertBanks : MoeRuntime {
  static constexpr int kExpertHidden = 2048;
  bool exp_mlp_packed_scales = false;
  bool exp_packed_scales_resident = false;
  struct LayerExpertCoeffAddrs {
    uint64_t gw = 0, gs = 0, uw = 0, us = 0, dw = 0, ds = 0;
  };
  LayerExpertCoeffAddrs layer_exp_coeff[Layers]{};
  static constexpr size_t kPackedScaleExpertElems = 49152u;
  static constexpr size_t kPackedScaleExpertBytes = kPackedScaleExpertElems * 2u;   // 96 KiB
  static constexpr size_t kPackedScaleLayerBytes = 256u * kPackedScaleExpertBytes;  // 24 MiB
  bm_device_mem_t pf_exp_packed_scales_ion[Layers]{};
  std::vector<uint16_t> pf_exp_packed_scales_host[Layers];
  bm_device_mem_t pf_exp_packed_scales_scratch{};
  void* pf_exp_packed_scales_scratch_vaddr = nullptr;
  int pf_exp_packed_scales_scratch_lid = -1;

  template <class Pool, class Allocate>
  bool pack_scales(const char* setting, Pool& pool, std::vector<bm_device_mem_t>& owned_mems,
                   Allocate alloc_mapped) {
    const char* env = std::getenv(setting);
    std::string mode = (env && env[0]) ? std::string(env) : std::string("auto");
    bool want_ion = true;
    if (mode == "host") {
      want_ion = false;
    } else if (mode == "auto") {
      const uint64_t free_ion = read_ion_npu_free_bytes();
      want_ion = (free_ion == 0 || free_ion >= (3ull << 30));
    }

    bool ion_ok = want_ion;
    if (ion_ok) {
      for (int lid = 0; lid < Layers; ++lid) {
        if (bm_malloc_device_byte(dev, &pf_exp_packed_scales_ion[lid],
                                  static_cast<unsigned int>(kPackedScaleLayerBytes)) != BM_SUCCESS) {
          ion_ok = false;
          for (int k = 0; k < lid; ++k) {
            bm_free_device(dev, pf_exp_packed_scales_ion[k]);
            pf_exp_packed_scales_ion[k] = bm_device_mem_t{};
          }
          break;
        }
      }
      if (ion_ok) {
        for (int lid = 0; lid < Layers; ++lid) owned_mems.push_back(pf_exp_packed_scales_ion[lid]);
      }
    }
    exp_packed_scales_resident = ion_ok;
    if (!exp_packed_scales_resident) {
      if (!alloc_mapped(&pf_exp_packed_scales_scratch, &pf_exp_packed_scales_scratch_vaddr,
                        kPackedScaleLayerBytes, /*cached=*/false)) {
        return false;
      }
      pf_exp_packed_scales_scratch_lid = -1;
    }

    constexpr size_t kRawLayerElems = 256u * 8192u;
    constexpr size_t kRawLayerBytes = kRawLayerElems * 2u;  // 4 MiB
    std::vector<uint16_t> raw_gs(kRawLayerElems);
    std::vector<uint16_t> raw_us(kRawLayerElems);
    std::vector<uint16_t> raw_ds(kRawLayerElems);
    std::vector<uint16_t> packed_tmp;
    if (exp_packed_scales_resident) packed_tmp.resize(256u * kPackedScaleExpertElems);

    for (int lid = 0; lid < Layers; ++lid) {
      const auto& c = layer_exp_coeff[lid];
      if (bm_memcpy_d2s_partial(dev, raw_gs.data(), bm_mem_from_device(c.gs, kRawLayerBytes),
                                static_cast<unsigned int>(kRawLayerBytes)) != BM_SUCCESS ||
          bm_memcpy_d2s_partial(dev, raw_us.data(), bm_mem_from_device(c.us, kRawLayerBytes),
                                static_cast<unsigned int>(kRawLayerBytes)) != BM_SUCCESS ||
          bm_memcpy_d2s_partial(dev, raw_ds.data(), bm_mem_from_device(c.ds, kRawLayerBytes),
                                static_cast<unsigned int>(kRawLayerBytes)) != BM_SUCCESS) {
        return false;
      }
      uint16_t* dst_layer = nullptr;
      if (exp_packed_scales_resident) {
        dst_layer = packed_tmp.data();
      } else {
        pf_exp_packed_scales_host[lid].resize(256u * kPackedScaleExpertElems);
        dst_layer = pf_exp_packed_scales_host[lid].data();
      }
      auto pack_experts = [&](int e_lo, int e_hi) {
        for (int e = e_lo; e < e_hi; ++e) {
          uint16_t* dst_e = dst_layer + size_t(e) * kPackedScaleExpertElems;
          const uint16_t* gs_e = raw_gs.data() + size_t(e) * 8192u;
          const uint16_t* us_e = raw_us.data() + size_t(e) * 8192u;
          const uint16_t* ds_e = raw_ds.data() + size_t(e) * 8192u;
          uint16_t* out_gs = dst_e;
          uint16_t* out_us = dst_e + 16384u;
          uint16_t* out_ds = dst_e + 32768u;
          for (int i = 0; i < 32; ++i) {
            for (int l = 0; l < 16; ++l) {
              const size_t s_off = (size_t(l) * 32u + size_t(i)) * 16u;
              const size_t d_off = (size_t(i) * 16u + size_t(l)) * 32u;
              for (int g = 0; g < 16; ++g) {
                out_gs[d_off + size_t(g) * 2u + 0u] = 0x4100u;
                out_gs[d_off + size_t(g) * 2u + 1u] = gs_e[s_off + size_t(g)];
                out_us[d_off + size_t(g) * 2u + 0u] = 0x4100u;
                out_us[d_off + size_t(g) * 2u + 1u] = us_e[s_off + size_t(g)];
              }
            }
          }
          for (int h = 0; h < kExpertHidden; ++h) {
            uint16_t* d = out_ds + size_t(h) * 8u;
            for (int g = 0; g < 4; ++g) {
              d[size_t(g) * 2u + 0u] = 0x4100u;
              d[size_t(g) * 2u + 1u] = ds_e[size_t(g) * kExpertHidden + size_t(h)];
            }
          }
        }
      };
      if (pool.started && pool.num_threads > 1) {
        pool.run([&](int tid, int nt) { pack_experts((256 * tid) / nt, (256 * (tid + 1)) / nt); });
      } else {
        pack_experts(0, 256);
      }
      if (exp_packed_scales_resident) {
        if (bm_memcpy_s2d_partial(dev, pf_exp_packed_scales_ion[lid], dst_layer,
                                  static_cast<unsigned int>(kPackedScaleLayerBytes)) != BM_SUCCESS) {
          return false;
        }
      }
    }
    return true;
  }

  uint64_t ensure_packed_scales_for_layer(int lid) {
    if (exp_packed_scales_resident) {
      return bm_mem_get_device_addr(pf_exp_packed_scales_ion[lid]);
    }
    if (pf_exp_packed_scales_scratch_lid != lid) {
      std::memcpy(pf_exp_packed_scales_scratch_vaddr, pf_exp_packed_scales_host[lid].data(),
                  kPackedScaleLayerBytes);
      expert_write_barrier();
      pf_exp_packed_scales_scratch_lid = lid;
    }
    return bm_mem_get_device_addr(pf_exp_packed_scales_scratch);
  }
};

// Qwen3.6 and MiniCPM use a spinning CPU pool and a single asynchronous
// TPU submitter. Qwen4 retains its sleeping CPU pool.
struct ExpertWorkers {
  struct FastPool {
    static constexpr int kMaxThreads = 8;
    int num_threads = 1;
    std::vector<std::thread> workers;
    std::atomic<uint64_t> epoch{0};
    std::atomic<int> active_n{0};
    std::atomic<int> done_cnt{0};
    std::atomic<bool> stop{false};
    std::mutex mu;
    std::condition_variable cv;
    std::function<void(int, int)> fn;
    bool started = false;

    void init(int requested = 0) {
      if (started) return;
      int hw = static_cast<int>(std::thread::hardware_concurrency());
      if (hw <= 0) hw = 4;
      num_threads = (requested > 0) ? std::min(requested, kMaxThreads) : std::min(hw, kMaxThreads);
      if (num_threads <= 1) {
        num_threads = 1;
        started = true;
        return;
      }
      workers.reserve(size_t(num_threads - 1));
      for (int t = 1; t < num_threads; ++t) {
        workers.emplace_back([this, t]() {
          uint64_t seen = 0;
          while (true) {
            uint64_t cur = epoch.load(std::memory_order_acquire);
            if (cur == seen) {
              for (int spin = 0; spin < 2000; ++spin) {
                cur = epoch.load(std::memory_order_acquire);
                if (cur != seen) break;
#if defined(__aarch64__)
                asm volatile("yield" ::: "memory");
#endif
              }
              if (cur == seen) {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&]() { return epoch.load(std::memory_order_acquire) != seen; });
                cur = epoch.load(std::memory_order_acquire);
              }
            }
            seen = cur;
            if (stop.load(std::memory_order_acquire)) break;
            const int nt = active_n.load(std::memory_order_relaxed);
            if (t < nt && fn) fn(t, nt);
            done_cnt.fetch_add(1, std::memory_order_release);
          }
        });
      }
      started = true;
    }

    void run_n(int nt, std::function<void(int, int)> f) {
      if (!started) init();
      nt = std::max(1, std::min(nt, num_threads));
      if (nt <= 1 || workers.empty()) {
        f(0, 1);
        return;
      }
      fn = std::move(f);
      active_n.store(nt, std::memory_order_relaxed);
      done_cnt.store(0, std::memory_order_relaxed);
      {
        std::lock_guard<std::mutex> lk(mu);
        epoch.fetch_add(1, std::memory_order_release);
      }
      cv.notify_all();
      fn(0, nt);
      const int wait_w = num_threads - 1;
      while (done_cnt.load(std::memory_order_acquire) < wait_w) {
#if defined(__aarch64__)
        asm volatile("yield" ::: "memory");
#else
        std::this_thread::yield();
#endif
      }
      fn = nullptr;
    }

    void run(std::function<void(int, int)> f) { run_n(num_threads, std::move(f)); }

    void shutdown() {
      if (!started) return;
      stop.store(true, std::memory_order_release);
      {
        std::lock_guard<std::mutex> lk(mu);
        epoch.fetch_add(1, std::memory_order_release);
      }
      cv.notify_all();
      for (auto& w : workers) {
        if (w.joinable()) w.join();
      }
      workers.clear();
      started = false;
    }

    ~FastPool() { shutdown(); }
  };
  FastPool pool{};

  experts::WaveWorker moe_launcher;
};


// The shifted MoE graph has 256 experts, 2048-wide rows and two ION banks.
// The model owns the stage policy, launch error handling and CPU reduction.
// Direct graphs use views into the same BF16-scale banks as decode.
template <int Layers, int TopK>
struct ShiftedExperts : ExpertBanks<Layers>, ExpertWorkers {
  using ExpertBanks<Layers>::exp_mlp_packed_scales;
  using ExpertBanks<Layers>::kPackedScaleExpertBytes;
  const bm_net_info_t* pf_experts[experts::kMaxExpertGroup + 1]{};
  const bm_net_info_t* pf_row_gather_net = nullptr;
  // MoE Prefill buffers & reusable host scratch
  bm_device_mem_t pf_mm_buf{};
  void* pf_mm_vaddr = nullptr;
  bm_device_mem_t pf_tk_idx_buf{};
  void* pf_tk_idx_vaddr = nullptr;
  bm_device_mem_t pf_tk_w_buf{};
  void* pf_tk_w_vaddr = nullptr;
  bm_device_mem_t pf_moe_acc_buf{};
  void* pf_moe_acc_vaddr = nullptr;
  bm_device_mem_t pf_exp_x_buf[2]{};
  void* pf_exp_x_vaddr[2]{};
  bm_device_mem_t pf_exp_y_buf[2]{};
  void* pf_exp_y_vaddr[2]{};
  bm_device_mem_t pf_row_gather_idx_buf[2]{};
  void* pf_row_gather_idx_vaddr[2]{};
  int exp_bank_rows = 4096;
  int tpu_row_gather_mode = 2;  // 0=off, 1=wave0, 2=all (default 2 when pf_row_gather available)
  bool moe_async_launch = true;

  std::vector<float> pf_moe_acc_f32;
  cv84x6::ExpertRouting<256, TopK> routing;

  template <class Launch, class Reduce, class Fence>
  bool run_waves(int lid, int rows, const std::vector<experts::ExpertWave>& waves,
                 const int* hit_tok, Launch launch, Reduce reduce, Fence fence) {
    using Wave = experts::ExpertWave;
    using shifted::view_mem;
    constexpr int kHidden = ExpertBanks<Layers>::kExpertHidden;
    const auto* mm_host = static_cast<const uint16_t*>(pf_mm_vaddr);
    const size_t mm_valid_bytes = size_t(rows) * kHidden * sizeof(uint16_t);
    bool mm_invalidated = false;
    auto invalidate_mm_buf = [&]() -> bool {
      if (mm_invalidated) return true;
      if (bm_mem_invalidate_partial_device_mem(this->dev, &pf_mm_buf, 0,
                                               static_cast<unsigned int>(mm_valid_bytes)) != BM_SUCCESS) {
        return false;
      }
      mm_invalidated = true;
      return true;
    };

    constexpr size_t kGwStride = 512u * 1024u;
    constexpr size_t kUwStride = 512u * 1024u;
    constexpr size_t kDwStride = 2048u * 256u;
    const auto& coeff = this->layer_exp_coeff[lid];
    const uint64_t packed_s_base =
        exp_mlp_packed_scales ? this->ensure_packed_scales_for_layer(lid) : 0;
    const int expert_inputs = exp_mlp_packed_scales ? 4 : 2;
    const uint64_t x_base[2] = {bm_mem_get_device_addr(pf_exp_x_buf[0]),
                                bm_mem_get_device_addr(pf_exp_x_buf[1])};
    const uint64_t y_base[2] = {bm_mem_get_device_addr(pf_exp_y_buf[0]),
                                bm_mem_get_device_addr(pf_exp_y_buf[1])};

    auto gather_wave = [&](const Wave& wv, int bank) -> bool {
      if (wv.tpu_gather_st >= 0) {
        int32_t* idx_dst = static_cast<int32_t*>(pf_row_gather_idx_vaddr[bank]);
        std::memset(idx_dst, 0, size_t(wv.tpu_gather_R) * 4u);
        for (const auto& sl : wv.slices) {
          int32_t* d = idx_dst + sl.slot_off;
          for (int r = 0; r < sl.valid_rows; ++r) d[r] = hit_tok[size_t(sl.hit_off + r)];
        }
        expert_write_barrier();
        return true;
      }
      if (!invalidate_mm_buf()) return false;
      uint16_t* dst_base = static_cast<uint16_t*>(pf_exp_x_vaddr[bank]);
      for (const auto& sl : wv.slices) {
        uint16_t* dst = dst_base + size_t(sl.slot_off) * kHidden;
        for (int r = 0; r < sl.valid_rows; ++r) {
          const int tok = hit_tok[size_t(sl.hit_off + r)];
          std::memcpy(dst + size_t(r) * kHidden, mm_host + size_t(tok) * kHidden, kHidden * 2u);
        }
      }
      expert_write_barrier();
      return true;
    };

    auto launch_wave_only = [&](const Wave& wv, int bank) -> bool {
      if (wv.tpu_gather_st >= 0) {
        const auto* gnet = pf_row_gather_net;
        if (!gnet || wv.tpu_gather_st >= gnet->stage_num) return false;
        const auto& gst = gnet->stages[wv.tpu_gather_st];
        const size_t src_b = size_t(gst.input_shapes[0].dims[0]) * kHidden * 2u;
        const size_t dst_b = size_t(wv.tpu_gather_R) * kHidden * 2u;
        bm_tensor_t gins[2] = {
            make_t(view_mem(pf_mm_buf, 0, src_b), gnet->input_dtypes[0], gst.input_shapes[0]),
            make_t(view_mem(pf_row_gather_idx_buf[bank], 0, size_t(wv.tpu_gather_R) * 4u),
                   gnet->input_dtypes[1], gst.input_shapes[1]),
        };
        bm_tensor_t gout = make_t(view_mem(pf_exp_x_buf[bank], 0, dst_b),
                                  gnet->output_dtypes[0], gst.output_shapes[0]);
        if (!launch(gnet, gins, &gout)) return false;
      }
      for (const auto& job : wv.jobs) {
        if (job.count < 1 || job.count > (exp_mlp_packed_scales ? 4 : experts::kMaxExpertGroup))
          return false;
        const auto* net = pf_experts[job.count];
        if (!net || job.st_idx < 0 || job.st_idx >= net->stage_num) return false;
        const auto& st = net->stages[job.st_idx];
        const size_t tot_xyb = size_t(job.count) * size_t(job.M) * kHidden * 2u;
        const size_t off_b = size_t(job.sl[0].slot_off) * kHidden * 2u;
        // 4 inputs per legacy expert (up to 4), 2 per direct expert
        // (up to 12). With X and Y this fits all 26 available IO tags.
        bm_tensor_t ins[1 + 2 * experts::kMaxExpertGroup];
        ins[0] = make_t(bm_mem_from_device(x_base[bank] + off_b, tot_xyb),
                        net->input_dtypes[0], st.input_shapes[0]);
        for (int k = 0; k < job.count; ++k) {
          const size_t e = size_t(job.sl[k].exp);
          const int bi = 1 + k * expert_inputs;
          if (!exp_mlp_packed_scales) {
            // Within a layer, projections share the same expert stride.
            // Weights span up through gate. Scales span down through up.
            constexpr size_t kScaleStride = 8192 * sizeof(uint16_t);
            const auto w = bm_mem_from_device(coeff.uw + e * kUwStride, 517 * kUwStride);
            const auto sc = bm_mem_from_device(coeff.ds + e * kScaleStride, 25281 * kScaleStride);
            ins[bi] = make_t(w, net->input_dtypes[bi], st.input_shapes[bi]);
            ins[bi + 1] = make_t(sc, net->input_dtypes[bi + 1], st.input_shapes[bi + 1]);
            continue;
          }
          ins[bi + 0] = make_t(bm_mem_from_device(coeff.gw + e * kGwStride, kGwStride),
                               net->input_dtypes[bi + 0], st.input_shapes[bi + 0]);
          ins[bi + 1] = make_t(bm_mem_from_device(coeff.uw + e * kUwStride, kUwStride),
                               net->input_dtypes[bi + 1], st.input_shapes[bi + 1]);
          ins[bi + 2] = make_t(bm_mem_from_device(coeff.dw + e * kDwStride, kDwStride),
                               net->input_dtypes[bi + 2], st.input_shapes[bi + 2]);
          ins[bi + 3] = make_t(bm_mem_from_device(packed_s_base + e * kPackedScaleExpertBytes,
                                                  kPackedScaleExpertBytes),
                               net->input_dtypes[bi + 3], st.input_shapes[bi + 3]);
        }
        bm_tensor_t out0 = make_t(bm_mem_from_device(y_base[bank] + off_b, tot_xyb),
                                  net->output_dtypes[0], st.output_shapes[0]);
        if (!launch(net, ins, &out0)) return false;
      }
      return true;
    };

    auto finish = [&] {
      auto* dst = static_cast<uint16_t*>(pf_moe_acc_vaddr);
      for (int t = 0; t < rows; ++t) {
        if (routing.empty(t)) std::memset(dst + size_t(t) * kHidden, 0, kHidden * 2u);
      }
      expert_write_barrier();
      return true;
    };
    return moe_launcher.run(waves, gather_wave, launch_wave_only, fence, reduce, finish);
  }
};

}  // namespace cv84x6
